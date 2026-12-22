// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host C++ unit test suite for OPD2515 AWDL L2 protocol engine.
// Compiles directly against board/opd2515/package/Opd2515AwdlProto.h under ASan+UBSan.
#include "Opd2515AwdlProto.h"
#include "Opd2515WifiAwdlCore.h"

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace opd2515_awdl;

namespace {

void test_vdev_guard_and_mac_country() {
    assert(isAllowedAwdlVdevType(kWmiVdevTypeAp));
    assert(!isAllowedAwdlVdevType(kWmiVdevTypeIbss));
    assert(!isAllowedAwdlVdevType(kWmiVdevTypeOcb));
    assert(!isAllowedAwdlVdevType(2u));

    const uint8_t en0[6] = { 0xd2, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    uint8_t awdl[6] = {};
    deriveAwdlMac(en0, awdl);
    assert(awdl[0] == 0xd6u && (awdl[0] & 0x03u) == 0x02u); // local unicast, distinct from en0
    assert(memcmp(awdl + 1, en0 + 1, 5u) == 0);

    uint8_t seq[16] = {};
    uint8_t pri = 0u, sec = 0u;
    fillCountryChanSeq("CN", seq, &pri, &sec);
    assert(pri == 149u && sec == 6u && seq[0] == 149u && seq[8] == 6u);
    {
        uint32_t priSlots = 0u, zeroSlots = 0u;
        for (uint32_t s = 0u; s < 16u; ++s) {
            if (seq[s] == 149u) priSlots++;
            else if (seq[s] == 0u) zeroSlots++;
        }
        assert(priSlots == 11u && zeroSlots == 4u); // Apple MCC-balanced 11/16 pri + 4/16 en0 MCC + slot 8 sec
    }
    assert(chanToFreqMhz(149u) == 5745u && freqMhzToChan(5745u) == 149u);
    assert(chanToFreqMhz(6u) == 2437u && freqMhzToChan(2437u) == 6u);
    assert(chanToFreqMhz(44u) == 5220u && freqMhzToChan(5220u) == 44u);

    fillCountryChanSeq("US", seq, &pri, &sec);
    assert(pri == 44u && sec == 149u);
    fillCountryChanSeq("DE", seq, &pri, &sec);
    assert(pri == 44u && sec == 6u);
}

void test_action_frame_roundtrip_and_apple_sample() {
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    const uint8_t peerMac[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };

    AwdlBuildActionParams p{};
    p.subtype         = kAwdlSubtypePsf;
    p.srcMac          = peerMac;
    p.seq80211        = 42u;
    p.phyTxTimeUs     = 0x12345678u;
    p.targetTxTimeUs  = 0x12345600u;
    p.masterChan      = 149u;
    p.nextAwChan      = 149u;
    p.nextAwSeq       = 77u;
    fillCountryChanSeq("CN", p.chanSeq, nullptr, nullptr);
    memcpy(p.topMaster, peerMac, 6u);
    p.topMasterMetric = 440u; // typical real Mac election metric
    p.selfMetric      = 440u;
    p.distToMaster    = 0u;
    p.masterCounter   = 5u;

    uint8_t frame[512] = {};
    uint32_t flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    assert(flen > 150u && flen < sizeof(frame));
    assert(isAwdlActionFrame80211(frame, flen));
    assert(memcmp(frame + 16u, kAwdlBssid, 6u) == 0);

    ParsedAwdlAction parsed{};
    AwdlDropCounters drops{};
    assert(parseAwdlActionBody(frame + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                               frame + 10u, frame + 16u, &parsed, &drops));
    assert(parsed.valid && parsed.subtype == kAwdlSubtypePsf && parsed.version == 0x10u);
    assert(parsed.phyTxTime == 0x12345678u && parsed.targetTxTime == 0x12345600u);
    assert(parsed.hasSyncParams && parsed.masterChan == 149u && parsed.nextAwSeq == 77u);
    assert(parsed.hasChanSeq && parsed.chanSeqEncoding == kChanEncOpClass);
    assert(parsed.chanSeq[0] == 149u && parsed.chanSeq[8] == 6u);
    assert(parsed.hasElection && parsed.topMasterMetric == 440u && parsed.selfMetric == 440u);
    assert(memcmp(parsed.topMaster, peerMac, 6u) == 0);
    assert(parsed.hasVersion && parsed.peerVer == 0x42u && parsed.devClass == 0x01u);
    assert(drops.afTruncTlv == 0u && drops.afBadOui == 0u);

    // Verify exact Apple/OWL TLV wire IDs and lengths inside emitted frame body:
    //   TLV 0x04 SyncParams = 73 B, TLV 0x05 ElectionV1 = 21 B, TLV 0x12 ChanSeq = 41 B, TLV 0x18 ElectionV2 = 40 B, TLV 0x0c DataPath = 15 B
    {
        const uint8_t *b = frame + kAwdl80211MgmtHdr;
        uint32_t blen = flen - kAwdl80211MgmtHdr;
        uint32_t pos = kAwdlAfHdrLen;
        bool sawSync = false, sawEl1 = false, sawCs = false, sawEl2 = false, sawDp = false;
        while (pos + 3u <= blen) {
            uint8_t t = b[pos];
            uint16_t l = rdLe16(b + pos + 1u);
            if (t == kTlvSyncParams)    { assert(l == 73u); sawSync = true; }
            if (t == kTlvElectionV1)    { assert(l == 21u); sawEl1  = true; }
            if (t == kTlvChanSeq)       { assert(l == 41u && b[pos + 4u] == kChanEncOpClass); sawCs = true; }
            if (t == kTlvElectionV2)    { assert(l == 40u); sawEl2  = true; }
            if (t == kTlvDataPathState) { assert(l == 15u); sawDp   = true; }
            pos += 3u + l;
        }
        assert(sawSync && sawEl1 && sawCs && sawEl2 && sawDp);
    }

    // Regression: parse exact real macOS 27 Host Mac MIF SyncParams (73B, legacy enc=1 with 40MHz ch54->56, ch151->149)
    {
        uint8_t realMif[16 + 3 + 73] = {
            0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03, 0x00,
            0x15, 0x3d, 0xda, 0xaf, 0x81, 0x3c, 0xda, 0xaf,
            0x04, 0x49, 0x00,
            0x95, 0x1a, 0x00, 0x00, 0x00, 0x10, 0x00, 0x6e, 0x00, 0x00, 0x18,
            0x10, 0x00, 0x10, 0x00, 0x00, 0x00, 0x03, 0x03, 0x03, 0x03,
            0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd, 0x04, 0x00, 0x8a, 0x08, 0x00, 0x00,
            0x0f, 0x01, 0x00, 0x03, 0xff, 0xff,
            0x1e, 0x36, 0x00, 0x00, 0x1d, 0x97, 0x00, 0x00, 0x00, 0x00, 0x1d, 0x97,
            0x00, 0x00, 0x00, 0x00, 0x11, 0x06, 0x00, 0x00, 0x1d, 0x97
        };
        ParsedAwdlAction rp{};
        assert(parseAwdlActionBody(realMif, sizeof(realMif), peerMac, kAwdlBssid, &rp, &drops));
        assert(rp.hasSyncParams && rp.masterChan == 149u && rp.nextAwSeq == 0x088au && rp.txDownCounter == 0x001au);
        assert(rp.hasChanSeq && rp.chanSeq[0] == 56u && rp.chanSeq[2] == 149u && rp.chanSeq[8] == 6u && rp.chanSeq[10] == 149u);
    }

    // Truncated TLV must increment counter and never OOB
    uint8_t bad[24] = { 0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x00, 0x00,
                        0,0,0,0, 0,0,0,0,
                        0x04, 0xff, 0x00, 0x01, 0x02 }; // claims len=255 with only 2B left
    ParsedAwdlAction paBad{};
    assert(parseAwdlActionBody(bad, sizeof(bad), peerMac, kAwdlBssid, &paBad, &drops));
    assert(drops.afTruncTlv == 1u);

    // Self-loop action frame dropped cleanly
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    assert(st.onRxActionBody(frame + 24u, flen - 24u, selfMac, kAwdlBssid, -35, 5745u, 1000000ULL, 1000u) == nullptr);
    assert(st.drops.afSelfLoop == 1u);
}

void test_raw80211_ethernet_roundtrip() {
    // Build synthetic IPv6 ICMPv6 echo request Ethernet frame
    uint8_t eth[14 + 48] = {};
    const uint8_t da[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    const uint8_t sa[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    memcpy(eth + 0u, da, 6u);
    memcpy(eth + 6u, sa, 6u);
    eth[12] = 0x86u; eth[13] = 0xddu; // IPv6
    eth[14] = 0x60u; // IPv6 version 6
    for (uint32_t i = 15u; i < sizeof(eth); ++i) eth[i] = static_cast<uint8_t>(i ^ 0x5au);

    uint8_t raw[256] = {};
    AwdlDropCounters drops{};
    uint32_t rawLen = encapEthToAwdlRaw80211(eth, sizeof(eth), kAwdlBssid, 123u, 9u, raw, sizeof(raw), &drops);
    assert(rawLen == kAwdlRawDataHdrLen + 48u);
    assert(raw[0] == 0x88u && raw[1] == 0x00u); // QoS Data, ToDS=0 FromDS=0
    assert(memcmp(raw + 16u, kAwdlBssid, 6u) == 0);
    assert(memcmp(raw + 26u, kAwdlLlcSnap, 8u) == 0);
    assert(raw[34] == 0x03u && raw[35] == 0x04u);

    uint8_t outEth[256] = {};
    uint32_t outLen = decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops);
    assert(outLen == sizeof(eth));
    assert(memcmp(outEth, eth, sizeof(eth)) == 0);

    // Non-AWDL LLC rejected with drop counter
    raw[30] = 0x99u;
    assert(decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops) == 0u);
    assert(drops.dataRxBadLlc == 1u);

    // ToDS=1 infrastructure frame rejected
    raw[30] = kAwdlLlcSnap[4];
    raw[1] = 0x01u;
    assert(decapAwdlRaw80211ToEth(raw, rawLen, outEth, sizeof(outEth), &drops) == 0u);
    assert(drops.dataRxBadDs == 1u);
}

void test_tsf_clock_and_wrap() {
    AwdlTsfClock clk{};
    // Calibrate at TSF = 0x00000001_ffffff00 us (256 us before 32-bit wrap!)
    clk.calibrate(0x00000001ffffff00ULL, 1000000ULL, 19200000ULL);
    // +19200 ticks = +1000 us -> crosses 32-bit boundary to 0x00000002_000002e8
    uint64_t nowTsf = clk.nowTsfUs(1019200ULL);
    assert(nowTsf == 0x00000002000002e8ULL);

    // Reconstruct RX TSF from l32 just before and after wrap
    uint64_t rxBefore = AwdlTsfClock::reconstructRxTsf64(0xffffff80u, nowTsf);
    assert(rxBefore == 0x00000001ffffff80ULL);
    uint64_t rxAfter = AwdlTsfClock::reconstructRxTsf64(0x00000300u, nowTsf);
    assert(rxAfter == 0x0000000200000300ULL);

    uint8_t seq[16] = {};
    fillCountryChanSeq("CN", seq, nullptr, nullptr);
    assert(AwdlTsfClock::slotIndex(0ULL) == 0u);
    assert(AwdlTsfClock::activeChanForTsf(0ULL, seq, 149u) == 149u);
    assert(AwdlTsfClock::slotIndex(8ULL * kAwdlSlotUs) == 8u);
    assert(AwdlTsfClock::activeChanForTsf(8ULL * kAwdlSlotUs, seq, 149u) == 6u);
}

void test_election_and_lru_peer_table() {
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    assert(st.isMaster && st.topMasterMetric == 60u);

    // Peer 1 (metric 440) outranks self -> becomes topMaster, dist=1
    uint8_t mac1[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0x01 };
    AwdlBuildActionParams p{};
    p.srcMac = mac1;
    memcpy(p.topMaster, mac1, 6u);
    p.topMasterMetric = 440u;
    p.selfMetric = 440u;
    fillCountryChanSeq("CN", p.chanSeq, nullptr, nullptr);

    uint8_t frame[512] = {};
    uint32_t flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
    bool wasNew = false;
    auto *e1 = st.onRxActionBody(frame + 24u, flen - 24u, mac1, kAwdlBssid, -32, 5745u, 5000000ULL, 1000u, nullptr, &wasNew);
    assert(e1 && wasNew && !st.isMaster && st.topMasterMetric == 440u && st.distToMaster == 1u);
    assert(memcmp(st.topMaster, mac1, 6u) == 0);

    // Fill 16 more peers to exercise bounded 16-slot LRU eviction (zero leak!)
    for (uint32_t i = 2u; i <= 18u; ++i) {
        uint8_t pm[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, static_cast<uint8_t>(i) };
        p.srcMac = pm;
        memcpy(p.topMaster, pm, 6u);
        p.topMasterMetric = 100u + i;
        flen = buildAwdlActionFrame80211(frame, sizeof(frame), p);
        uint8_t evMac[6] = {};
        bool evicted = false;
        assert(st.onRxActionBody(frame + 24u, flen - 24u, pm, kAwdlBssid, -50, 5745u, 5000000ULL + i * 1000u,
                                 1000u + i * 100u, nullptr, nullptr, evMac, &evicted) != nullptr);
        if (i == 17u) {
            assert(evicted && memcmp(evMac, mac1, 6u) == 0); // oldest peer (mac1) evicted!
        }
    }
    assert(st.activePeerCount() == kAwdlMaxPeers);
    assert(st.drops.peerTableEvict == 2u);
    // Now highest remaining peer is #18 (metric 118)
    assert(!st.isMaster && st.topMasterMetric == 118u);

    // Expire all peers after timeout -> election falls back cleanly to self
    uint8_t expired[kAwdlMaxPeers][6] = {};
    uint32_t nExp = st.expirePeers(100000u, kAwdlPeerTimeoutMs, expired, kAwdlMaxPeers);
    assert(nExp == kAwdlMaxPeers && st.activePeerCount() == 0u);
    assert(st.isMaster && memcmp(st.topMaster, selfMac, 6u) == 0);
}

void test_iouc_ring_and_core_ioctls() {
    // 1. Verify 64 KiB IOUC event pipe ring writer (48B meta, wrap padding, bad read_offset guard)
    static uint8_t ring[OPD_AWDL_IOUC_RING_BYTES];
    memset(ring, 0, sizeof(ring));
    volatile opd_awdl_iouc_ring_state rstate = { 0u, 0u };
    uint16_t seq = 0u;
    uint32_t avail = 1u;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq,
                                    SHENG_A80211_EV_DRIVER_AVAILABLE, "awdl0",
                                    &avail, sizeof(avail), 123u, 456u) == 1);
    assert(seq == 1u && rstate.write_offset == 52u);
    opd_awdl_iouc_event_meta meta{};
    memcpy(&meta, ring, sizeof(meta));
    assert(meta.state == OPD_AWDL_IOUC_STATE_VALID && meta.event_code == SHENG_A80211_EV_DRIVER_AVAILABLE &&
           meta.payload_length == 4u && strcmp(meta.ifname, "awdl0") == 0);
    // Corrupted unaligned userspace read_offset must be safely rejected
    rstate.read_offset = 3u;
    assert(opd_awdl_iouc_ring_write(ring, sizeof(ring), &rstate, &seq, 46u, "awdl0", &avail, 4u, 1u, 2u) == 0);

