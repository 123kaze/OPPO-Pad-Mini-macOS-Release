// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Gate C host unit test for Opd2515UsbProto.h (A1.1–A1.3 USB-C / UCSI 2.1 /
// AltMode / SMMU CB2 / HostGate / Own-Bus / Repeater contract).
// Compiled on macOS with: -std=c++17 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined
#include "Opd2515UsbProto.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace opd2515_usb;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static void testRepeaterTables() {
    static_assert(sizeof(kRptrDeviceTune) / sizeof(RegPair8) == kRptrTuneCount, "dev count");
    static_assert(sizeof(kRptrHostTune) / sizeof(RegPair8) == kRptrTuneCount, "host count");
    // Verify <reg, val> conversion from live.dts `<val reg>` (confirmed by dmesg `write 0x0f to 0x51`).
    CHECK(kRptrDeviceTune[0].reg == 0x51u && kRptrDeviceTune[0].val == 0x0fu);
    CHECK(kRptrDeviceTune[5].reg == 0x57u && kRptrDeviceTune[5].val == 0x06u);
    CHECK(kRptrHostTune[0].reg == 0x51u && kRptrHostTune[0].val == 0x05u);
    CHECK(kRptrHostTune[1].reg == 0x52u && kRptrHostTune[1].val == 0x01u);
    CHECK(kRptrHostTune[5].reg == 0x57u && kRptrHostTune[5].val == 0x02u);
}

static void testUcsiWireAndStockVectors() {
    uint8_t buf[kPmicGlinkMaxMsg];
    CHECK(kUcsiV2MsgBytes <= kPmicGlinkMaxMsg);

    // 1. Read request: exact 12 B header.
    const uint32_t rlen = buildUcsiReadReq(buf);
    CHECK(rlen == 12u);
    CHECK(getLe32(buf + 0) == 0x800bu);
    CHECK(getLe32(buf + 4) == 1u);
    CHECK(getLe32(buf + 8) == 0x11u);

    // 2. Write request: v1 = 64 B, v2 = 544 B, CONTROL at wire +0x14.
    const uint32_t w1 = buildUcsiWriteReq(buf, kUcsiV1BufBytes, kUcsiCmdGetConnStat);
    CHECK(w1 == 64u);
    CHECK(getLe32(buf + 0) == 0x800bu && getLe32(buf + 4) == 1u && getLe32(buf + 8) == 0x12u);
    CHECK(getLe32(buf + 0x14) == 0x00010012u && getLe32(buf + 0x18) == 0u);

    const uint32_t w2 = buildUcsiWriteReq(buf, kUcsiV2BufBytes, kUcsiCmdNotifAll);
    CHECK(w2 == 544u);
    CHECK(getLe32(buf + 0x14) == 0xdbe70005u);
    CHECK(buf[543] == 0u);

    // 3. Stock IPC:ucsi GET_CAPABILITY reply (capture/groundtruth/ipc/ipc_logs_all.txt).
    std::memset(buf, 0, sizeof(buf));
    putLe32(buf + 0, kOwnerUcsi);
    putLe32(buf + 4, kPmicGlinkTypeReq);
    putLe32(buf + 8, kUcsiOpRead);
    buf[12 + 0] = 0x10u; buf[12 + 1] = 0x02u; // UCSI 2.1.0
    putLe32(buf + 12 + kUcsiOffCci, kCciCmdComp | (16u << 8));
    const uint8_t capMsg[16] = {
        0x46, 0x40, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x02, 0x00, 0x20, 0x01, 0x00, 0x03, 0x30, 0x01,
    };
    std::memcpy(buf + 12 + kUcsiOffMsgIn, capMsg, sizeof(capMsg));
    putLe32(buf + kUcsiWireRetCodeV2, 0u);

    UcsiReadReply rep = {};
    CHECK(parseUcsiReadReply(buf, kUcsiV2MsgBytes, &rep));
    CHECK(rep.valid && rep.version == 0x0210u && rep.bufBytes == 528u);
    CHECK(cciDataLength(rep.cci) == 16u);
    CHECK((rep.msgIn[1] & 0x7fu) == 1u);
    CHECK((rep.msgIn[3] & 0xffffu) == 0x0300u);        // bcdUSBPD 3.0
    CHECK(((rep.msgIn[3] >> 16) & 0xffffu) == 0x0130u); // bcdTypeC 1.3

    // Non-zero ret_code at +0x21c marks reply invalid.
    putLe32(buf + kUcsiWireRetCodeV2, 5u);
    CHECK(parseUcsiReadReply(buf, kUcsiV2MsgBytes, &rep));
    CHECK(!rep.valid && rep.retCode == 5u);

    // 4. Stock IPC:ucsi GET_CONNECTOR_STATUS (settled USB Device/Sink 1.5A: `00 00 2c 20`).
    const uint8_t stBytes[8] = { 0x00, 0x00, 0x2c, 0x20, 0x00, 0x00, 0x00, 0x00 };
    const UcsiConnectorStatus cs = decodeConnectorStatus(getLe32(stBytes), getLe32(stBytes + 4));
    CHECK(cs.connected);
    CHECK(!cs.powerSource);
    CHECK(cs.opMode == kOpModeTypeC15A);
    CHECK(cs.partnerUsb);
    CHECK(!cs.partnerAltMode);
    CHECK(cs.partnerType == kPartnerDfp);
    CHECK(!cs.connectChange);
}

