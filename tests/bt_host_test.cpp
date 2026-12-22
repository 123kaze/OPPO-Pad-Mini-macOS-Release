// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host C++ unit test suite for OPD2515 Bluetooth H4 / QCA IBS /
// Orne NVM / macOS 27.3 bluetoothd shims / BLE 5.0+ lerdy / silent-peripheral lesec.
// Compiles directly against board/opd2515/package/Opd2515BtProto.h under ASan+UBSan.
#include "Opd2515BtProto.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

struct EmitLog {
    std::vector<std::vector<uint8_t>> pkts;
    static void emit(void *ctx, const uint8_t *p, uint32_t n) {
        auto *self = static_cast<EmitLog *>(ctx);
        self->pkts.emplace_back(p, p + n);
    }
};

void test_nvm_patcher() {
    // Type 4 wrapper -> Type 2 inner payload with tag 17, tag 27, tag 2
    uint8_t nv[8 + (12 + 4) + (12 + 2) + (12 + 6)] = {};
    const uint32_t innerLen = (12 + 4) + (12 + 2) + (12 + 6);
    nv[0] = 4u; // wrapper
    nv[4] = 2u; // NVM TLV
    nv[5] = innerLen & 0xffu;
    nv[6] = (innerLen >> 8) & 0xffu;
    nv[7] = (innerLen >> 16) & 0xffu;
    // Tag 17 (len 4)
    nv[8] = 17u; nv[10] = 4u; nv[8 + 12] = 0x15u; nv[8 + 13] = 0x00u;
    // Tag 27 (len 2)
    uint32_t off27 = 8 + 16;
    nv[off27] = 27u; nv[off27 + 2] = 2u; nv[off27 + 12] = 0x00u;
    // Tag 2 (len 6)
    uint32_t off2 = off27 + 14;
    nv[off2] = 2u; nv[off2 + 2] = 6u;

    const uint8_t mac[6] = { 0x02, 0x25, 0x15, 0x07, 0x75, 0x01 };
    uint32_t flags = opd_bt_patch_orne_nvm(nv, sizeof(nv), true, true, 0x11u, mac);
    assert(flags == 7u);
    assert(nv[8 + 12] == 0x95u); // bit 7 IBS ON
    assert(nv[8 + 13] == 0x11u); // 3.2 Mbaud
    assert(nv[off27 + 12] == 0x01u); // sleep ON
    assert(nv[off2 + 12] == 0x01u && nv[off2 + 17] == 0x02u); // LSB-first BD_ADDR

    // Disable IBS & sleep -> clears bit 7 and bit 0
    flags = opd_bt_patch_orne_nvm(nv, sizeof(nv), false, false, 0x11u, nullptr);
    assert(flags == 3u);
    assert(nv[8 + 12] == 0x15u);
    assert(nv[off27 + 12] == 0x00u);

    // Truncated/malformed NVM must never read OOB
    uint8_t tiny[4] = { 4, 0, 0, 0 };
    assert(opd_bt_patch_orne_nvm(tiny, sizeof(tiny), true, true, 0x11u, mac) == 0u);
    uint8_t badlen[12] = { 4, 0, 0, 0, 2, 0xff, 0xff, 0, 17, 0, 4, 0 };
    assert(opd_bt_patch_orne_nvm(badlen, sizeof(badlen), true, true, 0x11u, mac) == 0u);
}

struct MockIbsLink {
    OpdBtIbs *ibs = nullptr;
    OpdBtChipFramer *framer = nullptr;
    std::vector<uint8_t> tx;
    std::vector<uint8_t> rx;
    size_t rxPos = 0;
    uint32_t ms = 1000;
    bool respondToWake = true;
    int wakeDelayRetries = 0;
    int wakesSeen = 0;

    static void tx1(void *ctx, uint8_t b) {
        auto *m = static_cast<MockIbsLink *>(ctx);
        m->tx.push_back(b);
        if (b == OPD_BT_IBS_WAKE_IND && m->respondToWake) {
            if (m->wakesSeen++ >= m->wakeDelayRetries) {
                m->rx.push_back(OPD_BT_IBS_WAKE_ACK);
            }
        }
    }
    static bool rx1(void *ctx, uint8_t *out) {
        auto *m = static_cast<MockIbsLink *>(ctx);
        if (m->rxPos >= m->rx.size()) return false;
        *out = m->rx[m->rxPos++];
        return true;
    }
    static void on_ibs(void *ctx, uint8_t b) {
        auto *m = static_cast<MockIbsLink *>(ctx);
        opd_bt_ibs_in(m->ibs, &ops(), m, b);
    }
    static void feed_rx(void *ctx, uint8_t b) {
        auto *m = static_cast<MockIbsLink *>(ctx);
        opd_bt_chip_feed_byte(m->framer, b, on_ibs, nullptr, m);
    }
    static uint32_t now_ms(void *ctx) {
        return static_cast<MockIbsLink *>(ctx)->ms;
    }
    static void pause_us(void *ctx, uint32_t us) {
        (void)us;
        static_cast<MockIbsLink *>(ctx)->ms += 25u;
    }
    static const OpdBtIbsOps &ops() {
        static const OpdBtIbsOps kOps = { tx1, rx1, feed_rx, now_ms, pause_us };
        return kOps;
    }
};

void test_symmetric_ibs() {
    OpdBtIbs ibs;
    uint8_t cbuf[OPD_BT_PKT_MAX];
    OpdBtChipFramer cf;
    opd_bt_chip_framer_init(&cf, cbuf, sizeof(cbuf));
    opd_bt_ibs_reset(&ibs, true, 1000u);

    MockIbsLink link;
    link.ibs = &ibs;
    link.framer = &cf;
    link.wakeDelayRetries = 1; // ACK arrives on 2nd retry!

    assert(opd_bt_ibs_wake(&ibs, &MockIbsLink::ops(), &link));
    assert(ibs.on && ibs.tx == 2u && ibs.wake_out == 2u && ibs.wake_retry == 1u && ibs.ack_in == 1u);

    // Chip sends 0xFE (chip->host sleep): MUST NOT clear host->chip tx==2!
    opd_bt_ibs_in(&ibs, &MockIbsLink::ops(), &link, OPD_BT_IBS_SLEEP_IND);
    assert(ibs.rx == 0u && ibs.tx == 2u && ibs.slp_in == 1u);

    // Chip sends 0xFD (chip->host wake): host immediately replies 0xFC, rx=1, tx unchanged
    size_t txBefore = link.tx.size();
    opd_bt_ibs_in(&ibs, &MockIbsLink::ops(), &link, OPD_BT_IBS_WAKE_IND);
    assert(ibs.rx == 1u && ibs.tx == 2u && ibs.wake_in == 1u && ibs.ack_out == 1u);
    assert(link.tx.size() == txBefore + 1u && link.tx.back() == OPD_BT_IBS_WAKE_ACK);

    // 2000ms idle -> host sends 0xFE and drops tx=0
    link.ms = ibs.last_tx_ms + 1999u;
    opd_bt_ibs_tick(&ibs, &MockIbsLink::ops(), &link);
    assert(ibs.tx == 2u && ibs.slp_out == 0u);
    link.ms = ibs.last_tx_ms + 2000u;
    opd_bt_ibs_tick(&ibs, &MockIbsLink::ops(), &link);
    assert(ibs.tx == 0u && ibs.slp_out == 1u && link.tx.back() == OPD_BT_IBS_SLEEP_IND);

    // 3 wakes without ACK -> safe fallback disables IBS cleanly
    link.respondToWake = false;
    assert(!opd_bt_ibs_wake(&ibs, &MockIbsLink::ops(), &link));
    assert(!ibs.on && ibs.tx == 0u && ibs.fallback_off == 1u);
    // Subsequent wakes fail open immediately
    assert(opd_bt_ibs_wake(&ibs, &MockIbsLink::ops(), &link));
}