    // 2. Verify Opd2515WifiAwdlCore.h IOCTL dispatch + EV_AWDL_AF_RX + ND6ALT + sleep quiesce
    auto *core = new sheng_awdl_ioctl_state();
    const uint8_t primaryMac[6] = { 0xd2, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    sheng_awdl_state_init(core, primaryMac);
    assert(core->mac[0] == 0xd6u);

    struct MockOps {
        int cfgCalls = 0, sleepCalls = 0, linkUp = 0;
        opd_awdl_status st{};
    } mock;
    sheng_awdl_ops ops{};
    ops.ctx = &mock;
    ops.configure = [](void *c, int en, uint32_t mode, const uint8_t *) -> int {
        auto *m = static_cast<MockOps *>(c);
        m->cfgCalls++;
        m->st.enabled = en ? 1u : 0u;
        m->st.oper_mode = mode;
        return 0;
    };
    ops.status_get = [](void *c, opd_awdl_status *out) { *out = static_cast<MockOps *>(c)->st; };
    ops.sleep_quiesce = [](void *c) {
        auto *m = static_cast<MockOps *>(c);
        m->sleepCalls++;
        m->st.enabled = 0u;
    };
    ops.set_link = [](void *c, int up) { static_cast<MockOps *>(c)->linkUp = up; };
    const sheng_awdl_errnos errnos = { 22, 45 };

    // NAN IOCTLs must be rejected with EOPNOTSUPP (45)
    int32_t reqVal = 0;
    uint32_t outLen = 0u;
    assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 0, 270, &reqVal, &outLen, nullptr, 0u) == 45);

    // SYNC_ENABLED (117) SET=1 -> enables AWDL & link UP
    uint32_t syncBuf[3] = { 1u, 0u, 1u };
    outLen = sizeof(syncBuf);
    assert(sheng_awdl_handle_ioctl(core, &ops, &errnos, 1, SHENG_A80211_AWDL_SYNC_ENABLED,
                                   &reqVal, &outLen, reinterpret_cast<uint8_t *>(syncBuf), sizeof(syncBuf)) == 0);
    assert(mock.cfgCalls == 1 && mock.st.enabled == 1u && mock.linkUp == 1);

    // Synchronous sleep quiesce brings AWDL down immediately
    sheng_awdl_handle_sleep(core, &ops);
    assert(mock.sleepCalls == 1 && mock.st.enabled == 0u && mock.linkUp == 0);

    // EV_AWDL_AF_RX (0x48B header + body)
    opd_awdl_action_meta am{};
    const uint8_t peer[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    memcpy(am.src_mac, peer, 6u);
    memcpy(am.bssid, kAwdlBssid, 6u);
    am.rssi_dbm = -32;
    am.subtype = 0x03u;
    am.freq_mhz = 5745u;
    am.rx_ts_us = 17467593ULL;
    const uint8_t afBody[20] = { 0x7f, 0x00, 0x17, 0xf2, 0x08, 0x10, 0x03, 0x00, 1,2,3,4,5,6,7,8, 0x15, 0x01, 0x00, 0x42 };
    uint8_t evOut[128] = {};
    size_t evOutLen = 0u;
    assert(sheng_awdl_build_af_rx_event(&am, afBody, sizeof(afBody), evOut, sizeof(evOut), &evOutLen) == 1);
    assert(evOutLen == 0x48u + sizeof(afBody));

    delete core;
}