static uint32_t makeReadResp(uint8_t out[kPmicGlinkMaxMsg], uint32_t cci,
                             uint32_t w0 = 0u, uint32_t w1 = 0u, uint32_t w3 = 0u) {
    std::memset(out, 0, kUcsiV2MsgBytes);
    putLe32(out + 0, kOwnerUcsi);
    putLe32(out + 4, kPmicGlinkTypeReq);
    putLe32(out + 8, kUcsiOpRead);
    out[12 + 0] = 0x10u; out[12 + 1] = 0x02u;
    putLe32(out + 12 + kUcsiOffCci, cci);
    putLe32(out + 12 + kUcsiOffMsgIn + 0, w0);
    putLe32(out + 12 + kUcsiOffMsgIn + 4, w1);
    putLe32(out + 12 + kUcsiOffMsgIn + 12, w3);
    return kUcsiV2MsgBytes;
}

static void testUcsiStateMachine() {
    UcsiSm sm = {};
    uint8_t rx[kPmicGlinkMaxMsg];
    uint8_t tx[kPmicGlinkMaxMsg];

    CHECK(ucsiStart(&sm, tx) == 12u);
    CHECK(sm.state == kUcsiFirstRead);

    // First read: latched RESET_COMPLETE -> must send CLEAR_RESET first, upgraded to 544 B.
    makeReadResp(rx, kCciResetComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u);
    CHECK(sm.state == kUcsiClearing && sm.version == 0x0210u && sm.bufBytes == 528u);
    CHECK(getLe32(tx + 0x14) == static_cast<uint32_t>(kUcsiCmdNotifClear));

    // Write ACK (16 B, rc=0) -> triggers READ_REQ.
    uint8_t wack[16] = {};
    putLe32(wack + 0, kOwnerUcsi); putLe32(wack + 4, 1u); putLe32(wack + 8, kUcsiOpWrite);
    CHECK(ucsiReceive(&sm, wack, 16u, tx) == 12u);

    // Clear done -> PPM_RESET.
    makeReadResp(rx, kCciCmdComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u);
    CHECK(sm.state == kUcsiResetting && getLe32(tx + 0x14) == static_cast<uint32_t>(kUcsiCmdPpmReset));

    // Reset done -> SET_NOTIFICATION_ENABLE (all).
    makeReadResp(rx, kCciResetComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u);
    CHECK(sm.state == kUcsiEnabling);

    // Enable done -> ACK_COMMAND -> GET_CAP -> ACK_COMMAND -> GET_STATUS -> ACK_COMMAND -> READY.
    makeReadResp(rx, kCciCmdComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckEnable);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAskCap);
    makeReadResp(rx, kCciCmdComp, 0x4046u, 1u, 0x01300300u);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckCap);
    CHECK(sm.capNumConnectors == 1u && sm.bcdUsbPd == 0x0300u && sm.bcdTypeC == 0x0130u);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAskStatus);

    // Report UFP + connected + PD sink (PD passthrough dock!).
    const uint32_t dockStatus = (static_cast<uint32_t>(kPartnerUfp) << 29) | (1u << 21) | (1u << 19) |
                                (static_cast<uint32_t>(kOpModePd) << 16);
    makeReadResp(rx, kCciCmdComp, dockStatus, 0x1304b12cu);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckStatus);
    CHECK(sm.statusValid && sm.conn.connected && sm.conn.partnerType == kPartnerUfp && !sm.conn.powerSource);
    CHECK(sm.conn.opMode == kOpModePd && sm.generation == 1u);

    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 0u && sm.state == kUcsiReady);

    // Async NOTIFY (24 B) triggers READ_REQ, connector change 1 re-reads status and ACKs change.
    uint8_t notif[24] = {};
    putLe32(notif + 0, kOwnerUcsi); putLe32(notif + 4, 2u); putLe32(notif + 8, kUcsiOpNotify);
    putLe32(notif + 12, (1u << 1));
    CHECK(ucsiReceive(&sm, notif, 24u, tx) == 12u);
    makeReadResp(rx, (1u << 1));
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAskStatus);
    makeReadResp(rx, kCciCmdComp, 0u, 0u); // unplugged
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckStatus);
    CHECK(!sm.conn.connected && sm.generation == 2u);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 544u && sm.state == kUcsiAckChange);
    makeReadResp(rx, kCciAckComp);
    CHECK(ucsiReceive(&sm, rx, kUcsiV2MsgBytes, tx) == 0u && sm.state == kUcsiReady && sm.changes == 1u);

    // Timeout guard.
    CHECK(ucsiStart(&sm, tx) == 12u);
    sm.polling = true;
    for (uint32_t i = 0; i < kUcsiMaxPolls; ++i) {
        CHECK(ucsiTick(&sm, tx) == 12u);
        sm.polling = true;
    }
    CHECK(ucsiTick(&sm, tx) == 0u && sm.state == kUcsiFailed);
}

