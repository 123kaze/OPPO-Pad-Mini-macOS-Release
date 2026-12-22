// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host unit test for Qualcomm A/B firmware slot detection
// (board/opd2515/package/Opd2515FwSlot.h).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "Opd2515FwSlot.h"

namespace {

void putLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8u) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16u) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24u) & 0xffu);
}

void putLe64(uint8_t *p, uint64_t v) {
    putLe32(p, static_cast<uint32_t>(v & 0xffffffffULL));
    putLe32(p + 4u, static_cast<uint32_t>(v >> 32u));
}

// Build a valid 4 KiB primary GPT header at LBA 1 matching OPD2515 UFS LUN4 layout.
std::vector<uint8_t> makeGptHeader(uint64_t entriesLba = 2ULL,
                                   uint32_t numEntries = 128u,
                                   uint32_t entSize = 128u) {
    std::vector<uint8_t> hdr(OPD_FW_GPT_BLOCK_SIZE, 0u);
    std::memcpy(hdr.data(), "EFI PART", 8u);
    putLe32(hdr.data() + 8u, 0x00010000u);  // revision 1.0
    putLe32(hdr.data() + 12u, 92u);         // header size
    putLe64(hdr.data() + 24u, 1ULL);        // my_lba
    putLe64(hdr.data() + 32u, 504831ULL);   // alternate_lba
    putLe64(hdr.data() + 40u, 6ULL);        // first_usable_lba
    putLe64(hdr.data() + 48u, 504826ULL);   // last_usable_lba
    putLe64(hdr.data() + 72u, entriesLba);
    putLe32(hdr.data() + 80u, numEntries);
    putLe32(hdr.data() + 84u, entSize);
    return hdr;
}

void writeGptEntry(std::vector<uint8_t> &entries, uint32_t idx,
                   const char *name, uint64_t firstLba, uint64_t lastLba,
                   uint64_t attrs, bool nonZeroType = true) {
    uint8_t *e = entries.data() + static_cast<size_t>(idx) * OPD_FW_GPT_ENTRY_SIZE;
    std::memset(e, 0, OPD_FW_GPT_ENTRY_SIZE);
    if (nonZeroType) e[0] = 0x86u; // non-zero Type GUID
    putLe64(e + 32u, firstLba);
    putLe64(e + 40u, lastLba);
    putLe64(e + 48u, attrs);
    for (size_t i = 0; i < 36u && name[i] != '\0'; ++i) {
        e[56u + i * 2u] = static_cast<uint8_t>(name[i]);
        e[56u + i * 2u + 1u] = 0u;
    }
}

uint64_t makeQcomAttrs(uint32_t prio, bool active, uint32_t tries, bool succ, bool unboot) {
    uint64_t a = 0ULL;
    a |= (static_cast<uint64_t>(prio & 0x3u) << OPD_GPT_ATTR_PRIORITY_SHIFT);
    if (active) a |= (1ULL << OPD_GPT_ATTR_ACTIVE_BIT);
    a |= (static_cast<uint64_t>(tries & 0x7u) << OPD_GPT_ATTR_TRIES_SHIFT);
    if (succ)   a |= (1ULL << OPD_GPT_ATTR_SUCCESSFUL_BIT);
    if (unboot) a |= (1ULL << OPD_GPT_ATTR_UNBOOTABLE_BIT);
    return a;
}

void test_gpt_header_validation() {
    uint64_t elba = 0;
    uint32_t nent = 0, esz = 0;

    auto ok = makeGptHeader();
    assert(opd_fw_parse_gpt_header(ok.data(), ok.size(), &elba, &nent, &esz));
    assert(elba == 2ULL && nent == 128u && esz == 128u);

    // Truncated buffer
    assert(!opd_fw_parse_gpt_header(ok.data(), 91u, &elba, &nent, &esz));
    // Bad signature
    auto badSig = ok;
    badSig[0] = 'X';
    assert(!opd_fw_parse_gpt_header(badSig.data(), badSig.size(), &elba, &nent, &esz));
    // Wrong my_lba (backup GPT instead of primary LBA 1)
    auto badLba = ok;
    putLe64(badLba.data() + 24u, 504831ULL);
    assert(!opd_fw_parse_gpt_header(badLba.data(), badLba.size(), &elba, &nent, &esz));
    // Oversized entry count (> 128)
    auto badCnt = makeGptHeader(2ULL, 129u, 128u);
    assert(!opd_fw_parse_gpt_header(badCnt.data(), badCnt.size(), &elba, &nent, &esz));
    // Wrong entry size
    auto badEsz = makeGptHeader(2ULL, 128u, 256u);
    assert(!opd_fw_parse_gpt_header(badEsz.data(), badEsz.size(), &elba, &nent, &esz));
    // Invalid header size (< 92 or > 4096)
    auto badHszSmall = ok;
    putLe32(badHszSmall.data() + 12u, 91u);
    assert(!opd_fw_parse_gpt_header(badHszSmall.data(), badHszSmall.size(), &elba, &nent, &esz));
    auto badHszBig = ok;
    putLe32(badHszBig.data() + 12u, OPD_FW_GPT_BLOCK_SIZE + 1u);
    assert(!opd_fw_parse_gpt_header(badHszBig.data(), badHszBig.size(), &elba, &nent, &esz));
    // Invalid entries_lba (< 2)
    auto badElba = makeGptHeader(1ULL, 128u, 128u);
    assert(!opd_fw_parse_gpt_header(badElba.data(), badElba.size(), &elba, &nent, &esz));
}

