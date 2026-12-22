// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Zero-kernel-dependency Qualcomm A/B firmware slot detection
// and slot-aware partition naming shared between Opd2515Firmware.c and Gate C host tests.
//
// Qualcomm A/B GPT attribute layout (hardware/qcom/bootctrl/gpt-utils.h, verified against
// OPD2515 UFS LUN4 primary GPT):
//   bits 48..49: priority (0..3)
//   bit  50:     active (1 = active slot)
//   bits 51..53: tries_remaining (0..7)
//   bit  54:     successful_boot (1 = booted OK)
//   bit  55:     unbootable (1 = marked unbootable)
#ifndef OPD2515_FW_SLOT_H
#define OPD2515_FW_SLOT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_FW_GPT_BLOCK_SIZE   4096u
#define OPD_FW_GPT_ENTRY_SIZE   128u
#define OPD_FW_GPT_MAX_ENTRIES  128u
#define OPD_FW_PART_NAME_MAX    32u

#define OPD_GPT_ATTR_PRIORITY_SHIFT 48u
#define OPD_GPT_ATTR_PRIORITY_MASK  0x3ULL
#define OPD_GPT_ATTR_ACTIVE_BIT     50u
#define OPD_GPT_ATTR_TRIES_SHIFT    51u
#define OPD_GPT_ATTR_TRIES_MASK     0x7ULL
#define OPD_GPT_ATTR_SUCCESSFUL_BIT 54u
#define OPD_GPT_ATTR_UNBOOTABLE_BIT 55u

enum OpdFwSlotSource {
    OPD_FW_SLOT_SRC_DEFAULT      = 0,
    OPD_FW_SLOT_SRC_GPT_ACTIVE   = 1,
    OPD_FW_SLOT_SRC_GPT_PRIORITY = 2,
    OPD_FW_SLOT_SRC_BOOT_ARG     = 3,
};

enum OpdFwReadOutcome {
    OPD_FW_READ_OK           = 0,
    OPD_FW_READ_PART_MISSING = 1, /* partition absent or UFS not ready -> ENXIO */
    OPD_FW_READ_VOL_INVALID  = 2, /* partition present, FAT mount failed -> EFTYPE */
    OPD_FW_READ_FILE_MISSING = 3, /* FAT mounted OK, requested file absent -> ENOENT */
    OPD_FW_READ_IO_ERR       = 4, /* read/alloc/arg error -> EIO/ENOMEM/EINVAL */
};

typedef struct OpdFwSlotInfo {
    char     slot;          /* 'a' or 'b' */
    uint8_t  source;        /* enum OpdFwSlotSource */
    uint8_t  has_boot_a;    /* 1 if boot_a GPT entry was found */
    uint8_t  has_boot_b;    /* 1 if boot_b GPT entry was found */
    uint64_t boot_a_attrs;
    uint64_t boot_b_attrs;
} OpdFwSlotInfo;

static inline uint32_t opd_fw_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8u) |
           ((uint32_t)p[2] << 16u) |
           ((uint32_t)p[3] << 24u);
}

static inline uint64_t opd_fw_le64(const uint8_t *p)
{
    return (uint64_t)opd_fw_le32(p) | ((uint64_t)opd_fw_le32(p + 4u) << 32u);
}

static inline const char *opd_fw_slot_source_name(uint8_t src)
{
    switch (src) {
    case OPD_FW_SLOT_SRC_GPT_ACTIVE:   return "gpt-active";
    case OPD_FW_SLOT_SRC_GPT_PRIORITY: return "gpt-priority";
    case OPD_FW_SLOT_SRC_BOOT_ARG:     return "boot-arg";
    default:                           return "default";
    }
}

static inline char opd_fw_other_slot(char slot)
{
    return (slot == 'b') ? 'a' : 'b';
}

/* Parse optional fw_slot boot-arg override ("a", "_a", "b", "_b", case-insensitive). */
static inline char opd_fw_parse_slot_override(const char *arg)
{
    if (!arg || !arg[0]) return '\0';
    if (arg[0] == '_') ++arg;
    if ((arg[0] == 'a' || arg[0] == 'A') && arg[1] == '\0') return 'a';
    if ((arg[0] == 'b' || arg[0] == 'B') && arg[1] == '\0') return 'b';
    return '\0';
}

static inline uint32_t opd_fw_gpt_priority(uint64_t attrs)
{
    return (uint32_t)((attrs >> OPD_GPT_ATTR_PRIORITY_SHIFT) & OPD_GPT_ATTR_PRIORITY_MASK);
}

static inline bool opd_fw_gpt_is_unbootable(uint64_t attrs)
{
    return ((attrs >> OPD_GPT_ATTR_UNBOOTABLE_BIT) & 1ULL) != 0ULL;
}