static void testAltmode() {
    uint8_t tx[kAltmodeTxBytes];
    CHECK(buildAltmodePanEn(tx) == 24u);
    CHECK(getLe32(tx + 0) == 0x800cu && getLe32(tx + 4) == 1u && getLe32(tx + 8) == 0x15u);
    CHECK(getLe32(tx + 12) == 0x10u);

    CHECK(buildAltmodePanAck(tx, 0u) == 24u);
    CHECK(getLe32(tx + 12) == 0x11u && tx[16] == 0u);

    // Stock IPC:altmode packet (SVID 0xff00, port 0, payload `00 00 01 00 00 00 00 ff ...`).
    uint8_t rx[32] = {};
    putLe32(rx + 0, kOwnerAltmode);
    putLe32(rx + 4, kPmicGlinkTypeNotif);
    putLe32(rx + 8, 0xff000016u);
    rx[12 + 0] = 0x00u; rx[12 + 1] = 0x00u; rx[12 + 2] = 0x01u; rx[12 + 7] = 0xffu;
    AltmodeEvent ev = {};
    CHECK(parseAltmodeNotify(rx, 32u, &ev));
    CHECK(ev.svid == 0xff00u && ev.portIndex == 0u && ev.orientation == kOrientNormal);
    CHECK(ev.pin == 0u && ev.mode == kModeUsbOnly && !ev.hpdHigh);

    // DP AltMode: reversed plug, pin D (4) + HPD high -> 2-lane USB+DP.
    putLe32(rx + 8, 0xff010016u);
    rx[12 + 1] = 1u;              // REVERSE
    rx[12 + 8] = 0x40u | 4u;      // HPD high + pin D
    CHECK(parseAltmodeNotify(rx, 32u, &ev));
    CHECK(ev.svid == kSvidDisplayPort && ev.orientation == kOrientReverse);
    CHECK(ev.pin == 4u && ev.mode == kModeUsbDp && ev.hpdHigh && !ev.hpdIrq);
    CHECK(qmpTypecCtrlForOrient(ev.orientation) == kQmpTypecReverse);

    // Pin C (3) and E (5) -> 4-lane DP-only.
    rx[12 + 8] = 3u;
    CHECK(parseAltmodeNotify(rx, 32u, &ev) && ev.mode == kModeDpOnly);
    rx[12 + 8] = 5u;
    CHECK(parseAltmodeNotify(rx, 32u, &ev) && ev.mode == kModeDpOnly);

    // Invalid length or port rejected.
    CHECK(!parseAltmodeNotify(rx, 28u, &ev));
    rx[12 + 0] = 4u;
    CHECK(!parseAltmodeNotify(rx, 32u, &ev));
}