void test_stock_opd2515_slot_a_and_downgraded_slot_b() {
    // Ground-truth attributes verified from OPD2515 LUN4 sde primary GPT:
    //   boot_a active (.310 baseline): boot_a=0x0077000000000000, boot_b=0x007b000000000000
    //   boot_b active (.500 downgrade): boot_a=0x007b000000000000, boot_b=0x0077000000000000
    const uint64_t kActiveAttrs   = 0x0077000000000000ULL;
    const uint64_t kInactiveAttrs = 0x007b000000000000ULL;
    assert(kActiveAttrs == makeQcomAttrs(3u, true, 6u, true, false));
    assert(kInactiveAttrs == makeQcomAttrs(3u, false, 7u, true, false));

    std::vector<uint8_t> entries(128u * 128u, 0u);
    // Include lookalike partition names that must NEVER confuse boot_a / boot_b matching.
    writeGptEntry(entries, 0u,  "vendor_boot_b", 413274ULL, 437849ULL, kActiveAttrs);
    writeGptEntry(entries, 1u,  "init_boot_b",   474942ULL, 476989ULL, kActiveAttrs);
    writeGptEntry(entries, 2u,  "boot_b2",       500000ULL, 500010ULL, kActiveAttrs);
    writeGptEntry(entries, 11u, "boot_a",        120102ULL, 144677ULL, kActiveAttrs);
    writeGptEntry(entries, 55u, "boot_b",        379830ULL, 404405ULL, kInactiveAttrs);

    OpdFwSlotInfo info{};
    opd_fw_detect_slot_from_gpt_entries(entries.data(), entries.size(), 128u, 128u, &info);
    assert(info.slot == 'a');
    assert(info.source == OPD_FW_SLOT_SRC_GPT_ACTIVE);
    assert(info.has_boot_a == 1u && info.has_boot_b == 1u);
    assert(info.boot_a_attrs == kActiveAttrs && info.boot_b_attrs == kInactiveAttrs);

    // Flip active slot to _b (user downgraded / OTA'd to 16.0.10.500 on _b).
    writeGptEntry(entries, 11u, "boot_a", 120102ULL, 144677ULL, kInactiveAttrs);
    writeGptEntry(entries, 55u, "boot_b", 379830ULL, 404405ULL, kActiveAttrs);
    opd_fw_detect_slot_from_gpt_entries(entries.data(), entries.size(), 128u, 128u, &info);
    assert(info.slot == 'b');
    assert(info.source == OPD_FW_SLOT_SRC_GPT_ACTIVE);
    assert(info.boot_a_attrs == kInactiveAttrs && info.boot_b_attrs == kActiveAttrs);

    // Fresh OTA to _b before first successful Android boot (succ=0, tries=7, prio=3, active=1).
    const uint64_t kFreshOtaB = makeQcomAttrs(3u, true, 7u, false, false);
    const uint64_t kPrevOkA   = makeQcomAttrs(2u, false, 7u, true, false);
    writeGptEntry(entries, 11u, "boot_a", 120102ULL, 144677ULL, kPrevOkA);
    writeGptEntry(entries, 55u, "boot_b", 379830ULL, 404405ULL, kFreshOtaB);
    opd_fw_detect_slot_from_gpt_entries(entries.data(), entries.size(), 128u, 128u, &info);
    assert(info.slot == 'b');
    assert(info.source == OPD_FW_SLOT_SRC_GPT_ACTIVE);
}