static inline bool opd_fw_gpt_is_active(uint64_t attrs)
{
    return (((attrs >> OPD_GPT_ATTR_ACTIVE_BIT) & 1ULL) != 0ULL) &&
           !opd_fw_gpt_is_unbootable(attrs);
}

static inline bool opd_fw_gpt_is_bootable(uint64_t attrs)
{
    const uint32_t prio = opd_fw_gpt_priority(attrs);
    const uint32_t tries = (uint32_t)((attrs >> OPD_GPT_ATTR_TRIES_SHIFT) & OPD_GPT_ATTR_TRIES_MASK);
    const bool succ = ((attrs >> OPD_GPT_ATTR_SUCCESSFUL_BIT) & 1ULL) != 0ULL;
    return !opd_fw_gpt_is_unbootable(attrs) && prio > 0u && (succ || tries > 0u);
}

static inline void opd_fw_select_slot_from_attrs(bool has_a, uint64_t attrs_a,
                                                 bool has_b, uint64_t attrs_b,
                                                 OpdFwSlotInfo *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->slot = 'a';
    out->source = OPD_FW_SLOT_SRC_DEFAULT;
    out->has_boot_a = has_a ? 1u : 0u;
    out->has_boot_b = has_b ? 1u : 0u;
    out->boot_a_attrs = has_a ? attrs_a : 0ULL;
    out->boot_b_attrs = has_b ? attrs_b : 0ULL;

    if (!has_a && !has_b) {
        return;
    }
    if (has_a && !has_b) {
        out->slot = 'a';
        out->source = opd_fw_gpt_is_active(attrs_a) ? OPD_FW_SLOT_SRC_GPT_ACTIVE
                                                    : OPD_FW_SLOT_SRC_DEFAULT;
        return;
    }
    if (!has_a && has_b) {
        if (opd_fw_gpt_is_active(attrs_b)) {
            out->slot = 'b';
            out->source = OPD_FW_SLOT_SRC_GPT_ACTIVE;
        } else if (opd_fw_gpt_is_bootable(attrs_b)) {
            out->slot = 'b';
            out->source = OPD_FW_SLOT_SRC_GPT_PRIORITY;
        }
        return;
    }

    const bool a_act = opd_fw_gpt_is_active(attrs_a);
    const bool b_act = opd_fw_gpt_is_active(attrs_b);
    if (a_act != b_act) {
        out->slot = b_act ? 'b' : 'a';
        out->source = OPD_FW_SLOT_SRC_GPT_ACTIVE;
        return;
    }

    const bool a_boot = opd_fw_gpt_is_bootable(attrs_a);
    const bool b_boot = opd_fw_gpt_is_bootable(attrs_b);
    if (a_boot != b_boot) {
        out->slot = b_boot ? 'b' : 'a';
        out->source = OPD_FW_SLOT_SRC_GPT_PRIORITY;
        return;
    }

    if (a_boot && b_boot) {
        const uint32_t pa = opd_fw_gpt_priority(attrs_a);
        const uint32_t pb = opd_fw_gpt_priority(attrs_b);
        if (pa != pb) {
            out->slot = (pb > pa) ? 'b' : 'a';
            out->source = OPD_FW_SLOT_SRC_GPT_PRIORITY;
            return;
        }
    }
}

static inline bool opd_fw_parse_gpt_header(const uint8_t *hdr, size_t hdr_len,
                                           uint64_t *entries_lba,
                                           uint32_t *num_entries,
                                           uint32_t *ent_size)
{
    if (!hdr || hdr_len < 92u || !entries_lba || !num_entries || !ent_size) return false;
    if (memcmp(hdr, "EFI PART", 8u) != 0) return false;
    const uint32_t hsz = opd_fw_le32(hdr + 12u);
    if (hsz < 92u || hsz > OPD_FW_GPT_BLOCK_SIZE) return false;
    const uint64_t my_lba = opd_fw_le64(hdr + 24u);
    if (my_lba != 1ULL) return false;
    const uint64_t elba = opd_fw_le64(hdr + 72u);
    const uint32_t nent = opd_fw_le32(hdr + 80u);
    const uint32_t esz  = opd_fw_le32(hdr + 84u);
    if (elba < 2ULL || esz != OPD_FW_GPT_ENTRY_SIZE || nent == 0u || nent > OPD_FW_GPT_MAX_ENTRIES) {
        return false;
    }
    *entries_lba = elba;
    *num_entries = nent;
    *ent_size = esz;
    return true;
}