static void testHostGateAndInterlocks() {
    // DFP (PC) never opens host gate.
    CHECK(!hostGateOpen(true, true, kPartnerDfp, false, true));
    // UFP + PD sink (dock): blocked unless allowSinkHost=true.
    CHECK(!hostGateOpen(true, true, kPartnerUfp, false, false));
    CHECK(hostGateOpen(true, true, kPartnerUfp, false, true));
    // UFP + source (OTG): opens immediately.
    CHECK(hostGateOpen(true, true, kPartnerCableUfp, true, false));

    // Passive self-powered PD-IN / DP UFP dock auto-host (when manual 5V-boost OTG is OFF):
    // Mac DFP cable & wall chargers must NEVER open host.
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerDfp, false, true, false));
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerDfp, false, false, true));
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerNone, false, false, false));
    // Unpowered OTG (powerSource=true) without DP stays off until user enables OTG 5V boost.
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerUfp, true, false, false));
    // Self-powered PD-IN UFP dock (powerSource=false) opens automatically!
    CHECK(autoPoweredDockHostOpen(true, true, true, kPartnerUfp, false, false, false));
    CHECK(autoPoweredDockHostOpen(true, true, true, kPartnerCableUfp, false, false, true));
    // Blocked when live Mac cable, disconnected, or disabled.
    CHECK(!autoPoweredDockHostOpen(true, true, true, kPartnerUfp, false, true, true));
    CHECK(!autoPoweredDockHostOpen(true, true, false, kPartnerUfp, false, false, true));
    CHECK(!autoPoweredDockHostOpen(false, true, true, kPartnerUfp, false, false, true));

    HostGate g = {};
    CHECK(hostGateStep(&g, true, true, 1u, false, 1000u, 1000u) == 0);
    CHECK(hostGateStep(&g, true, true, 1u, false, 1999u, 1000u) == 0);
    CHECK(hostGateStep(&g, true, true, 1u, false, 2000u, 1000u) == 1);

    // Failure latches for this generation until disconnect/new generation.
    hostGateMarkFailed(&g, 1u);
    CHECK(hostGateStep(&g, true, true, 1u, false, 5000u, 1000u) == 0);
    CHECK(hostGateStep(&g, false, false, 2u, false, 5100u, 1000u) == 0);
    CHECK(g.failedGenPlus1 == 0u);

    // Own-bus & FastChg interlock.
    CHECK(isOwnBus(true, true, true));
    CHECK(!isOwnBus(true, true, false));
    CHECK(fastChgBlockedByUsb(true, false));
    CHECK(fastChgBlockedByUsb(false, true));
    CHECK(!fastChgBlockedByUsb(false, false));
}