void test_h4_framers_and_resync() {
    // Host framer: oversize ACL packet skips exact payload bytes without misparsing them
    uint8_t hbuf[OPD_BT_PKT_MAX];
    OpdBtHostFramer hf;
    opd_bt_host_framer_init(&hf, hbuf, OPD_BT_PKT_MAX);
    EmitLog hlog;
    auto onHost = [](void *ctx, uint8_t *p, uint32_t n) { EmitLog::emit(ctx, p, n); };

    // Oversize ACL len = 5000 (> 4400) containing fake 0x01 bytes inside payload
    uint8_t bigHdr[5] = { 0x02, 0x01, 0x00, 5000 & 0xff, 5000 >> 8 };
    for (uint8_t b : bigHdr) opd_bt_host_feed_byte(&hf, b, onHost, &hlog);
    assert(hf.oversize == 1u && hf.skip == 5000u);
    for (int i = 0; i < 5000; ++i) opd_bt_host_feed_byte(&hf, 0x01, onHost, &hlog);
    assert(hf.skip == 0u && hlog.pkts.empty());
    // Next real HCI_Reset parses cleanly!
    const uint8_t rst[4] = { 0x01, 0x03, 0x0c, 0x00 };
    for (uint8_t b : rst) opd_bt_host_feed_byte(&hf, b, onHost, &hlog);
    assert(hlog.pkts.size() == 1u && hlog.pkts[0].size() == 4u);

    // Large valid 4096B A2DP ACL packet fits inside 4400B buffer
    std::vector<uint8_t> bigValid(5 + 4096, 0xaa);
    bigValid[0] = 0x02; bigValid[1] = 0x05; bigValid[2] = 0x20;
    bigValid[3] = 4096 & 0xff; bigValid[4] = 4096 >> 8;
    for (uint8_t b : bigValid) opd_bt_host_feed_byte(&hf, b, onHost, &hlog);
    assert(hlog.pkts.size() == 2u && hlog.pkts[1].size() == 5u + 4096u);

    // Chip framer: 0x59 Encryption Change v2 accepted; stray 0x04 followed by IBS 0xFD routed to IBS
    uint8_t cbuf[OPD_BT_PKT_MAX];
    OpdBtChipFramer cf;
    opd_bt_chip_framer_init(&cf, cbuf, OPD_BT_PKT_MAX);
    EmitLog clog;
    std::vector<uint8_t> ibsBytes;
    auto onIbs = [](void *ctx, uint8_t b) { static_cast<std::vector<uint8_t> *>(ctx)->push_back(b); };
    auto onChip = [](void *ctx, uint8_t *p, uint32_t n) { EmitLog::emit(ctx, p, n); };

    opd_bt_chip_feed_byte(&cf, 0x04, onIbs, onChip, &ibsBytes);
    opd_bt_chip_feed_byte(&cf, 0xfd, onIbs, onChip, &ibsBytes); // stray 0x04 + real IBS WAKE_IND
    assert(cf.stray == 1u && ibsBytes.size() == 1u && ibsBytes[0] == 0xfdu);

    const uint8_t encV2[8] = { 0x04, 0x59, 0x05, 0x00, 0x05, 0x00, 0x01, 0x10 };
    for (uint8_t b : encV2) opd_bt_chip_feed_byte(&cf, b, nullptr, onChip, &clog);
    assert(clog.pkts.size() == 1u && clog.pkts[0][1] == 0x59u);
}

void test_hci_shims_and_soft_rewrite() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;

    // 1. Broadcom 0xFC79 answered locally with BCM_4378 (0x98) and recorded in vsc_stats
    uint8_t vsc[4] = { 0x01, 0x79, 0xfc, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, vsc, sizeof(vsc), 100u, EmitLog::emit, &host));
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 16u && host.pkts[0][7] == 0x98u);
    uint8_t vsc2[8] = { 0x01, 0x57, 0xfd, 0x04, 0x01, 0xaa, 0xbb, 0xcc };
    assert(!opd_bt_process_host_pkt(&e, vsc2, sizeof(vsc2), 101u, EmitLog::emit, &host));
    assert(!opd_bt_process_host_pkt(&e, vsc2, sizeof(vsc2), 102u, EmitLog::emit, &host));
    assert(e.vsc_stat_count == 2u && e.vsc_stats[0].op == 0xfc79u && e.vsc_stats[0].count == 1u);
    assert(e.vsc_stats[1].op == 0xfd57u && e.vsc_stats[1].count == 2u && e.vsc_stats[1].last_plen == 4u &&
           e.vsc_stats[1].first_p4[0] == 0x01u && e.vsc_stats[1].first_p4[3] == 0xccu);

    // 2. Selective 0x2074: bit 38 answered locally; bit 32 forwarded to chip!
    uint8_t hf38[6] = { 0x01, 0x74, 0x20, 0x02, 38u, 0x01u };
    assert(!opd_bt_process_host_pkt(&e, hf38, sizeof(hf38), 100u, EmitLog::emit, &host));
    uint8_t hf32[6] = { 0x01, 0x74, 0x20, 0x02, 32u, 0x01u };
    assert(opd_bt_process_host_pkt(&e, hf32, sizeof(hf32), 100u, EmitLog::emit, &host));

    // 3. 0x0C6D Simultaneous byte cleared; 0x2001 mask widened to 0x0086fa7f
    uint8_t leHost[6] = { 0x01, 0x6d, 0x0c, 0x02, 0x01, 0x01 };
    assert(opd_bt_process_host_pkt(&e, leHost, sizeof(leHost), 100u, EmitLog::emit, &host));
    assert(leHost[5] == 0x00u);

    uint8_t leMask[12] = { 0x01, 0x01, 0x20, 0x08, 0x1f, 0x10, 0x00, 0x3f, 0xff, 0xfb, 0x8f, 0x80 };
    assert(opd_bt_process_host_pkt(&e, leMask, sizeof(leMask), 100u, EmitLog::emit, &host));
    assert(leMask[4] == 0x7fu && leMask[5] == 0xfau && leMask[6] == 0x86u &&
           leMask[7] == 0x00u && leMask[8] == 0x00u && leMask[9] == 0x00u &&
           leMask[10] == 0x00u && leMask[11] == 0x00u);

    // 4. 0x0E soft-rewrite with exact return lengths (0x203a = 2B read, 0x203b = 1B read)
    host.pkts.clear();
    uint8_t ccBad[7] = { 0x04, 0x0e, 0x04, 0x01, 0x3a, 0x20, 0x01 };
    opd_bt_process_chip_pkt(&e, ccBad, sizeof(ccBad), 100u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 9u && host.pkts[0][2] == 6u && host.pkts[0][6] == 0u);

    // 5. 0x0F Command Status status=0x01 rewritten to 0x0E Command Complete status=0!
    host.pkts.clear();
    uint8_t csBad[7] = { 0x04, 0x0f, 0x04, 0x01, 0x01, 0x4e, 0x20 }; // 0x204e
    opd_bt_process_chip_pkt(&e, csBad, sizeof(csBad), 100u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0][1] == 0x0eu && host.pkts[0][4] == 0x4eu &&
           host.pkts[0][5] == 0x20u && host.pkts[0][6] == 0x00u);
    assert(e.chip_err_count == 2u && e.chip_errs[0].op == 0x203au && e.chip_errs[0].soft_fixed == 1u);
    assert(e.chip_errs[1].op == 0x204eu && e.chip_errs[1].soft_fixed == 1u);
    // Unhandled chip error (0x1407 status=0x02) recorded with soft_fixed=0
    uint8_t ccErr[7] = { 0x04, 0x0e, 0x04, 0x01, 0x07, 0x14, 0x02 };
    opd_bt_process_chip_pkt(&e, ccErr, sizeof(ccErr), 100u, EmitLog::emit, &host);
    assert(e.chip_err_count == 3u && e.chip_errs[2].op == 0x1407u && e.chip_errs[2].status == 0x02u && e.chip_errs[2].soft_fixed == 0u);
    opd_bt_engine_clear_vsc_stats(&e);
    assert(e.vsc_stat_count == 0u && e.chip_err_count == 0u);

    // 6. 0x1002 Read_Local_Supported_Commands patches octet 18 |= 0x0c
    host.pkts.clear();
    uint8_t sup[7 + 64] = {};
    sup[0] = 0x04; sup[1] = 0x0e; sup[2] = 68; sup[3] = 1; sup[4] = 0x02; sup[5] = 0x10; sup[6] = 0;
    opd_bt_process_chip_pkt(&e, sup, sizeof(sup), 100u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && (host.pkts[0][7 + 18] & 0x0cu) == 0x0cu);

    // 7. LE handle lifecycle: 0x3E sub 0x29 adds handle -> ACL PB rewritten & ISO retyped -> 0x03 BR/EDR evicts!
    uint8_t leConn[10] = { 0x04, 0x3e, 0x07, 0x29, 0x00, 0x05, 0x00, 0x00, 0, 0 };
    opd_bt_process_chip_pkt(&e, leConn, sizeof(leConn), 200u, EmitLog::emit, &host);
    assert(opd_bt_is_le_handle(&e, 5u));

    uint8_t aclOut[10] = { 0x02, 0x05, 0x20, 0x05, 0x00, 0x01, 0x00, 0x04, 0x00, 0x02 }; // PB=10
    assert(opd_bt_process_host_pkt(&e, aclOut, sizeof(aclOut), 210u, EmitLog::emit, &host));
    assert((aclOut[2] & 0x30u) == 0u && e.pb_fix == 1u);

    host.pkts.clear();
    uint8_t isoIn[9] = { 0x05, 0x05, 0x20, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00 };
    opd_bt_process_chip_pkt(&e, isoIn, sizeof(isoIn), 220u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0][0] == 0x02u && e.iso_fix == 1u);

    // BR/EDR Connection Complete reusing handle 5 evicts it from LE table
    uint8_t brConn[7] = { 0x04, 0x03, 0x04, 0x00, 0x05, 0x00, 0x01 };
    opd_bt_process_chip_pkt(&e, brConn, sizeof(brConn), 230u, EmitLog::emit, &host);
    assert(!opd_bt_is_le_handle(&e, 5u));
}