void test_slot_edge_cases_and_priority_tiebreakers() {
    OpdFwSlotInfo info{};

    // Corrupt/stale tool left ACTIVE=1 on an UNBOOTABLE boot_b while boot_a is bootable.
    const uint64_t kUnbootActiveB = makeQcomAttrs(3u, true, 0u, false, true);
    const uint64_t kBootableA     = makeQcomAttrs(2u, false, 7u, true, false);
    opd_fw_select_slot_from_attrs(true, kBootableA, true, kUnbootActiveB, &info);
    assert(info.slot == 'a');
    assert(info.source == OPD_FW_SLOT_SRC_GPT_PRIORITY);

    // Neither ACTIVE bit set, boot_b has higher priority.
    const uint64_t kPrio2 = makeQcomAttrs(2u, false, 7u, true, false);
    const uint64_t kPrio3 = makeQcomAttrs(3u, false, 7u, true, false);
    opd_fw_select_slot_from_attrs(true, kPrio2, true, kPrio3, &info);
    assert(info.slot == 'b');
    assert(info.source == OPD_FW_SLOT_SRC_GPT_PRIORITY);

    // Both ACTIVE=1, boot_b has higher priority.
    const uint64_t kBothA = makeQcomAttrs(2u, true, 7u, true, false);
    const uint64_t kBothB = makeQcomAttrs(3u, true, 7u, true, false);
    opd_fw_select_slot_from_attrs(true, kBothA, true, kBothB, &info);
    assert(info.slot == 'b');
    assert(info.source == OPD_FW_SLOT_SRC_GPT_PRIORITY);

    // Completely tied or neither bootable -> safe fallback to 'a'.
    opd_fw_select_slot_from_attrs(true, kPrio3, true, kPrio3, &info);
    assert(info.slot == 'a' && info.source == OPD_FW_SLOT_SRC_DEFAULT);
    opd_fw_select_slot_from_attrs(false, 0ULL, false, 0ULL, &info);
    assert(info.slot == 'a' && info.source == OPD_FW_SLOT_SRC_DEFAULT);

    // Only boot_b present: active -> GPT_ACTIVE, inactive-bootable -> GPT_PRIORITY, unbootable -> DEFAULT ('a').
    opd_fw_select_slot_from_attrs(false, 0ULL, true, makeQcomAttrs(3u, true, 6u, true, false), &info);
    assert(info.slot == 'b' && info.source == OPD_FW_SLOT_SRC_GPT_ACTIVE);
    opd_fw_select_slot_from_attrs(false, 0ULL, true, makeQcomAttrs(3u, false, 6u, true, false), &info);
    assert(info.slot == 'b' && info.source == OPD_FW_SLOT_SRC_GPT_PRIORITY);
    opd_fw_select_slot_from_attrs(false, 0ULL, true, makeQcomAttrs(3u, false, 0u, false, true), &info);
    assert(info.slot == 'a' && info.source == OPD_FW_SLOT_SRC_DEFAULT);

    // Invalid entry (first > last), zero Type GUID, or UTF-16LE non-zero high-byte lookalike must be ignored.
    std::vector<uint8_t> entries(128u * 128u, 0u);
    writeGptEntry(entries, 0u, "boot_b", 200ULL, 100ULL, makeQcomAttrs(3u, true, 7u, true, false), true);
    writeGptEntry(entries, 1u, "boot_b", 100ULL, 200ULL, makeQcomAttrs(3u, true, 7u, true, false), false);
    writeGptEntry(entries, 2u, "boot_b", 100ULL, 200ULL, makeQcomAttrs(3u, true, 7u, true, false), true);
    entries[2u * OPD_FW_GPT_ENTRY_SIZE + 56u + 1u] = 0x01u; // U+0162 instead of ASCII 'b'
    opd_fw_detect_slot_from_gpt_entries(entries.data(), entries.size(), 128u, 128u, &info);
    assert(info.has_boot_b == 0u && info.slot == 'a' && info.source == OPD_FW_SLOT_SRC_DEFAULT);

    // Truncated entries_len (< num_entries * ent_size) must safely fall back without OOB read.
    writeGptEntry(entries, 0u, "boot_b", 100ULL, 200ULL, makeQcomAttrs(3u, true, 7u, true, false), true);
    opd_fw_detect_slot_from_gpt_entries(entries.data(), 127u * 128u, 128u, 128u, &info);
    assert(info.has_boot_b == 0u && info.slot == 'a' && info.source == OPD_FW_SLOT_SRC_DEFAULT);

    // Defensive null checks on UTF-16LE matcher.
    assert(!opd_fw_gpt_name_equals_ascii(nullptr, "boot_a"));
    assert(!opd_fw_gpt_name_equals_ascii(entries.data() + 56u, nullptr));
}