static void testSmmuPlanAndTable() {
    uint32_t smrs[8] = {};
    uint32_t s2crs[8] = {};
    // Exact UEFI handoff from out/boot60-adsp.log: SMR[2]=0x80000040 -> S2CR[2]=2 (CB2), SCTLR=0, CBAR=0x1f000.
    smrs[0] = 0x80000060u; s2crs[0] = 0u; // UFS CB0
    smrs[1] = 0x80000140u; s2crs[1] = 1u; // UEFI CB1
    smrs[2] = 0x80000040u; s2crs[2] = 2u; // USB CB2
    smrs[3] = 0x80020800u; s2crs[3] = 3u; // DPU CB3
    smrs[4] = 0x800000c0u; s2crs[4] = 4u; // UEFI CB4

    SmmuUsbPlan p = planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u);
    CHECK(p.err == 0 && p.smrIdx == 2u && p.bank == 2u && p.how == 1u);

    // Duplicate SMR -> refused (-3).
    smrs[5] = 0x80000040u; s2crs[5] = 10u;
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u).err == -3);
    smrs[5] = 0u;

    // Reserved bank (CB0/CB3/CB78) -> refused (-5).
    s2crs[2] = 3u;
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u).err == -5);
    s2crs[2] = 2u;

    // Already translating (SCTLR.M=1) -> refused (-6).
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 1u, 0x1f000u).err == -6);

    // Shared bank -> refused (-8).
    smrs[6] = 0x80000099u; s2crs[6] = 2u;
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u).err == -8);

    // Bypass S2CR -> refused (-4).
    smrs[6] = 0u;
    s2crs[2] = (1u << 16);
    CHECK(planUsbSmmuFromSnapshot(smrs, s2crs, 8u, 0u, 0x1f000u).err == -4);

    // Identity L1 table covers 2..63 GiB (including OPD2515 high RAM 38..44 GiB).
    uint64_t l1[512];
    buildSmmuIdentityL1(l1);
    CHECK(l1[0] == 0u && l1[1] == 0u && l1[64] == 0u && l1[511] == 0u);
    CHECK((l1[2] >> 30) == 2ULL && (l1[2] & 0x7c3ULL) == 0x741ULL);
    CHECK((l1[40] >> 30) == 40ULL); // 0xA_0000_0000
}