void test_lerdy_and_lesec() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;

    // BLE 5.0 mouse connects on handle 5 (central, role=0)
    uint8_t leConn[10] = { 0x04, 0x3e, 0x07, 0x0a, 0x00, 0x05, 0x00, 0x00, 0, 0 };
    opd_bt_process_chip_pkt(&e, leConn, sizeof(leConn), 1000u, EmitLog::emit, &host);

    // Remote features: bit 5 (DLE) + bit 8 (2M)
    uint8_t remFeat[15] = { 0x04, 0x3e, 0x0c, 0x04, 0x00, 0x05, 0x00, 0x21, 0x01, 0, 0, 0, 0, 0, 0 };
    opd_bt_process_chip_pkt(&e, remFeat, sizeof(remFeat), 1000u, EmitLog::emit, &host);
    assert(opd_bt_lerdy_waiting(&e));

    // +750ms -> synthetic LE Data Length Change (0x07, 27B/328us)
    host.pkts.clear();
    opd_bt_engine_tick(&e, 1750u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 14u &&
           host.pkts[0][1] == 0x3eu && host.pkts[0][3] == 0x07u && e.lerdy_inj_len == 1u);

    // +1500ms -> synthetic LE PHY Update Complete (0x0C, 1M/1M)
    host.pkts.clear();
    opd_bt_engine_tick(&e, 2500u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 9u &&
           host.pkts[0][1] == 0x3eu && host.pkts[0][3] == 0x0cu && e.lerdy_inj_phy == 1u);

    // Now host starts GATT ATT Exchange_MTU_Request (opcode 0x02 on CID 4): cancels lerdy step 3 AND arms lesec!
    uint8_t attMtu[12] = { 0x02, 0x05, 0x00, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x02, 0x00, 0x02 };
    assert(opd_bt_process_host_pkt(&e, attMtu, sizeof(attMtu), 2600u, EmitLog::emit, &host));
    assert(e.lerdy_host_started == 1u && !opd_bt_lerdy_waiting(&e));
    assert(opd_bt_lesec_waiting(&e));

    // +1500ms silent -> lesec injects ONE ATT Error_Response (0x01) for req 0x02, err 0x05!
    host.pkts.clear();
    opd_bt_engine_tick(&e, 4100u, EmitLog::emit, &host);
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 14u &&
           host.pkts[0][0] == 0x02u && host.pkts[0][9] == 0x01u &&
           host.pkts[0][10] == 0x02u && host.pkts[0][13] == 0x05u && e.lesec_injected == 1u);

    // Late duplicate ATT MTU Response (opcode 0x03) from peripheral is dropped cleanly!
    host.pkts.clear();
    uint8_t lateRsp[12] = { 0x02, 0x05, 0x20, 0x07, 0x00, 0x03, 0x00, 0x04, 0x00, 0x03, 0x17, 0x00 };
    opd_bt_process_chip_pkt(&e, lateRsp, sizeof(lateRsp), 4200u, EmitLog::emit, &host);
    assert(host.pkts.empty() && e.lesec_dropped_late == 1u);

    // HCI_Reset (0x0C03) clears all links
    uint8_t rstCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };
    opd_bt_process_chip_pkt(&e, rstCc, sizeof(rstCc), 4300u, EmitLog::emit, &host);
    assert(e.le_handle_count == 0u && !opd_bt_lerdy_waiting(&e) && !opd_bt_lesec_waiting(&e));
}