void test_boot_arg_override_and_part_naming() {
    assert(opd_fw_parse_slot_override("a") == 'a');
    assert(opd_fw_parse_slot_override("_a") == 'a');
    assert(opd_fw_parse_slot_override("A") == 'a');
    assert(opd_fw_parse_slot_override("_A") == 'a');
    assert(opd_fw_parse_slot_override("b") == 'b');
    assert(opd_fw_parse_slot_override("_b") == 'b');
    assert(opd_fw_parse_slot_override("B") == 'b');
    assert(opd_fw_parse_slot_override("_B") == 'b');
    assert(opd_fw_parse_slot_override("") == '\0');
    assert(opd_fw_parse_slot_override(nullptr) == '\0');
    assert(opd_fw_parse_slot_override("c") == '\0');
    assert(opd_fw_parse_slot_override("ab") == '\0');
    assert(opd_fw_parse_slot_override("_b1") == '\0');

    char primary[OPD_FW_PART_NAME_MAX]{};
    char fallback[OPD_FW_PART_NAME_MAX]{};
    assert(opd_fw_slot_part_order("bluetooth", 'b', primary, fallback));
    assert(std::strcmp(primary, "bluetooth_b") == 0);
    assert(std::strcmp(fallback, "bluetooth_a") == 0);

    assert(opd_fw_slot_part_order("modem", 'a', primary, fallback));
    assert(std::strcmp(primary, "modem_a") == 0);
    assert(std::strcmp(fallback, "modem_b") == 0);

    char tiny[8]{};
    assert(!opd_fw_format_slot_part("bluetooth", 'a', tiny, sizeof(tiny)));
    assert(!opd_fw_format_slot_part("modem", 'c', primary, sizeof(primary)));
    assert(!opd_fw_format_slot_part("", 'a', primary, sizeof(primary)));
}

void test_slot_fallback_policy_never_mixes_files_across_slots() {
    // Partition missing or FAT unmountable -> allowed to fall back to the other slot.
    assert(opd_fw_outcome_allows_slot_fallback(OPD_FW_READ_PART_MISSING));
    assert(opd_fw_outcome_allows_slot_fallback(OPD_FW_READ_VOL_INVALID));
    // Active slot FAT mounted OK, specific file absent (e.g. .tlv missing when only .mbn exists)
    // -> MUST stay inside active slot so BT tries .mbn on the SAME slot instead of stale inactive .tlv!
    assert(!opd_fw_outcome_allows_slot_fallback(OPD_FW_READ_FILE_MISSING));
    assert(!opd_fw_outcome_allows_slot_fallback(OPD_FW_READ_IO_ERR));
    assert(!opd_fw_outcome_allows_slot_fallback(OPD_FW_READ_OK));

    // Explicit `fw_slot=a|b` boot-arg override must NEVER fall back to the opposite slot
    // (prevents both early-boot UFS-not-ready races and silent override violation).
    OpdFwSlotInfo gptInfo{};
    gptInfo.slot = 'b';
    gptInfo.source = OPD_FW_SLOT_SRC_GPT_ACTIVE;
    assert(opd_fw_slot_allows_fallback(&gptInfo, true));
    assert(!opd_fw_slot_allows_fallback(&gptInfo, false));

    OpdFwSlotInfo argInfo{};
    argInfo.slot = 'b';
    argInfo.source = OPD_FW_SLOT_SRC_BOOT_ARG;
    assert(!opd_fw_slot_allows_fallback(&argInfo, true));
    assert(!opd_fw_slot_allows_fallback(nullptr, true));
}

} // namespace

int main() {
    test_gpt_header_validation();
    test_stock_opd2515_slot_a_and_downgraded_slot_b();
    test_slot_edge_cases_and_priority_tiebreakers();
    test_boot_arg_override_and_part_naming();
    test_slot_fallback_policy_never_mixes_files_across_slots();
    std::printf("PASS: real-source host A/B firmware slot suite (GPT header + OPD2515 _a/_b + fresh OTA + unbootable/priority tiebreakers + boot-arg override + same-slot fallback invariant) 100%% GREEN!\n");
    return 0;
}