void test_sui_preservation_and_sync_phase_and_rssi_guard() {
    // 1. SUI preservation on BOTH PSF and MIF with zero duplicate TLV 0x06
    const uint8_t selfMac[6] = { 0xd6, 0xa4, 0xaf, 0xa5, 0x18, 0xf2 };
    const uint8_t svcTlvs[] = {
        // TLV 0x06 (ServiceParams): len=11, flags=0, 0, 0, SUI=47 (0x002f), map=0x08080230, 2 vals
        0x06, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x2f, 0x00, 0x30, 0x02, 0x08, 0x08, 0xaa, 0xbb,
        // TLV 0x02 (ServiceResponse): dummy 4B
        0x02, 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef
    };
    const uint8_t *spVal = nullptr;
    uint16_t spLen = 0u;
    assert(findAwdlTlv(svcTlvs, sizeof(svcTlvs), kTlvServiceParams, &spVal, &spLen));
    assert(spLen == 11u && spVal[3] == 0x2fu && spVal[4] == 0x00u);

    auto countTlv06 = [](const uint8_t *frm, uint32_t flen, uint16_t *outSui) -> uint32_t {
        uint32_t pos = kAwdl80211MgmtHdr + kAwdlAfHdrLen;
        uint32_t cnt = 0u;
        while (pos + 3u <= flen) {
            uint8_t tt = frm[pos];
            uint16_t tl = rdLe16(frm + pos + 1u);
            pos += 3u;
            if (pos + tl > flen) break;
            if (tt == kTlvServiceParams) {
                cnt++;
                if (outSui && tl >= 5u) *outSui = rdLe16(frm + pos + 3u);
            }
            pos += tl;
        }
        return cnt;
    };

    AwdlBuildActionParams p{};
    p.srcMac = selfMac;
    memcpy(p.topMaster, selfMac, 6u);
    memset(p.chanSeq, 149u, 16u);
    p.serviceParamsVal = spVal;
    p.serviceParamsLen = spLen;

    uint8_t buf[1024] = {};
    // PSF carries real SUI=47 exactly once!
    p.subtype = kAwdlSubtypePsf;
    uint32_t psfLen = buildAwdlActionFrame80211(buf, sizeof(buf), p);
    assert(psfLen > 100u);
    uint16_t sui = 0u;
    assert(countTlv06(buf, psfLen, &sui) == 1u && sui == 47u);

    // MIF with extraTlvs ALSO emits TLV 0x06 exactly once (never zeroed + duplicated!) AND keeps TLV 0x02!
    p.subtype = kAwdlSubtypeMif;
    p.extraTlvs = svcTlvs;
    p.extraTlvsLen = sizeof(svcTlvs);
    uint32_t mifLen = buildAwdlActionFrame80211(buf, sizeof(buf), p);
    assert(mifLen > psfLen);
    sui = 0u;
    assert(countTlv06(buf, mifLen, &sui) == 1u && sui == 47u);
    ParsedAwdlAction pm{};
    assert(parseAwdlActionBody(buf + kAwdl80211MgmtHdr, mifLen - kAwdl80211MgmtHdr, selfMac, kAwdlBssid, &pm));
    assert(pm.hasServiceParams && pm.hasServiceResp);

    // 2. Exact AW sequence tracking verified against real Boot #135 Host Mac MIF -> PSF pair:
    //    MIF at rxTsf=1010838237 (txDown=39, nextAwSeq=0xb8e9=47337) -> PSF at rxTsf=1012890573 (expected 0xb967=47463!)
    AwdlEngineState st{};
    st.init(selfMac, "CN", 60u);
    const uint8_t hostMac[6] = { 0xfa, 0x14, 0x48, 0x05, 0xc1, 0xbd };
    AwdlBuildActionParams hm{};
    hm.subtype = kAwdlSubtypeMif;
    hm.srcMac = hostMac;
    hm.phyTxTimeUs = 0xa2749d0au;
    hm.txDownCounter = 39u;
    hm.nextAwSeq = 47337u;
    hm.topMasterMetric = 510u;
    hm.selfMetric = 510u;
    memcpy(hm.topMaster, hostMac, 6u);
    memset(hm.chanSeq, 149u, 16u);
    uint8_t hfrm[512] = {};
    uint32_t hlen = buildAwdlActionFrame80211(hfrm, sizeof(hfrm), hm);
    assert(hlen > 100u);
    assert(st.onRxActionBody(hfrm + kAwdl80211MgmtHdr, hlen - kAwdl80211MgmtHdr,
                             hostMac, kAwdlBssid, -33, 5745u, 1010838237ULL, 1000ULL) != nullptr);
    assert(!st.isMaster && st.hasMasterSyncPhase && memcmp(st.topMaster, hostMac, 6u) == 0);

    uint16_t awSeq = 0u, txDown = 0u, remAw = 0u;
    uint32_t phyTx = 0u;
    st.computeSyncFields(1012890573ULL, &awSeq, &txDown, &remAw, &phyTx);
    assert(awSeq >= 47462u && awSeq <= 47464u); // real Host Mac PSF was 47463!
    assert(txDown >= 14u && txDown <= 22u);     // real Host Mac PSF was 16 TU!

    // 3. Distant weak neighbor (-89 dBm, metric 523) MUST NOT hijack topMaster or wipe hasMasterSyncPhase!
    const uint8_t farMac[6] = { 0x02, 0xa6, 0xe3, 0x32, 0xf6, 0x11 };
    AwdlBuildActionParams fm = hm;
    fm.srcMac = farMac;
    fm.topMasterMetric = 523u;
    fm.selfMetric = 523u;
    memcpy(fm.topMaster, farMac, 6u);
    uint32_t flen = buildAwdlActionFrame80211(hfrm, sizeof(hfrm), fm);
    assert(st.onRxActionBody(hfrm + kAwdl80211MgmtHdr, flen - kAwdl80211MgmtHdr,
                             farMac, kAwdlBssid, -89, 5745u, 1012900000ULL, 1200ULL) != nullptr);
    assert(!st.isMaster && memcmp(st.topMaster, hostMac, 6u) == 0);
    assert(st.hasMasterSyncPhase && st.masterTsfOffsetUs != 0);

    // 4. AW-slot-paced unicast TX check (verified against real Host Mac Infra Priority chanSeq):
    //    Host Mac seq = [56,0,149,0,0,0,0,0, 6,0,149,0,0,0,0,0]; at rxTsf=1010838237 nextAwSeq=47337 -> slot 10 (Ch 149!)
    AwdlPeerEntry *hp = st.findPeer(hostMac);
    assert(hp != nullptr);
    const uint8_t infraSeq[16] = { 56, 0, 149, 0, 0, 0, 0, 0, 6, 0, 149, 0, 0, 0, 0, 0 };
    memcpy(hp->chanSeq, infraSeq, 16u);
    hp->hasChanSeq = true;
    assert(st.currentChanSeqSlot(1010838237ULL, nullptr) == 10u);
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL, 149u) == true);  // slot 10 = Ch 149 -> send NOW
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL + 65536ULL, 149u) == false); // slot 11 = 0 -> DEFER!
    assert(st.isPeerOnChanNow(hostMac, 1010838237ULL + 8ULL * 65536ULL, 149u) == true); // slot 2 = Ch 149 -> send NOW!
    assert(st.isPeerOnChanNow(kAwdlBcast, 1010838237ULL + 65536ULL, 149u) == true); // multicast always immediate

    // 5. EUI-64 IPv6 -> MAC extraction for lock-step awdl0 MAC rotation (real fe80::1042:7eff:fe02:bdb0 -> 12:42:7e:02:bd:b0)
    uint8_t eth6[60] = {};
    eth6[12] = 0x86u; eth6[13] = 0xddu; eth6[14] = 0x60u;
    const uint8_t srcIp6[16] = { 0xfe,0x80, 0,0, 0,0, 0,0, 0x10,0x42,0x7e,0xff,0xfe,0x02,0xbd,0xb0 };
    memcpy(eth6 + 22u, srcIp6, 16u);
    uint8_t rotMac[6] = {};
    assert(extractEui64MacFromIpv6Eth(eth6, sizeof(eth6), rotMac));
    const uint8_t expRot[6] = { 0x12, 0x42, 0x7e, 0x02, 0xbd, 0xb0 };
    assert(memcmp(rotMac, expRot, 6u) == 0);

    // 6. QoS-padded RAW 802.11 frame (2-byte HW pad after 26B QoS header) + 2-subframe QoS A-MSDU decap
    uint8_t paddedRaw[26 + 2 + 16 + 1500] = {};
    paddedRaw[0] = 0x88u; paddedRaw[1] = 0x08u; // QoS-Data + Retry
    memcpy(paddedRaw + 4u, hostMac, 6u);
    memcpy(paddedRaw + 10u, farMac, 6u);
    memcpy(paddedRaw + 16u, kAwdlBssid, 6u);
    memcpy(paddedRaw + 28u, kAwdlLlcSnap, 8u);
    paddedRaw[36] = 0x03u; paddedRaw[37] = 0x04u;
    paddedRaw[42] = 0x86u; paddedRaw[43] = 0xddu;
    paddedRaw[44] = 0x60u; paddedRaw[44 + 1499] = 0x5au;
    uint8_t outEth[1600] = {};
    AwdlDropCounters dpad = {};
    uint32_t decLen = decapAwdlRaw80211ToEth(paddedRaw, sizeof(paddedRaw), outEth, sizeof(outEth), &dpad);
    assert(decLen == 1514u);
    assert(dpad.dataRxQosPad == 1u && dpad.dataRxBadLlc == 0u);
    assert(outEth[12] == 0x86u && outEth[13] == 0xddu && outEth[14] == 0x60u && outEth[1513] == 0x5au);

    // 2-subframe A-MSDU (QoS bit 7 = 0x80): subframe 0 (len=16+10=26 -> 40B total) + subframe 1 (len=16+6=22)
    uint8_t amsdu[26 + 40 + 36] = {};
    amsdu[0] = 0x88u; amsdu[1] = 0x00u; amsdu[24] = 0x80u;
    // Subframe 0 at offset 26
    memcpy(amsdu + 26u + 0u, hostMac, 6u);
    memcpy(amsdu + 26u + 6u, farMac, 6u);
    amsdu[26u + 12u] = 0x00u; amsdu[26u + 13u] = 26u;
    memcpy(amsdu + 26u + 14u, kAwdlLlcSnap, 8u);
    amsdu[26u + 22u] = 0x03u; amsdu[26u + 23u] = 0x04u;
    amsdu[26u + 28u] = 0x86u; amsdu[26u + 29u] = 0xddu;
    amsdu[26u + 30u] = 0xaau;
    // Subframe 1 at offset 26 + 40 = 66
    memcpy(amsdu + 66u + 0u, farMac, 6u);
    memcpy(amsdu + 66u + 6u, hostMac, 6u);
    amsdu[66u + 12u] = 0x00u; amsdu[66u + 13u] = 22u;
    memcpy(amsdu + 66u + 14u, kAwdlLlcSnap, 8u);
    amsdu[66u + 22u] = 0x03u; amsdu[66u + 23u] = 0x04u;
    amsdu[66u + 28u] = 0x08u; amsdu[66u + 29u] = 0x06u;
    amsdu[66u + 30u] = 0xbbu;
    AwdlDropCounters damsdu = {};
    uint32_t lens[2] = {};
    uint8_t  firstBytes[2] = {};
    uint32_t cnt = 0u;
    uint32_t em = decapAwdlRaw80211Multi(amsdu, sizeof(amsdu), outEth, sizeof(outEth), &damsdu,
        [&](const uint8_t *e, uint32_t l) {
            assert(cnt < 2u);
            lens[cnt] = l;
            firstBytes[cnt] = e[14];
            cnt++;
        });
    assert(em == 2u && cnt == 2u && damsdu.dataRxAmsdu == 2u && damsdu.dataRxBadLlc == 0u);
    assert(lens[0] == 24u && firstBytes[0] == 0xaau);
    assert(lens[1] == 20u && firstBytes[1] == 0xbbu);

    // 7. Real Boot #139 Apple MacBook Pro QoS-Data frames with 8B outer RFC-1042 SNAP+Length + 4B FCS:
    //    RAW BAD #1: len=1554 fc=8808 qos=0000 h24..47: 00 00 aa aa 03 00 00 00 05 ec aa aa 03 00 17 f2 08 00 03 04 04 00 00 00
    //    RAW BAD #2: len=194  fc=8808 qos=0000 h24..47: 00 00 aa aa 03 00 00 00 00 9c aa aa 03 00 17 f2 08 00 03 04 05 00 00 00
    uint8_t outer1554[1554] = {};
    outer1554[0] = 0x88u; outer1554[1] = 0x08u; // QoS-Data + Retry
    memcpy(outer1554 + 4u, hostMac, 6u);
    memcpy(outer1554 + 10u, farMac, 6u);
    memcpy(outer1554 + 16u, kAwdlBssid, 6u);
    outer1554[24] = 0x00u; outer1554[25] = 0x00u; // QoS ctrl
    const uint8_t rfc1516[8] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x05, 0xec };
    memcpy(outer1554 + 26u, rfc1516, 8u);
    memcpy(outer1554 + 34u, kAwdlLlcSnap, 8u);
    outer1554[42] = 0x03u; outer1554[43] = 0x04u; outer1554[44] = 0x04u;
    outer1554[48] = 0x86u; outer1554[49] = 0xddu;
    outer1554[50] = 0x60u; outer1554[50 + 1499] = 0x7eu;
    outer1554[1550] = 0xde; outer1554[1551] = 0xad; outer1554[1552] = 0xbe; outer1554[1553] = 0xef; // 4B FCS

    uint8_t outer194[194] = {};
    outer194[0] = 0x88u; outer194[1] = 0x08u;
    memcpy(outer194 + 4u, hostMac, 6u);
    memcpy(outer194 + 10u, farMac, 6u);
    memcpy(outer194 + 16u, kAwdlBssid, 6u);
    const uint8_t rfc156[8] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x00, 0x9c };
    memcpy(outer194 + 26u, rfc156, 8u);
    memcpy(outer194 + 34u, kAwdlLlcSnap, 8u);
    outer194[42] = 0x03u; outer194[43] = 0x04u; outer194[44] = 0x05u;
    outer194[48] = 0x86u; outer194[49] = 0xddu;
    outer194[50] = 0x60u; outer194[50 + 139] = 0x42u;

    AwdlDropCounters douter = {};
    uint32_t oLen1 = decapAwdlRaw80211ToEth(outer1554, sizeof(outer1554), outEth, sizeof(outEth), &douter);
    assert(oLen1 == 1514u && douter.dataRxOuterSnap == 1u && douter.dataRxBadLlc == 0u);
    assert(outEth[12] == 0x86u && outEth[13] == 0xddu && outEth[14] == 0x60u && outEth[1513] == 0x7eu);
    uint32_t oLen2 = decapAwdlRaw80211ToEth(outer194, sizeof(outer194), outEth, sizeof(outEth), &douter);
    assert(oLen2 == 154u && douter.dataRxOuterSnap == 2u && douter.dataRxBadLlc == 0u);
    assert(outEth[14] == 0x60u && outEth[153] == 0x42u);

    // 8. Direct RAW IPv6 frame with trailing 4-byte 802.11 FCS must trim cleanly to 1514B Ethernet
    uint8_t rawIp6Fcs[24 + 16 + 1500 + 4] = {};
    rawIp6Fcs[0] = 0x08u; rawIp6Fcs[1] = 0x00u;
    memcpy(rawIp6Fcs + 4u, hostMac, 6u);
    memcpy(rawIp6Fcs + 10u, farMac, 6u);
    memcpy(rawIp6Fcs + 16u, kAwdlBssid, 6u);
    memcpy(rawIp6Fcs + 24u, kAwdlLlcSnap, 8u);
    rawIp6Fcs[32] = 0x03u; rawIp6Fcs[33] = 0x04u;
    rawIp6Fcs[38] = 0x86u; rawIp6Fcs[39] = 0xddu;
    rawIp6Fcs[40] = 0x60u;
    rawIp6Fcs[44] = static_cast<uint8_t>((1460u >> 8) & 0xffu);
    rawIp6Fcs[45] = static_cast<uint8_t>(1460u & 0xffu);
    rawIp6Fcs[40 + 1499] = 0x99u;
    AwdlDropCounters dfcs = {};
    uint32_t fLen = decapAwdlRaw80211ToEth(rawIp6Fcs, sizeof(rawIp6Fcs), outEth, sizeof(outEth), &dfcs);
    assert(fLen == 1514u && dfcs.dataRxFcsTrim == 1u && outEth[1513] == 0x99u);
}