static inline bool opd_fw_gpt_name_equals_ascii(const uint8_t *name_utf16, const char *ascii)
{
    if (!name_utf16 || !ascii) return false;
    size_t i = 0u;
    for (; i < 36u && ascii[i] != '\0'; ++i) {
        const uint16_t ch = (uint16_t)((uint16_t)name_utf16[i * 2u] |
                                       ((uint16_t)name_utf16[i * 2u + 1u] << 8u));
        if (ch != (uint16_t)(uint8_t)ascii[i]) return false;
    }
    if (ascii[i] != '\0') return false;
    if (i < 36u) {
        const uint16_t term = (uint16_t)((uint16_t)name_utf16[i * 2u] |
                                         ((uint16_t)name_utf16[i * 2u + 1u] << 8u));
        if (term != 0u) return false;
    }
    return true;
}

static inline void opd_fw_detect_slot_from_gpt_entries(const uint8_t *entries, size_t entries_len,
                                                       uint32_t num_entries, uint32_t ent_size,
                                                       OpdFwSlotInfo *out)
{
    bool has_a = false, has_b = false;
    uint64_t attrs_a = 0ULL, attrs_b = 0ULL;

    if (entries && ent_size == OPD_FW_GPT_ENTRY_SIZE &&
        num_entries > 0u && num_entries <= OPD_FW_GPT_MAX_ENTRIES &&
        (size_t)num_entries * (size_t)ent_size <= entries_len) {
        for (uint32_t i = 0u; i < num_entries; ++i) {
            const uint8_t *e = entries + (size_t)i * (size_t)ent_size;
            bool zero_type = true;
            for (unsigned j = 0u; j < 16u; ++j) {
                if (e[j] != 0u) { zero_type = false; break; }
            }
            if (zero_type) continue;
            const uint64_t first = opd_fw_le64(e + 32u);
            const uint64_t last  = opd_fw_le64(e + 40u);
            if (first > last) continue;
            if (!has_a && opd_fw_gpt_name_equals_ascii(e + 56u, "boot_a")) {
                has_a = true;
                attrs_a = opd_fw_le64(e + 48u);
            } else if (!has_b && opd_fw_gpt_name_equals_ascii(e + 56u, "boot_b")) {
                has_b = true;
                attrs_b = opd_fw_le64(e + 48u);
            }
        }
    }

    opd_fw_select_slot_from_attrs(has_a, attrs_a, has_b, attrs_b, out);
}

static inline bool opd_fw_format_slot_part(const char *base, char slot, char *out, size_t out_cap)
{
    if (!base || !base[0] || !out || (slot != 'a' && slot != 'b')) return false;
    const size_t blen = strlen(base);
    if (blen + 3u > out_cap) return false;
    memcpy(out, base, blen);
    out[blen]      = '_';
    out[blen + 1u] = slot;
    out[blen + 2u] = '\0';
    return true;
}

static inline bool opd_fw_slot_part_order(const char *base, char active_slot,
                                          char primary[OPD_FW_PART_NAME_MAX],
                                          char fallback[OPD_FW_PART_NAME_MAX])
{
    const char norm = (active_slot == 'b') ? 'b' : 'a';
    return opd_fw_format_slot_part(base, norm, primary, OPD_FW_PART_NAME_MAX) &&
           opd_fw_format_slot_part(base, opd_fw_other_slot(norm), fallback, OPD_FW_PART_NAME_MAX);
}

/*
 * Cross-slot fallback is only allowed after GPT slot resolution succeeded AND when the slot
 * was NOT pinned via an explicit `fw_slot=a|b` boot-arg override. Disabling fallback under
 * `OPD_FW_SLOT_SRC_BOOT_ARG` also eliminates any early-boot UFS-not-ready race where the
 * primary lookup fails before UFS comes up and the fallback lookup succeeds on the opposite slot.
 */
static inline bool opd_fw_slot_allows_fallback(const OpdFwSlotInfo *info, bool resolved)
{
    return resolved && info && info->source != OPD_FW_SLOT_SRC_BOOT_ARG;
}

/*
 * Only fall back to the inactive slot when the active slot's partition is missing or its FAT
 * volume cannot be mounted. Never mix files from the inactive slot when the active slot's FAT
 * mounted cleanly and simply lacks a specific filename (e.g. BT .tlv -> .mbn container fallback
 * must stay within the same active slot).
 */
static inline bool opd_fw_outcome_allows_slot_fallback(enum OpdFwReadOutcome outcome)
{
    return outcome == OPD_FW_READ_PART_MISSING || outcome == OPD_FW_READ_VOL_INVALID;
}

#ifdef __cplusplus
}
#endif

#endif /* OPD2515_FW_SLOT_H */