void test_ble_multiadv_vsc_translation() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;

    // 1. _BCM_CreateMultipleAdvInstance (0xFD48) allocates unique IDs 1, 2
    uint8_t cr1[4] = { 0x01, 0x48, 0xfd, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, cr1, sizeof(cr1), 100u, EmitLog::emit, &host));
    assert(host.pkts.size() == 1u && host.pkts[0].size() == 8u && host.pkts[0][6] == 0x00u && host.pkts[0][7] == 1u);
    assert(!opd_bt_process_host_pkt(&e, cr1, sizeof(cr1), 101u, EmitLog::emit, &host));
    assert(host.pkts.size() == 2u && host.pkts[1][7] == 2u);

    // 2. Update random addr (0xFD4E) + SetData (0xFD4B) + Enable (0xFD4D) for instance 1 (Apple AirDrop Continuity)
    uint8_t addr1[11] = { 0x01, 0x4e, 0xfd, 0x07, 1u, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xc1 };
    assert(!opd_bt_process_host_pkt(&e, addr1, sizeof(addr1), 102u, EmitLog::emit, &host));
    uint8_t data1[37] = { 0x01, 0x4b, 0xfd, 33u, 1u, 11u, 0x02, 0x01, 0x1a, 0x07, 0xff, 0x4c, 0x00, 0x05, 0x12, 0x00, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, data1, sizeof(data1), 103u, EmitLog::emit, &host));
    uint8_t en1[6] = { 0x01, 0x4d, 0xfd, 2u, 1u, 1u };
    assert(!opd_bt_process_host_pkt(&e, en1, sizeof(en1), 104u, EmitLog::emit, &host));

    // Tick translates into Legacy LE Adv: 0x2005 -> 0x2006 -> 0x2008 -> 0x200a (1 in-flight at a time!)
    host.pkts.clear();
    opd_bt_engine_tick(&e, 110u, EmitLog::emit, &host);
    const uint16_t expectOps[4] = { 0x2005u, 0x2006u, 0x2008u, 0x200au };
    for (uint32_t i = 0; i < 4u; ++i) {
        uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
        uint32_t len = 0u;
        assert(opd_bt_pop_chip_cmd(&e, 110u + i * 5u, cmd, &len));
        assert(opd_bt_rd16(cmd + 1u) == expectOps[i]);
        // While 1 cmd is in-flight, next pop blocks cleanly
        uint8_t dummy[OPD_BT_CHIP_Q_PKT_MAX] = {};
        uint32_t dlen = 0u;
        assert(!opd_bt_pop_chip_cmd(&e, 111u + i * 5u, dummy, &dlen));
        // Simulate chip Command Complete -> MUST be absorbed (0 leaked to host!)
        uint8_t cc[7] = { 0x04, 0x0e, 0x04, 0x01, cmd[1], cmd[2], 0x00 };
        opd_bt_process_chip_pkt(&e, cc, sizeof(cc), 112u + i * 5u, EmitLog::emit, &host);
        assert(host.pkts.empty());
    }
    assert(e.hw_adv_on == 1u && e.madv_cc_ok == 4u && e.madv_cc_err == 0u);

    // 3. Remove instance 1 (0xFD49) -> sends 0x200a disable (0x00)
    uint8_t rm1[5] = { 0x01, 0x49, 0xfd, 1u, 1u };
    assert(!opd_bt_process_host_pkt(&e, rm1, sizeof(rm1), 200u, EmitLog::emit, &host));
    opd_bt_engine_tick(&e, 210u, EmitLog::emit, &host);
    uint8_t dis[OPD_BT_CHIP_Q_PKT_MAX] = {};
    uint32_t disLen = 0u;
    assert(opd_bt_pop_chip_cmd(&e, 210u, dis, &disLen));
    assert(opd_bt_rd16(dis + 1u) == 0x200au && dis[4] == 0x00u && e.hw_adv_on == 0u);
    uint8_t disCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x0a, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, disCc, sizeof(disCc), 212u, EmitLog::emit, &host);

    // 4. Real macOS 27.3 sequence while LE Scan (0x200C=1) is active:
    //    0xFD48 (plen=7 with random LE_Address) + 0xFD4A (plen=8 with chan_map @ p[10]) + 0xFD4B + 0xFD4D
    //    MUST bracket 0x2005 with 0x200C(0) .. 0x200C(1) so WCN7750 never returns 0x0C Command Disallowed!
    uint8_t scanOn[6] = { 0x01, 0x0c, 0x20, 0x02, 0x01, 0x01 };
    assert(opd_bt_process_host_pkt(&e, scanOn, sizeof(scanOn), 300u, EmitLog::emit, &host));
    assert(e.host_le_scan_on == 1u && e.host_le_scan_dup == 1u && e.host_cmd_inflight_cnt == 1u);
    uint8_t scanOnCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, scanOnCc, sizeof(scanOnCc), 301u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 1u && e.host_cmd_inflight_cnt == 0u);

    uint8_t crAddr[11] = { 0x01, 0x48, 0xfd, 0x07, 0x01, 0x33, 0x1e, 0x03, 0x44, 0x55, 0x66 };
    host.pkts.clear();
    assert(!opd_bt_process_host_pkt(&e, crAddr, sizeof(crAddr), 305u, EmitLog::emit, &host));
    uint8_t inst = host.pkts[0][7];
    assert(inst == 1u && e.madv[0].has_addr == 1u && e.madv[0].addr[0] == 0x33u);

    uint8_t prm8[12] = { 0x01, 0x4a, 0xfd, 0x08, inst, 0x22, 0x01, 0x22, 0x01, 0x03, 0x05, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, prm8, sizeof(prm8), 306u, EmitLog::emit, &host));
    assert(e.madv[0].min_int == 0x0122u && e.madv[0].chan_map == 0x05u);
    assert(!opd_bt_process_host_pkt(&e, data1, sizeof(data1), 307u, EmitLog::emit, &host));
    assert(!opd_bt_process_host_pkt(&e, en1, sizeof(en1), 308u, EmitLog::emit, &host));

    host.pkts.clear();
    opd_bt_engine_tick(&e, 310u, EmitLog::emit, &host);
    const uint16_t expectScanBracket[6] = { 0x200cu, 0x2005u, 0x200cu, 0x2006u, 0x2008u, 0x200au };
    for (uint32_t i = 0; i < 6u; ++i) {
        uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
        uint32_t len = 0u;
        assert(opd_bt_pop_chip_cmd(&e, 310u + i * 5u, cmd, &len));
        assert(opd_bt_rd16(cmd + 1u) == expectScanBracket[i]);
        if (i == 0u) assert(cmd[4] == 0x00u); // scan pause
        if (i == 2u) assert(cmd[4] == 0x01u && cmd[5] == 0x01u); // scan resume
        if (i == 3u) assert(cmd[9] == 0x01u && cmd[17] == 0x05u); // random own_addr + chan_map
        uint8_t cc[7] = { 0x04, 0x0e, 0x04, 0x01, cmd[1], cmd[2], 0x00 };
        opd_bt_process_chip_pkt(&e, cc, sizeof(cc), 312u + i * 5u, EmitLog::emit, &host);
    }
    assert(e.hw_adv_on == 1u && e.madv_cc_err == 0u);
}

void test_nvm_iterator() {
    // 1. Type 4 wrapper -> Type 2 inner payload with 3 tags (17, 36, 83)
    uint8_t nv[8 + (12 + 4) + (12 + 2) + (12 + 3)] = {};
    const uint32_t innerLen = (12 + 4) + (12 + 2) + (12 + 3);
    nv[0] = 4u;
    nv[4] = 2u;
    nv[5] = innerLen & 0xffu;
    nv[6] = (innerLen >> 8) & 0xffu;
    nv[7] = (innerLen >> 16) & 0xffu;
    // Tag 17 (len 4)
    nv[8] = 17u; nv[10] = 4u; nv[20] = 0x15u; nv[21] = 0x11u;
    // Tag 36 (len 2)
    uint32_t o36 = 8u + 16u;
    nv[o36] = 36u; nv[o36 + 2] = 2u; nv[o36 + 12] = 0xaa; nv[o36 + 13] = 0x55;
    // Tag 83 (len 3)
    uint32_t o83 = o36 + 14u;
    nv[o83] = 83u; nv[o83 + 2] = 3u; nv[o83 + 12] = 0x01; nv[o83 + 13] = 0x02; nv[o83 + 14] = 0x03;

    struct Seen {
        std::vector<uint16_t> ids;
        std::vector<uint16_t> lens;
        std::vector<uint8_t> firsts;
    } seen;
    auto cb = [](void *ctx, uint32_t idx, uint16_t tid, const uint8_t *d, uint16_t len) {
        auto *s = static_cast<Seen *>(ctx);
        assert(idx == s->ids.size());
        s->ids.push_back(tid);
        s->lens.push_back(len);
        s->firsts.push_back(len ? d[0] : 0u);
    };
    uint8_t wrap = 0u;
    uint32_t cnt = opd_bt_iter_orne_nvm(nv, sizeof(nv), &wrap, cb, &seen);
    assert(wrap == 4u && cnt == 3u);
    assert(seen.ids[0] == 17u && seen.lens[0] == 4u && seen.firsts[0] == 0x15u);
    assert(seen.ids[1] == 36u && seen.lens[1] == 2u && seen.firsts[1] == 0xaau);
    assert(seen.ids[2] == 83u && seen.lens[2] == 3u && seen.firsts[2] == 0x01u);
    assert(opd_bt_nvm_is_audio_tag(16u) && opd_bt_nvm_is_audio_tag(36u) && opd_bt_nvm_is_audio_tag(83u));
    assert(!opd_bt_nvm_is_audio_tag(2u));

    // 2. Direct Type 2 container (no Type 4 wrapper)
    uint8_t nv2[4 + 12 + 2] = {};
    nv2[0] = 2u; nv2[1] = 14u;
    nv2[4] = 44u; nv2[6] = 2u; nv2[16] = 0xde; nv2[17] = 0xad;
    Seen seen2;
    assert(opd_bt_iter_orne_nvm(nv2, sizeof(nv2), &wrap, cb, &seen2) == 1u);
    assert(wrap == 2u && seen2.ids[0] == 44u && seen2.firsts[0] == 0xdeu);

    // 3. Truncated / overflow lengths must never read OOB
    uint8_t bad1[6] = { 4, 0, 0, 0, 2, 0 };
    assert(opd_bt_iter_orne_nvm(bad1, sizeof(bad1), &wrap, cb, &seen2) == 0u);
    uint8_t bad2[20] = { 2, 16, 0, 0, 17, 0, 0xff, 0x00 }; // tlen=255 > remaining 4B
    Seen seen3;
    assert(opd_bt_iter_orne_nvm(bad2, sizeof(bad2), &wrap, cb, &seen3) == 0u && seen3.ids.empty());
}