static void testOtgVbusPolicyAndPackets() {
    uint8_t pkt[kBattmgrSoccpPktBytes];
    CHECK(buildBattmgrSoccpGet(pkt, kSoccpPropCidStatus) == 24u);
    CHECK(getLe32(pkt + 0) == 0x800au && getLe32(pkt + 4) == 1u && getLe32(pkt + 8) == 0x301u);
    CHECK(getLe32(pkt + 12) == 0u && getLe32(pkt + 16) == 16u && getLe32(pkt + 20) == 0u);

    CHECK(buildBattmgrSoccpSet(pkt, kSoccpPropOtgVbusEnable, 1) == 24u);
    CHECK(getLe32(pkt + 8) == 0x300u && getLe32(pkt + 16) == 19u && getLe32(pkt + 20) == 1u);

    CHECK(clampOtgBoostMa(10u, 25) == 100u);
    CHECK(clampOtgBoostMa(500u, 25) == 500u);
    CHECK(clampOtgBoostMa(3000u, 25) == 1500u);
    CHECK(clampOtgBoostMa(1000u, 5) == 500u); // silicon-anode cold clamp (< 10 C)
    CHECK(clampOtgLimitSec(0u) == 0u);        // 0 = unlimited active usage (stock behavior)
    CHECK(clampOtgLimitSec(1u) == 15u);
    CHECK(clampOtgLimitSec(99999u) == 3600u);
    CHECK(clampOtgIdleTimeoutSec(0u) == 0u);
    CHECK(clampOtgIdleTimeoutSec(5u) == 30u);
    CHECK(clampOtgIdleTimeoutSec(600u) == 600u);
    CHECK(clampOtgIdleTimeoutSec(9999u) == 3600u);

    OtgVbusInput ok = {};
    ok.enabled = true; ok.glinkUp = true; ok.haveTel = true; ok.haveTemp = true;
    ok.haveCid = true; ok.cidPresent = true; ok.usbOnline = false; ok.sourcing = true;
    ok.partnerDfp = false; ok.usbconConfigured = false; ok.refused = false;
    ok.overCurrentTripped = false;
    ok.vbatMv = 4200; ok.socPct = 80; ok.degC = 30; ok.batDischgMa = 450;
    ok.onSec = 7200; ok.limitSec = 0; // stock: active peripheral stays powered indefinitely
    CHECK(evaluateOtgVbus(ok) == kDenyNone);

    // Every single safety gate must fail closed.
    OtgVbusInput bad;
    bad = ok; bad.enabled = false;          CHECK((evaluateOtgVbus(bad) & kDenyDisabled) != 0u);
    bad = ok; bad.glinkUp = false;          CHECK((evaluateOtgVbus(bad) & kDenyNoGlink) != 0u);
    bad = ok; bad.haveCid = false;          CHECK((evaluateOtgVbus(bad) & kDenyNoCid) != 0u);
    bad = ok; bad.cidPresent = false;       CHECK((evaluateOtgVbus(bad) & kDenyNoCid) != 0u);
    bad = ok; bad.usbOnline = true;         CHECK((evaluateOtgVbus(bad) & kDenyUsbOnline) != 0u);
    bad = ok; bad.sourcing = false;         CHECK((evaluateOtgVbus(bad) & kDenyNotSourcing) != 0u);
    bad = ok; bad.partnerDfp = true;        CHECK((evaluateOtgVbus(bad) & kDenyPartnerDfp) != 0u);
    bad = ok; bad.usbconConfigured = true;  CHECK((evaluateOtgVbus(bad) & kDenyUsbconActive) != 0u);
    bad = ok; bad.refused = true;           CHECK((evaluateOtgVbus(bad) & kDenyRefused) != 0u);
    bad = ok; bad.vbatMv = 3599;            CHECK((evaluateOtgVbus(bad) & kDenyLowVbat) != 0u);
    bad = ok; bad.socPct = 14;              CHECK((evaluateOtgVbus(bad) & kDenyLowSoc) != 0u);
    bad = ok; bad.haveTemp = false;         CHECK((evaluateOtgVbus(bad) & kDenyTempOutOfRange) != 0u);
    bad = ok; bad.degC = -1;                CHECK((evaluateOtgVbus(bad) & kDenyTempOutOfRange) != 0u);
    bad = ok; bad.degC = 46;                CHECK((evaluateOtgVbus(bad) & kDenyTempOutOfRange) != 0u);
    bad = ok; bad.limitSec = 1200; bad.onSec = 1200; CHECK((evaluateOtgVbus(bad) & kDenyTimeLimit) != 0u);
    bad = ok; bad.overCurrentTripped = true; CHECK((evaluateOtgVbus(bad) & kDenyOverCurrent) != 0u);

    // Over-current protection: normal 15W macOS CPU burst (3.8 A) must NOT trip while USB draw is healthy.
    CHECK(!isOtgOutputOrBatteryUnsafe(194, 500u, 3789, 32, 71));
    CHECK(!isOtgOutputOrBatteryUnsafe(366, 500u, 5500, 32, 71));
    CHECK(isOtgOutputOrBatteryUnsafe(900, 500u, 1000, 30, 80));  // USB draw > effMa + 350 mA
    CHECK(isOtgOutputOrBatteryUnsafe(1800, 1500u, 2000, 30, 80)); // >= 1.8 A absolute USB cap
    CHECK(isOtgOutputOrBatteryUnsafe(200, 500u, 6000, 30, 80));  // >= 6.0 A sustained battery cap
    CHECK(!isOtgOutputOrBatteryUnsafe(200, 500u, 3999, 5, 80));  // cold < 10 C derated cap
    CHECK(isOtgOutputOrBatteryUnsafe(200, 500u, 4000, 5, 80));
    CHECK(isOtgOutputOrBatteryUnsafe(200, 500u, 4000, 30, 14));  // low SOC derated cap
    uint8_t ocCnt = 0u;
    bool ocTripped = false;
    CHECK(!updateOtgOverCurrentLatch(&ocCnt, &ocTripped, true) && ocCnt == 1u);
    CHECK(!updateOtgOverCurrentLatch(&ocCnt, &ocTripped, false) && ocCnt == 0u);
    CHECK(!updateOtgOverCurrentLatch(&ocCnt, &ocTripped, true) && ocCnt == 1u);
    CHECK(!updateOtgOverCurrentLatch(&ocCnt, &ocTripped, true) && ocCnt == 2u);
    CHECK(updateOtgOverCurrentLatch(&ocCnt, &ocTripped, true) && ocTripped);
    CHECK(updateOtgOverCurrentLatch(&ocCnt, &ocTripped, false) && ocTripped); // stays latched until unplug

    // Stock ColorOS idle auto-off: active peripheral never times out; idle trips at timeoutSec.
    uint32_t rem = 0u;
    CHECK(!shouldOtgIdleAutoOff(true, true, 1000ULL, 9999999ULL, 600u, &rem) && rem == 600u);
    CHECK(!shouldOtgIdleAutoOff(true, false, 1000ULL, 301000ULL, 600u, &rem) && rem == 300u);
    CHECK(shouldOtgIdleAutoOff(true, false, 1000ULL, 601000ULL, 600u, &rem) && rem == 0u);
    CHECK(!shouldOtgIdleAutoOff(true, false, 1000ULL, 9999999ULL, 0u, &rem) && rem == 0u); // 0 = disabled
    CHECK(!shouldOtgIdleAutoOff(false, false, 1000ULL, 9999999ULL, 600u, &rem) && rem == 0u);

    CHECK(isOwnBusOrVbus(false, false, false, true));
    CHECK(!isOwnBusOrVbus(true, true, false, false));
}