void test_continuity_service_allowlist_and_priority() {
    auto prio = [](const char *s) -> int {
        return sheng_awdl_svc_priority(reinterpret_cast<const uint8_t *>(s), std::strlen(s) + 1u);
    };
    auto allowed = [](const char *s) -> int {
        return sheng_awdl_svc_allowed(reinterpret_cast<const uint8_t *>(s), std::strlen(s) + 1u);
    };
    // Tier 1 core AirDrop / AirPlay / Rapport pairing services
    assert(prio("_airdrop._tcp.local") == 1 && allowed("_airdrop._tcp.local") == 1);
    assert(prio("_airplay._tcp.local") == 1 && allowed("_airplay._tcp.local") == 1);
    assert(prio("_raop._tcp.local") == 1 && allowed("_raop._tcp.local") == 1);
    assert(prio("_appsvcprepair._tcp.local") == 1);
    assert(prio("_applicationservicepairing._tcp.local") == 1);
    // Tier 2 Continuity services over AWDL
    assert(prio("_companion-link._tcp.local") == 2 && allowed("_companion-link._tcp.local") == 1);
    assert(prio("_rdlink._tcp.local") == 2 && allowed("_rdlink._tcp.local") == 1);
    assert(prio("_remotepairing._tcp.local") == 2 && allowed("_remotepairing._tcp.local") == 1);
    assert(prio("_sidecar._tcp.local") == 2 && allowed("_sidecar._tcp.local") == 1);
    assert(prio("_continuity._tcp.local") == 2 && allowed("_continuity._tcp.local") == 1);
    // Non-Continuity LAN noise stays blocked on AWDL MIF frames
    assert(prio("_http._tcp.local") == 0 && allowed("_http._tcp.local") == 0);
    assert(prio("_smb._tcp.local") == 0 && allowed("_smb._tcp.local") == 0);
    assert(prio("_printer._tcp.local") == 0 && allowed("_printer._tcp.local") == 0);

    // Verify Tier 1 (_airdrop) is emitted ahead of Tier 2 (_companion-link) even when Tier 2 is queued first
    struct sheng_awdl_ioctl_state st = {};
    auto push_raw_ptr = [&](const char *name_wire, size_t nlen, const char *val_wire, size_t vlen) {
        // Exact IOCTL 120 0x02 TLV wire format parsed by sheng_awdl_svc_parse:
        // [type=0x02][tlv_len u16le][kl=nlen+2 u16le][name[nlen]][rr=PTR][0x01][vl u16le][frag=0 u16le][val[vl]]
        uint8_t rec[160] = {};
        const size_t kl = nlen + 2u;
        const size_t body = 2u + kl + 4u + vlen;
        assert(3u + body <= sizeof(rec));
        rec[0] = 0x02u;
        rec[1] = static_cast<uint8_t>(body & 0xffu);
        rec[2] = static_cast<uint8_t>(body >> 8);
        rec[3] = static_cast<uint8_t>(kl & 0xffu);
        rec[4] = static_cast<uint8_t>(kl >> 8);
        std::memcpy(rec + 5u, name_wire, nlen);
        rec[5u + nlen] = SHENG_AWDL_RR_PTR;
        rec[6u + nlen] = 0x01u;
        rec[7u + nlen] = static_cast<uint8_t>(vlen & 0xffu);
        rec[8u + nlen] = static_cast<uint8_t>(vlen >> 8);
        rec[9u + nlen] = 0u;
        rec[10u + nlen] = 0u;
        std::memcpy(rec + 11u + nlen, val_wire, vlen);
        sheng_awdl_service_tlvs_apply(&st, rec, 3u + body, 0);
    };
    const char kCompName[] = "\x0f_companion-link\x04_tcp\x05local\x00";
    const char kCompVal[]  = "\x03opd\x0f_companion-link\x04_tcp\x05local\x00";
    const char kDropName[] = "\x08_airdrop\x04_tcp\x05local\x00";
    const char kDropVal[]  = "\x03opd\x08_airdrop\x04_tcp\x05local\x00";
    const char kHttpName[] = "\x05_http\x04_tcp\x05local\x00";
    const char kHttpVal[]  = "\x03opd\x05_http\x04_tcp\x05local\x00";
    push_raw_ptr(kCompName, sizeof(kCompName) - 1u, kCompVal, sizeof(kCompVal) - 1u);
    push_raw_ptr(kHttpName, sizeof(kHttpName) - 1u, kHttpVal, sizeof(kHttpVal) - 1u);
    push_raw_ptr(kDropName, sizeof(kDropName) - 1u, kDropVal, sizeof(kDropVal) - 1u);

    struct Capture {
        uint8_t buf[sizeof(st.service_tlvs_scratch)];
        size_t len;
    } cap = {};
    struct sheng_awdl_ops ops = {};
    ops.ctx = &cap;
    ops.set_service_tlvs = [](void *c, const uint8_t *d, size_t n) -> int {
        auto *out = static_cast<Capture *>(c);
        if (d && n <= sizeof(out->buf)) {
            std::memcpy(out->buf, d, n);
            out->len = n;
        }
        return 0;
    };
    sheng_awdl_push_service_tlvs(&st, &ops);
    assert(cap.len > 0u);
    auto find_bytes = [&](const uint8_t *needle, size_t nlen) -> size_t {
        for (size_t i = 0u; i + nlen <= cap.len; ++i) {
            if (std::memcmp(cap.buf + i, needle, nlen) == 0) return i;
        }
        return static_cast<size_t>(-1);
    };
    // _airdrop._tcp.local compresses via kShengAwdlAirLabels to 0xc0 0x07
    const uint8_t kAirdropCompressed[2] = { 0xc0u, 0x07u };
    const size_t pos_drop = find_bytes(kAirdropCompressed, 2u);
    const size_t pos_comp = find_bytes(reinterpret_cast<const uint8_t *>("companion-link"), 14u);
    const size_t pos_http = find_bytes(reinterpret_cast<const uint8_t *>("_http"), 5u);
    assert(pos_drop != static_cast<size_t>(-1));
    assert(pos_comp != static_cast<size_t>(-1));
    assert(pos_http == static_cast<size_t>(-1));
    assert(pos_drop < pos_comp); // Tier 1 AirDrop strictly precedes Tier 2 companion-link
}

} // namespace

int main() {
    test_vdev_guard_and_mac_country();
    test_action_frame_roundtrip_and_apple_sample();
    test_raw80211_ethernet_roundtrip();
    test_tsf_clock_and_wrap();
    test_election_and_lru_peer_table();
    test_iouc_ring_and_core_ioctls();
    test_sui_preservation_and_sync_phase_and_rssi_guard();
    test_continuity_service_allowlist_and_priority();
    std::printf("PASS: awdl_host_test (AP/RAW guard + PSF/MIF + SUI + 16TU Sync + RSSI guard + RAW802.11<->Eth + TSF + LRU + IOUC ring + Core IOCTL + Continuity priority ASan+UBSan) 100%% OK!\n");
    return 0;
}