void test_tx_guard_self_heal() {
    OpdBtTxGuard g;
    opd_bt_txguard_init(&g);
    assert(!opd_bt_txguard_should_skip_tx(&g));
    assert(opd_bt_txguard_tx_timeout_ms(&g, 16u) == OPD_BT_TXGUARD_BASE_TO_MS + 1u);

    // 1-2 transient failures followed by TX ok do NOT trip the fuse
    assert(!opd_bt_txguard_on_fail(&g, 1000u));
    assert(opd_bt_txguard_tx_timeout_ms(&g, 16u) == OPD_BT_TXGUARD_FAST_TO_MS + 1u);
    assert(!opd_bt_txguard_on_fail(&g, 1040u));
    assert(!g.wedged && g.consec_fail == 2u && g.trips == 0u);
    opd_bt_txguard_on_ok(&g);
    assert(g.consec_fail == 0u && !g.wedged);

    // 3 consecutive failures trip the fuse immediately, arm HW error + recovery, and short-circuit TX
    assert(!opd_bt_txguard_on_fail(&g, 2000u));
    assert(!opd_bt_txguard_on_fail(&g, 2040u));
    assert(opd_bt_txguard_on_fail(&g, 2080u));
    assert(g.wedged && g.trips == 1u && g.recover_pending && opd_bt_txguard_should_skip_tx(&g));
    assert(opd_bt_txguard_take_hw_err(&g));
    assert(!opd_bt_txguard_take_hw_err(&g)); // one-shot

    // Recovery succeeds -> clears wedged & consec_fail; fresh client right after does NOT double-recover
    opd_bt_txguard_begin_recovery(&g, 2100u);
    assert(!g.recover_pending && g.consec_recoveries == 1u);
    opd_bt_txguard_end_recovery(&g, true);
    assert(!g.wedged && g.recoveries == 1u);
    assert(!opd_bt_txguard_on_fresh_client(&g, true, 2200u));

    // Cooldown prevents immediate thrashing within 3000ms of last recovery
    assert(!opd_bt_txguard_on_fail(&g, 2500u));
    assert(!opd_bt_txguard_on_fail(&g, 2540u));
    assert(opd_bt_txguard_on_fail(&g, 2580u));
    assert(g.wedged && !g.recover_pending); // inside 3000ms cooldown

    // Fresh client after cooldown triggers clean recovery even from wedged state
    assert(!opd_bt_txguard_on_fresh_client(&g, true, 4000u)); // still < 2100 + 3000
    assert(opd_bt_txguard_on_fresh_client(&g, true, 5200u));
    assert(g.recover_pending && g.consec_recoveries == 0u);
    opd_bt_txguard_begin_recovery(&g, 5200u);
    opd_bt_txguard_end_recovery(&g, true);
    opd_bt_txguard_on_ok(&g);
    assert(g.consec_recoveries == 0u && !g.wedged);

    // Exhausting OPD_BT_TXGUARD_MAX_AUTO consecutive auto-recoveries stops runaway loops
    uint32_t t = 10000u;
    for (uint32_t k = 0u; k < OPD_BT_TXGUARD_MAX_AUTO; ++k) {
        t += 4000u;
        assert(!opd_bt_txguard_on_fail(&g, t));
        assert(!opd_bt_txguard_on_fail(&g, t + 40u));
        assert(opd_bt_txguard_on_fail(&g, t + 80u));
        assert(g.recover_pending);
        opd_bt_txguard_begin_recovery(&g, t + 100u);
        opd_bt_txguard_end_recovery(&g, true); // no healthy TX -> consec_recoveries increments
    }
    t += 4000u;
    assert(!opd_bt_txguard_on_fail(&g, t));
    assert(!opd_bt_txguard_on_fail(&g, t + 40u));
    assert(opd_bt_txguard_on_fail(&g, t + 80u));
    assert(g.wedged && !g.recover_pending); // auto-recovery budget exhausted
}

void test_sco_hfp_telemetry() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;
    assert(e.sco_conn_hdl == 0xffffu);

    // 1. Read_Buffer_Size (0x1005) CC: aclLen=1021, scoLen=240, aclNum=8, scoNum=4
    uint8_t rbs[14] = { 0x04, 0x0e, 0x0b, 0x01, 0x05, 0x10, 0x00,
                        0xfd, 0x03, 240u, 0x08, 0x00, 0x04, 0x00 };
    opd_bt_process_chip_pkt(&e, rbs, sizeof(rbs), 100u, EmitLog::emit, &host);
    assert(e.sco_buf_len == 240u && e.sco_buf_num == 4u);

    // 2. Write_Voice_Setting (0x0C26 = 0x0063 transparent) + Write_SCO_Flow_Control_Enable (0x0C2F = 1)
    uint8_t wvs[6] = { 0x01, 0x26, 0x0c, 0x02, 0x63, 0x00 };
    assert(opd_bt_process_host_pkt(&e, wvs, sizeof(wvs), 110u, EmitLog::emit, &host));
    assert(e.sco_last_voice_setting == 0x0063u);

    uint8_t sfc[5] = { 0x01, 0x2f, 0x0c, 0x01, 0x01 };
    assert(opd_bt_process_host_pkt(&e, sfc, sizeof(sfc), 115u, EmitLog::emit, &host));
    assert(e.sco_flow_ctrl_en == 1u);

    // 3. Setup_Synchronous_Connection (0x0428, 17B params, voice_setting=0x0003)
    uint8_t ssc[21] = { 0x01, 0x28, 0x04, 17u,
                        0x01, 0x00, 0x40, 0x1f, 0x00, 0x00, 0x40, 0x1f, 0x00, 0x00,
                        0x0d, 0x00, 0x03, 0x00, 0x02, 0xc0, 0x03 };
    assert(opd_bt_process_host_pkt(&e, ssc, sizeof(ssc), 120u, EmitLog::emit, &host));
    assert(e.sco_setup_cmds == 1u && e.sco_last_op == 0x0428u && e.sco_last_voice_setting == 0x0003u);

    // 4. Synchronous_Connection_Complete (0x2C): status=0, hdl=0x0002, rxLen=60, txLen=60, airMode=3 (transparent/mSBC)
    uint8_t scc[20] = { 0x04, 0x2c, 0x11, 0x00, 0x02, 0x00,
                        0xf3, 0xe3, 0xf0, 0x29, 0x98, 0xbc,
                        0x02, 0x0c, 0x02, 60u, 0x00, 60u, 0x00, 0x03 };
    opd_bt_process_chip_pkt(&e, scc, sizeof(scc), 130u, EmitLog::emit, &host);
    assert(e.sco_conn_hdl == 0x0002u && e.sco_conn_status == 0u &&
           e.sco_rx_pkt_len == 60u && e.sco_tx_pkt_len == 60u && e.sco_air_mode == 3u);

    // 5. SCO H4 TX/RX + Number_Of_Completed_Packets (0x13) for SCO handle 0x0002
    uint8_t scoOut[64] = { 0x03, 0x02, 0x00, 60u };
    assert(opd_bt_process_host_pkt(&e, scoOut, sizeof(scoOut), 140u, EmitLog::emit, &host));
    assert(e.sco_tx == 1u);
    uint8_t scoIn[64] = { 0x03, 0x02, 0x00, 60u };
    opd_bt_process_chip_pkt(&e, scoIn, sizeof(scoIn), 145u, EmitLog::emit, &host);
    assert(e.sco_rx == 1u);

    uint8_t nocp[12] = { 0x04, 0x13, 0x09, 0x02,
                         0x01, 0x00, 0x05, 0x00,  // ACL handle 1 (ignored for sco_nocp)
                         0x02, 0x00, 0x03, 0x00 }; // SCO handle 2 (+3)
    opd_bt_process_chip_pkt(&e, nocp, sizeof(nocp), 150u, EmitLog::emit, &host);
    assert(e.sco_nocp == 3u);

    // 6. Disconnection Complete (0x05) on handle 0x0002 clears sco_conn_hdl
    uint8_t disc[7] = { 0x04, 0x05, 0x04, 0x00, 0x02, 0x00, 0x13 };
    opd_bt_process_chip_pkt(&e, disc, sizeof(disc), 160u, EmitLog::emit, &host);
    assert(e.sco_conn_hdl == 0xffffu);
}