static void testPoweredPdDockCableLiveAndInterlock() {
    // Regression for Phase 1 live finding: stale sm8845_usbcon S_CONFIGURED=1 + powered PD-IN dock VBUS
    // must NOT falsely report cableLive when UCSI confirms a connected UFP peripheral/dock!
    CHECK(!isUsbconCableLiveDecided(true, true, true, false, 4791, true, true, kPartnerUfp));
    CHECK(!isUsbconCableLiveDecided(true, true, true, false, 9000, true, true, kPartnerCableUfp));
    // When connected to Mac (DFP) or UCSI not yet valid, cableLive MUST stay true (fail closed)
    CHECK(isUsbconCableLiveDecided(true, true, true, false, 5044, true, true, kPartnerDfp));
    CHECK(isUsbconCableLiveDecided(true, true, true, false, 5044, false, false, kPartnerNone));
    CHECK(!isUsbconCableLiveDecided(false, true, true, false, 5044, true, true, kPartnerDfp));

    // FastChg 3-arg interlock blocks during UFP dock or DP Alt-Mode even before hostActive flips
    CHECK(fastChgBlockedByUsb(false, false, true));
    CHECK(!fastChgBlockedByUsb(false, false, false));

    // Verify AltModeEvent.mux decoded from real captured Android PD+DP Pin D notification
    uint8_t msg[kAltmodeNotifyBytes] = {};
    putLe32(msg + 0, kOwnerAltmode);
    putLe32(msg + 4, kPmicGlinkTypeNotif);
    putLe32(msg + 8, (static_cast<uint32_t>(kSvidDisplayPort) << 16) | kAltmodeOpNotify);
    msg[12 + 0] = 0u;    // port 0
    msg[12 + 1] = 1u;    // REVERSE
    msg[12 + 2] = 3u;    // mux=3 (USB+DP 2L)
    msg[12 + 8] = 0xc4u; // pin=4 (Pin D) | HPD=1 | IRQ=1
    AltmodeEvent ev = {};
    CHECK(parseAltmodeNotify(msg, sizeof(msg), &ev));
    CHECK(ev.svid == kSvidDisplayPort && ev.orientation == kOrientReverse);
    CHECK(ev.mux == 3u && ev.pin == 4u && ev.mode == kModeUsbDp && ev.hpdHigh && ev.hpdIrq);
}

int main() {
    testRepeaterTables();
    testUcsiWireAndStockVectors();
    testUcsiStateMachine();
    testAltmode();
    testHostGateAndInterlocks();
    testSmmuPlanAndTable();
    testOtgVbusPolicyAndPackets();
    testPoweredPdDockCableLiveAndInterlock();
    std::printf("usb_host_test: ALL PASS (8/8 suites)\n");
    return 0;
}