void test_sco_enh_translation_and_tag28() {
    // 1. Tag 28 (0x001C) patcher (Type 4 + Type 2 + safety)
    uint8_t nv4[8 + 12 + 4] = {};
    nv4[0] = 4u; nv4[1] = 20u;
    nv4[4] = 2u; nv4[5] = 16u;
    nv4[8] = 28u; nv4[10] = 4u;
    nv4[20] = 0x02u; nv4[21] = 0x02u; nv4[22] = 0x2cu; nv4[23] = 0x01u;
    assert(opd_bt_patch_orne_nvm_tag28_hci(nv4, sizeof(nv4)));
    assert(nv4[20] == 0x01u && nv4[21] == 0x01u && nv4[22] == 0x2cu && nv4[23] == 0x01u);

    uint8_t nv2[4 + 12 + 2] = {};
    nv2[0] = 2u; nv2[1] = 14u;
    nv2[4] = 28u; nv2[6] = 2u; nv2[16] = 0x02u; nv2[17] = 0x02u;
    assert(opd_bt_patch_orne_nvm_tag28_hci(nv2, sizeof(nv2)));
    assert(nv2[16] == 0x01u && nv2[17] == 0x01u);

    uint8_t nvShort[4 + 12 + 1] = {};
    nvShort[0] = 2u; nvShort[1] = 13u; nvShort[4] = 28u; nvShort[6] = 1u;
    assert(!opd_bt_patch_orne_nvm_tag28_hci(nvShort, sizeof(nvShort)));

    // 2. 0x0428 -> 0x043D translation: mode=1 on-chip mSBC (0x05) <-> 16kHz 16-bit Linear PCM (32000 B/s)
    const uint8_t sscMsbc[21] = {
        0x01, 0x28, 0x04, 17u,
        0x0b, 0x00,                   // handle = 0x000B
        0x40, 0x1f, 0x00, 0x00,       // tx_bw = 8000
        0x40, 0x1f, 0x00, 0x00,       // rx_bw = 8000
        0x0d, 0x00,                   // max_latency = 13ms
        0x03, 0x00,                   // voice_setting = 0x0003 (Transparent/WBS)
        0x02,                         // retrans_effort = 2
        0xc0, 0x03                    // pkt_type = 0x03C0
    };
    uint8_t enh[63] = {};
    assert(opd_bt_build_enh_sco_from_0428(sscMsbc, sizeof(sscMsbc), false, 1u, enh) == 63u);
    assert(enh[0] == 0x01u && opd_bt_rd16(enh + 1u) == 0x043du && enh[3] == 59u);
    assert(opd_bt_rd16(enh + 4u) == 0x000bu);
    assert(opd_bt_rd16(enh + 6u) == 8000u && opd_bt_rd16(enh + 10u) == 8000u);
    assert(enh[14] == 0x05u && enh[19] == 0x05u);         // airFmt = mSBC (on-chip codec!)
    assert(opd_bt_rd16(enh + 24u) == 60u && opd_bt_rd16(enh + 26u) == 60u);
    assert(opd_bt_rd16(enh + 28u) == 32000u && opd_bt_rd16(enh + 32u) == 32000u);
    assert(enh[36] == 0x04u && enh[41] == 0x04u);         // hostFmt = Linear PCM
    assert(opd_bt_rd16(enh + 46u) == 16u && opd_bt_rd16(enh + 48u) == 16u);
    assert(enh[50] == 0x02u && enh[51] == 0x02u);         // PCM fmt = 2's complement
    assert(enh[54] == 0x00u && enh[55] == 0x00u);         // Input/Output_Data_Path = HCI
    assert(opd_bt_rd16(enh + 58u) == 13u);                // Max_Latency
    assert(opd_bt_rd16(enh + 60u) == 0x03c0u);            // Packet_Type
    assert(enh[62] == 0x02u);                             // Retransmission_Effort

    // 2b. mode=2 Transparent passthrough (air=0x03, host=0x03, 8000 B/s)
    assert(opd_bt_build_enh_sco_from_0428(sscMsbc, sizeof(sscMsbc), true, 2u, enh) == 63u);
    assert(enh[14] == 0x03u && enh[19] == 0x03u && enh[36] == 0x03u && enh[41] == 0x03u);
    assert(opd_bt_rd16(enh + 28u) == 8000u && opd_bt_rd16(enh + 46u) == 8u && enh[50] == 0x00u);

    // 3. 0x0428 -> 0x043D translation (CVSD Linear PCM vs wbs_hint override vs mode=4 force CVSD)
    uint8_t sscCvsd[21];
    memcpy(sscCvsd, sscMsbc, sizeof(sscCvsd));
    sscCvsd[16] = 0x60u; sscCvsd[17] = 0x00u; // CVSD voice_setting=0x0060
    assert(opd_bt_build_enh_sco_from_0428(sscCvsd, sizeof(sscCvsd), false, 1u, enh) == 63u);
    assert(enh[14] == 0x02u && enh[19] == 0x02u);         // airFmt = CVSD
    assert(opd_bt_rd16(enh + 28u) == 16000u && opd_bt_rd16(enh + 32u) == 16000u);
    assert(enh[36] == 0x04u && enh[41] == 0x04u);         // hostFmt = Linear PCM
    assert(opd_bt_rd16(enh + 46u) == 16u && opd_bt_rd16(enh + 48u) == 16u);
    assert(enh[50] == 0x02u && enh[51] == 0x02u);         // PCM fmt = 2's complement
    assert(enh[54] == 0x00u && enh[55] == 0x00u);         // HCI data path

    // wbs_hint=true promotes even vs=0x0060 to on-chip mSBC (0x05 -> Linear PCM 32000 B/s)
    assert(opd_bt_build_enh_sco_from_0428(sscCvsd, sizeof(sscCvsd), true, 1u, enh) == 63u);
    assert(enh[14] == 0x05u && enh[36] == 0x04u && opd_bt_rd16(enh + 28u) == 32000u);

    // mode=4 forces CVSD even when vs=0x0003 & wbs_hint=true
    assert(opd_bt_build_enh_sco_from_0428(sscMsbc, sizeof(sscMsbc), true, 4u, enh) == 63u);
    assert(enh[14] == 0x02u && enh[36] == 0x04u && opd_bt_rd16(enh + 28u) == 16000u);

    // Reject short / wrong opcode
    assert(opd_bt_build_enh_sco_from_0428(sscMsbc, 20u, false, 1u, enh) == 0u);

    // 4. Broadcom 0xFD02 sets sco_wbs_hint; 0x0F CS rewrites 0x043D -> 0x0428; internal 0x0C2F CC absorbed
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;
    assert(e.sco_mode == 1u && !e.sco_wbs_hint);

    uint8_t wbsOn[6] = { 0x01, 0x02, 0xfd, 0x02, 0x01, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, wbsOn, sizeof(wbsOn), 10u, EmitLog::emit, &host));
    assert(e.sco_wbs_hint);
    assert(host.pkts.size() == 1u && host.pkts[0][6] == 0x00u);

    host.pkts.clear();
    e.sco_enh_pending = true;
    uint8_t csOk[7] = { 0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04 };
    opd_bt_process_chip_pkt(&e, csOk, sizeof(csOk), 20u, EmitLog::emit, &host);
    assert(!e.sco_enh_pending);
    assert(host.pkts.size() == 1u && opd_bt_rd16(host.pkts[0].data() + 5u) == 0x0428u);
    assert(e.chip_err_count == 0u);

    // Non-zero CS (0x12) still rewrites back to 0x0428 for bluetoothd AND records 0x043D error
    host.pkts.clear();
    e.sco_enh_pending = true;
    uint8_t csErr[7] = { 0x04, 0x0f, 0x04, 0x12, 0x01, 0x3d, 0x04 };
    opd_bt_process_chip_pkt(&e, csErr, sizeof(csErr), 30u, EmitLog::emit, &host);
    assert(!e.sco_enh_pending);
    assert(host.pkts.size() == 1u && opd_bt_rd16(host.pkts[0].data() + 5u) == 0x0428u && host.pkts[0][3] == 0x12u);
    assert(e.chip_err_count == 1u && e.chip_errs[0].op == 0x043du && e.chip_errs[0].status == 0x12u);

    // Internally-sent 0x0C2F CC is absorbed without confusing bluetoothd
    host.pkts.clear();
    e.sco_fc_pending = true;
    uint8_t fcCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x2f, 0x0c, 0x00 };
    opd_bt_process_chip_pkt(&e, fcCc, sizeof(fcCc), 40u, EmitLog::emit, &host);
    assert(!e.sco_fc_pending && host.pkts.empty());
}

void test_hci_scan_serialization_bug3() {
    OpdBtEngine e;
    opd_bt_engine_init(&e);
    EmitLog host;

    // 1. Concurrent Multi-Adv rotation + host 0x200C(0) -> 0x200B (exact Bug #3 race):
    //    Host turns scan ON and chip ACKs -> hw_le_scan_on=1
    uint8_t scanOn[6] = { 0x01, 0x0c, 0x20, 0x02, 0x01, 0x01 };
    assert(opd_bt_process_host_pkt(&e, scanOn, sizeof(scanOn), 100u, EmitLog::emit, &host));
    assert(e.host_cmd_inflight_cnt == 1u && e.hw_le_scan_on == 0u);
    uint8_t scanCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x0c, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, scanCc, sizeof(scanCc), 101u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 1u && e.host_cmd_inflight_cnt == 0u);

    // Multi-Adv queues [0x200C(0), 0x2005, 0x200C(1), 0x2006, 0x2008, 0x200A]
    uint8_t cr1[11] = { 0x01, 0x48, 0xfd, 0x07, 0x01, 0x11, 0x22, 0x33, 0x44, 0x55, 0xc1 };
    assert(!opd_bt_process_host_pkt(&e, cr1, sizeof(cr1), 102u, EmitLog::emit, &host));
    uint8_t en1[6] = { 0x01, 0x4d, 0xfd, 0x02, 1u, 1u };
    assert(!opd_bt_process_host_pkt(&e, en1, sizeof(en1), 103u, EmitLog::emit, &host));
    opd_bt_engine_tick(&e, 105u, EmitLog::emit, &host);

    // Pop 0x200C(0) -> madv_scan_paused=1; chip ACKs -> hw_le_scan_on=0, madv_scan_paused still 1
    uint8_t cmd[OPD_BT_CHIP_Q_PKT_MAX] = {};
    uint32_t clen = 0u;
    assert(opd_bt_pop_chip_cmd(&e, 106u, cmd, &clen));
    assert(opd_bt_rd16(cmd + 1u) == 0x200cu && cmd[4] == 0x00u && e.madv_scan_paused == 1u);
    opd_bt_process_chip_pkt(&e, scanCc, sizeof(scanCc), 107u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 0u && e.madv_scan_paused == 1u);

    // Pop 0x2005 and ACK
    assert(opd_bt_pop_chip_cmd(&e, 108u, cmd, &clen) && opd_bt_rd16(cmd + 1u) == 0x2005u);
    uint8_t addrCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x05, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, addrCc, sizeof(addrCc), 109u, EmitLog::emit, &host);

    // Now suppose host sends 0x200C(0) while internal 0x200C(1) is still queued in chip_q:
    // MUST purge queued 0x200C(1), locally ACK 0x200C(0) (since hw_le_scan_on==0), and clear madv_scan_paused!
    host.pkts.clear();
    uint8_t scanOff[6] = { 0x01, 0x0c, 0x20, 0x02, 0x00, 0x00 };
    assert(!opd_bt_process_host_pkt(&e, scanOff, sizeof(scanOff), 110u, EmitLog::emit, &host));
    assert(host.pkts.size() == 1u && opd_bt_rd16(host.pkts[0].data() + 4u) == 0x200cu && host.pkts[0][6] == 0x00u);
    assert(e.host_le_scan_on == 0u && e.hw_le_scan_on == 0u && e.madv_scan_paused == 0u && e.host_cmd_inflight_cnt == 0u);

    // Next popped internal command MUST be 0x2006 (NOT stale 0x200C(1)!), and host 0x200B blocks internal pop while inflight
    uint8_t scanParam[11] = { 0x01, 0x0b, 0x20, 0x07, 0x01, 0x40, 0x00, 0x30, 0x00, 0x01, 0x00 };
    assert(opd_bt_process_host_pkt(&e, scanParam, sizeof(scanParam), 111u, EmitLog::emit, &host));
    assert(e.host_cmd_inflight_cnt == 1u);
    assert(!opd_bt_pop_chip_cmd(&e, 112u, cmd, &clen)); // blocked while host 0x200B inflight!
    uint8_t paramCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x0b, 0x20, 0x00 };
    opd_bt_process_chip_pkt(&e, paramCc, sizeof(paramCc), 113u, EmitLog::emit, &host);
    assert(e.host_cmd_inflight_cnt == 0u);
    assert(opd_bt_pop_chip_cmd(&e, 114u, cmd, &clen) && opd_bt_rd16(cmd + 1u) == 0x2006u);

    // 2. 0x0F Command Status (incl. rewritten 0x043D -> 0x0428) decrements host_cmd_inflight_cnt
    opd_bt_engine_clear_links(&e);
    uint8_t ssc[21] = { 0x01, 0x28, 0x04, 17u };
    assert(opd_bt_process_host_pkt(&e, ssc, sizeof(ssc), 200u, EmitLog::emit, &host));
    assert(e.host_cmd_inflight_cnt == 1u);
    e.sco_enh_pending = true;
    uint8_t cs[7] = { 0x04, 0x0f, 0x04, 0x00, 0x01, 0x3d, 0x04 };
    opd_bt_process_chip_pkt(&e, cs, sizeof(cs), 201u, EmitLog::emit, &host);
    assert(e.host_cmd_inflight_cnt == 0u);

    // 3. Pipelined host 0x200C(1) + 0x200C(0): second 0x200C(0) MUST be forwarded (NOT locally acked!)
    //    because host_scan_q_cnt == 1 (first 0x200C(1) is still in flight on the chip)!
    opd_bt_engine_clear_links(&e);
    assert(opd_bt_process_host_pkt(&e, scanOn, sizeof(scanOn), 300u, EmitLog::emit, &host));
    assert(e.host_scan_q_cnt == 1u && e.hw_le_scan_on == 0u);
    assert(opd_bt_process_host_pkt(&e, scanOff, sizeof(scanOff), 301u, EmitLog::emit, &host));
    assert(e.host_scan_q_cnt == 2u && e.host_cmd_inflight_cnt == 2u);
    // First CC completes 0x200C(1) -> hw_le_scan_on=1; second CC completes 0x200C(0) -> hw_le_scan_on=0
    opd_bt_process_chip_pkt(&e, scanCc, sizeof(scanCc), 302u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 1u && e.host_scan_q_cnt == 1u && e.host_cmd_inflight_cnt == 1u);
    opd_bt_process_chip_pkt(&e, scanCc, sizeof(scanCc), 303u, EmitLog::emit, &host);
    assert(e.hw_le_scan_on == 0u && e.host_scan_q_cnt == 0u && e.host_cmd_inflight_cnt == 0u);

    // 4. Redundant host 0x200C(0) when hw_le_scan_on == 0 & no scan inflight -> locally acked
    host.pkts.clear();
    assert(!opd_bt_process_host_pkt(&e, scanOff, sizeof(scanOff), 305u, EmitLog::emit, &host));
    assert(host.pkts.size() == 1u && host.pkts[0][6] == 0x00u && e.host_cmd_inflight_cnt == 0u);

    // 5. Internal 0x0C2F queued via chip_q clears intern_inflight_op on CC without wedging
    uint8_t fcCmd[5] = { 0x01, 0x2f, 0x0c, 0x01, 0x01 };
    assert(opd_bt_push_chip_cmd(&e, fcCmd, sizeof(fcCmd)));
    assert(opd_bt_pop_chip_cmd(&e, 400u, cmd, &clen) && opd_bt_rd16(cmd + 1u) == 0x0c2fu);
    assert(e.intern_inflight_op == 0x0c2fu);
    host.pkts.clear();
    uint8_t fcCc2[7] = { 0x04, 0x0e, 0x04, 0x01, 0x2f, 0x0c, 0x00 };
    opd_bt_process_chip_pkt(&e, fcCc2, sizeof(fcCc2), 401u, EmitLog::emit, &host);
    assert(e.intern_inflight_op == 0u && host.pkts.empty());

    // 6. Internal 0x2005 CC failure invalidates hw_rand_addr_valid so next rotation retries
    e.hw_rand_addr_valid = 1u;
    uint8_t randCmd[10] = { 0x01, 0x05, 0x20, 0x06, 1, 2, 3, 4, 5, 6 };
    assert(opd_bt_push_chip_cmd(&e, randCmd, sizeof(randCmd)));
    assert(opd_bt_pop_chip_cmd(&e, 500u, cmd, &clen) && opd_bt_rd16(cmd + 1u) == 0x2005u);
    uint8_t addrFailCc[7] = { 0x04, 0x0e, 0x04, 0x01, 0x05, 0x20, 0x0c };
    opd_bt_process_chip_pkt(&e, addrFailCc, sizeof(addrFailCc), 501u, EmitLog::emit, &host);
    assert(e.hw_rand_addr_valid == 0u && e.intern_inflight_op == 0u);
}

// Simulated controller for the bring-up retry loop. Status values are the ones an OPD2515 on
// OPD2515_16.0.10.500(CN01) returned for ornbtfw10.tlv: "bad CC at seg 837 (found=1 st=1)" and
// "(found=1 st=16)"; the same unit accepted ornbtfw10.mbn.
struct FwAttempt { bool found; int status; };

struct FwRun { bool ok; bool use_mbn; std::vector<bool> tried_mbn; };

template <typename Ctl>
FwRun run_bringup(bool start_mbn, Ctl ctl) {
    FwRun run{};
    OpdBtFwRetry r;
    opd_bt_fw_retry_init(&r, start_mbn);
    for (;;) {
        run.tried_mbn.push_back(r.use_mbn);
        assert(run.tried_mbn.size() <= 3u);
        FwAttempt a = ctl(r.use_mbn, (unsigned)run.tried_mbn.size());
        if (a.found && a.status == 0) { run.ok = true; break; }
        if (!opd_bt_fw_retry_failed(&r, opd_bt_fw_rejected(a.found, a.status))) break;
    }
    run.use_mbn = r.use_mbn;
    return run;
}

void test_rampatch_container_retry() {
    using V = std::vector<bool>;
    for (int st : { 1, 16 }) {
        // Controller that refuses .tlv and accepts .mbn: up on the second attempt, choice kept.
        FwRun a = run_bringup(false, [st](bool mbn, unsigned) { return FwAttempt{ true, mbn ? 0 : st }; });
        assert(a.ok && a.use_mbn && (a.tried_mbn == V{ false, true }));
        // Mirror case.
        FwRun b = run_bringup(true, [st](bool mbn, unsigned) { return FwAttempt{ true, mbn ? st : 0 }; });
        assert(b.ok && !b.use_mbn && (b.tried_mbn == V{ true, false }));
    }
    // .tlv accepted first time: .mbn is never tried.
    FwRun c = run_bringup(false, [](bool, unsigned) { return FwAttempt{ true, 0 }; });
    assert(c.ok && !c.use_mbn && (c.tried_mbn == V{ false }));
    // No Command Complete (timeout / HW error): same container, two attempts.
    FwRun d = run_bringup(false, [](bool, unsigned) { return FwAttempt{ false, -1 }; });
    assert(!d.ok && !d.use_mbn && (d.tried_mbn == V{ false, false }));
    // .tlv-only controller with one spurious rejection still gets its second .tlv attempt.
    FwRun e = run_bringup(false, [](bool mbn, unsigned n) { return FwAttempt{ true, (mbn || n == 1u) ? 1 : 0 }; });
    assert(e.ok && !e.use_mbn && (e.tried_mbn == V{ false, true, false }));
    // Timeout, then rejection: the other container is still tried.
    FwRun f = run_bringup(false, [](bool mbn, unsigned n) {
        return n == 1u ? FwAttempt{ false, -1 } : FwAttempt{ true, mbn ? 0 : 1 }; });
    assert(f.ok && f.use_mbn && (f.tried_mbn == V{ false, false, true }));
    // Both refused: bounded, and the initial choice is restored for the next power-on.
    for (bool start : { false, true }) {
        FwRun g = run_bringup(start, [](bool, unsigned) { return FwAttempt{ true, 1 }; });
        assert(!g.ok && g.use_mbn == start && g.tried_mbn.size() == 3u);
    }
}

} // namespace

int main() {
    test_rampatch_container_retry();
    test_nvm_patcher();
    test_nvm_iterator();
    test_symmetric_ibs();
    test_h4_framers_and_resync();
    test_hci_shims_and_soft_rewrite();
    test_lerdy_and_lesec();
    test_ble_multiadv_vsc_translation();
    test_tx_guard_self_heal();
    test_sco_hfp_telemetry();
    test_sco_enh_translation_and_tag28();
    test_hci_scan_serialization_bug3();
    std::printf("PASS: real-source Mac host BT suite (Rampatch container retry + Orne NVM + QCA IBS + H4 4400B + macOS 27.3 HCI shims + lerdy + lesec + BLE MultiAdv + Bug#3 Scan Serialization + TxGuard + HFP/SCO 0x043D) 100%% GREEN!\n");
    return 0;
}
