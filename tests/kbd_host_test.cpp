// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host ASan+UBSan unit test for OPD2515 Virtual Keyboard 6KRO
// injection protocol, 4-way rotation 2D sensor rect inverse mapping, and
// 3000 ms stuck-key watchdog state machine -> Gate C.

#include "Opd2515KbdProto.h"
#include "Opd2515TouchGesture.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

using namespace opd2515_kbd;

static void testDescriptorLayout() {
    const uint8_t desc[] = { OPD2515_VENDOR_CTRL_WITH_KBD_DESC };
    bool foundVendorPage = false;
    bool foundRep6 = false;
    bool foundRep7 = false;
    bool foundCount11 = false;

    for (size_t i = 0; i + 2 < sizeof(desc); ++i) {
        if (desc[i] == 0x06 && desc[i + 1] == 0x00 && desc[i + 2] == 0xff) {
            foundVendorPage = true;
        }
    }
    for (size_t i = 0; i + 1 < sizeof(desc); ++i) {
        if (desc[i] == 0x85 && desc[i + 1] == 0x06) foundRep6 = true;
        if (desc[i] == 0x85 && desc[i + 1] == kKbdInjectReportId) foundRep7 = true;
        if (desc[i] == 0x95 && desc[i + 1] == 0x0b) foundCount11 = true;
    }
    assert(foundVendorPage && foundRep6 && foundRep7 && foundCount11);
    assert(desc[sizeof(desc) - 1] == 0xc0);
}

static void testEncodeDecodeRoundTripAndChecksumRejection() {
    // 1. SetKeyState 6KRO round-trip
    uint8_t pkt[kKbdInjectReportLen] = {};
    const uint8_t keys6[6] = { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09 }; // a b c d e f
    encodeKbdSetKeyState(kModLShift | kModLCmd, keys6, 6, pkt);
    assert(pkt[0] == kKbdInjectReportId);
    assert(pkt[1] == ((kKbdInjectVersion << 4) | kKbdOpSetKeyState));

    KbdInjectDecoded dec = {};
    assert(decodeKbdInjectReport(pkt, dec));
    assert(dec.version == kKbdInjectVersion);
    assert(dec.op == kKbdOpSetKeyState);
    assert(dec.mods == (kModLShift | kModLCmd));
    for (uint32_t i = 0; i < 6; ++i) assert(dec.keys[i] == keys6[i]);

    // Corrupted checksum MUST be rejected
    pkt[11] ^= 0x01u;
    assert(!decodeKbdInjectReport(pkt, dec));
    pkt[11] ^= 0x01u;

    // Corrupted payload byte MUST be rejected
    pkt[4] ^= 0x04u;
    assert(!decodeKbdInjectReport(pkt, dec));
    pkt[4] ^= 0x04u;

    // Wrong report ID MUST be rejected
    pkt[0] = 0x06u;
    pkt[11] = computeKbdChecksum(pkt);
    assert(!decodeKbdInjectReport(pkt, dec));

    // Wrong version MUST be rejected
    pkt[0] = kKbdInjectReportId;
    pkt[1] = static_cast<uint8_t>((2u << 4) | kKbdOpSetKeyState);
    pkt[11] = computeKbdChecksum(pkt);
    assert(!decodeKbdInjectReport(pkt, dec));

    // Unknown op MUST be rejected
    pkt[1] = static_cast<uint8_t>((kKbdInjectVersion << 4) | 9u);
    pkt[11] = computeKbdChecksum(pkt);
    assert(!decodeKbdInjectReport(pkt, dec));

    // 2. ConsumerTap round-trip + range check
    encodeKbdConsumerTap(0x029Du, pkt); // AC Next Keyboard Layout / Globe
    assert(decodeKbdInjectReport(pkt, dec));
    assert(dec.op == kKbdOpConsumerTap);
    assert(dec.consumerUsage == 0x029Du);

    encodeKbdConsumerTap(0x0000u, pkt); // zero usage rejected
    assert(!decodeKbdInjectReport(pkt, dec));
    encodeKbdConsumerTap(0x0400u, pkt); // > 0x03FF rejected
    assert(!decodeKbdInjectReport(pkt, dec));

    // 3. ClearAll round-trip
    encodeKbdClearAll(pkt);
    assert(decodeKbdInjectReport(pkt, dec));
    assert(dec.op == kKbdOpClearAll);

    // 4. SetDirectRect round-trip + disabled + out-of-bounds rejection
    KbdDirectRect r = { 0u, 1638u, 1679u, 2519u };
    encodeKbdSetDirectRect(r, 0x02u, pkt);
    assert(decodeKbdInjectReport(pkt, dec));
    assert(dec.op == kKbdOpSetDirectRect);
    assert(dec.rect.x0 == 0u && dec.rect.y0 == 1638u && dec.rect.x1 == 1679u && dec.rect.y1 == 2519u);
    assert(dec.rectFlags == 0x02u);
    assert(isDirectRectEnabled(dec.rect));
    assert(directRectContains(dec.rect, 840, 2000));
    assert(!directRectContains(dec.rect, 840, 1637));

    // Disabled rect (x0==x1 && y0==y1) canonicalizes to {0,0,0,0}
    encodeKbdSetDirectRect({ 50u, 50u, 50u, 50u }, 0u, pkt);
    assert(decodeKbdInjectReport(pkt, dec));
    assert(!isDirectRectEnabled(dec.rect));
    assert(dec.rect.x0 == 0 && dec.rect.y0 == 0 && dec.rect.x1 == 0 && dec.rect.y1 == 0);
    assert(!directRectContains(dec.rect, 50, 50));

    // Out-of-bounds x1 >= 1680 or y1 >= 2520 MUST be rejected
    encodeKbdSetDirectRect({ 0u, 1000u, 1680u, 2519u }, 0u, pkt);
    assert(!decodeKbdInjectReport(pkt, dec));
    encodeKbdSetDirectRect({ 0u, 1000u, 1679u, 2520u }, 0u, pkt);
    assert(!decodeKbdInjectReport(pkt, dec));
    // Inverted rect MUST be rejected
    encodeKbdSetDirectRect({ 900u, 1000u, 800u, 2000u }, 0u, pkt);
    assert(!decodeKbdInjectReport(pkt, dec));
}

static void test6KroNormalizationAndIllegalUsageFiltering() {
    // Dedup + filter 0x00, 0x01 (RollOver), 0x02 (POSTFail), 0x03 (ErrorUndefined), 0xE0 (LCtrl), 0xFF
    const uint8_t dirty[10] = { 0x00, 0x01, 0x04, 0x02, 0x04, 0xE0, 0x05, 0x03, 0xFF, 0x4C };
    uint8_t norm[6] = {};
    uint32_t n = normalizeKeyArray(dirty, 10, norm);
    assert(n == 3u);
    assert(norm[0] == 0x04u && norm[1] == 0x05u && norm[2] == 0x4Cu);
    assert(norm[3] == 0u && norm[4] == 0u && norm[5] == 0u);

    // 7 distinct valid keys clamp cleanly to 6KRO
    const uint8_t seven[7] = { 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A };
    n = normalizeKeyArray(seven, 7, norm);
    assert(n == 6u);
    assert(norm[5] == 0x09u);

    // Raw packet containing illegal usage 0x01 (ErrorRollOver) or 0xE0 MUST be rejected by decoder
    uint8_t pkt[kKbdInjectReportLen] = {};
    encodeKbdSetKeyState(0, norm, 6, pkt);
    pkt[3] = 0x01u;
    pkt[11] = computeKbdChecksum(pkt);
    KbdInjectDecoded dec = {};
    assert(!decodeKbdInjectReport(pkt, dec));

    pkt[3] = 0xE1u; // Shift usage should be in mods, not keys[]
    pkt[11] = computeKbdChecksum(pkt);
    assert(!decodeKbdInjectReport(pkt, dec));

    // Pack / unpack 6 keys & direct rect round-trip
    uint64_t pk = packKeys6(norm);
    uint8_t unp[6] = {};
    unpackKeys6(pk, unp);
    for (uint32_t i = 0; i < 6; ++i) assert(unp[i] == norm[i]);

    KbdDirectRect r0 = { 123u, 456u, 1500u, 2400u };
    KbdDirectRect r1 = unpackDirectRect(packDirectRect(r0));
    assert(r1.x0 == r0.x0 && r1.y0 == r0.y0 && r1.x1 == r0.x1 && r1.y1 == r0.y1);
}

static void assertNear(uint16_t got, uint16_t expect, uint16_t tol) {
    int diff = static_cast<int>(got) - static_cast<int>(expect);
    if (diff < 0) diff = -diff;
    assert(diff <= static_cast<int>(tol));
}

static void testFourWayRotationDockedAndFloatingRects() {
    // Bottom docked keyboard occupying bottom 35% of logical screen: u=[0..1], v=[0.65..1.0]
    const NormRect docked = { 0.0, 0.65, 1.0, 1.0 };

    // 0 deg (Portrait upright): physical bottom strip x=[0..1679], y=[~1637..2519]
    KbdDirectRect r0 = logicalRectToSensorRect(docked, 0);
    assert(isDirectRectEnabled(r0));
    assert(r0.x0 == 0u && r0.x1 == 1679u);
    assertNear(r0.y0, 1637u, 2u);
    assert(r0.y1 == 2519u);
    assert(directRectContains(r0, 840, 2100));
    assert(!directRectContains(r0, 840, 800));

    // 90 deg (macOS CGDisplayRotation=90, R0 Boot #126 verified: menu bar on px=0, Dock on px=1679):
    // logical bottom v=[0.65..1.0] -> physical RIGHT strip su=[0.65..1.0] x=[~1091..1679], y=[0..2519]
    KbdDirectRect r90 = logicalRectToSensorRect(docked, 90);
    assert(isDirectRectEnabled(r90));
    assertNear(r90.x0, 1091u, 2u);
    assert(r90.x1 == 1679u);
    assert(r90.y0 == 0u && r90.y1 == 2519u);
    assert(directRectContains(r90, 1400, 1260));
    assert(!directRectContains(r90, 200, 1260));

    // 180 deg (Portrait inverted): logical bottom -> physical TOP strip x=[0..1679], y=[0..~882]
    KbdDirectRect r180 = logicalRectToSensorRect(docked, 180);
    assert(isDirectRectEnabled(r180));
    assert(r180.x0 == 0u && r180.x1 == 1679u);
    assert(r180.y0 == 0u);
    assertNear(r180.y1, 882u, 2u);
    assert(directRectContains(r180, 840, 400));
    assert(!directRectContains(r180, 840, 2000));

    // 270 deg (macOS CGDisplayRotation=270, R0 Boot #126 verified: menu bar on px=1679, Dock on px=0):
    // logical bottom v=[0.65..1.0] -> physical LEFT strip su=[0..0.35] x=[0..~588], y=[0..2519]
    KbdDirectRect r270 = logicalRectToSensorRect(docked, 270);
    assert(isDirectRectEnabled(r270));
    assert(r270.x0 == 0u);
    assertNear(r270.x1, 588u, 2u);
    assert(r270.y0 == 0u && r270.y1 == 2519u);
    assert(directRectContains(r270, 200, 1260));
    assert(!directRectContains(r270, 1400, 1260));

    // Floating mini keyboard placed in logical bottom-right quadrant: u=[0.60..0.95], v=[0.60..0.90]
    const NormRect floating = { 0.60, 0.60, 0.95, 0.90 };
    KbdDirectRect f0 = logicalRectToSensorRect(floating, 0);
    assertNear(f0.x0, 1007u, 2u); assertNear(f0.x1, 1595u, 2u);
    assertNear(f0.y0, 1511u, 2u); assertNear(f0.y1, 2267u, 2u);

    // Under 90 deg (su = v, sv = 1 - u): su=[0.60..0.90], sv=[0.05..0.40]
    KbdDirectRect f90 = logicalRectToSensorRect(floating, 90);
    assertNear(f90.x0, 1007u, 2u); assertNear(f90.x1, 1511u, 2u);
    assertNear(f90.y0, 126u, 2u);  assertNear(f90.y1, 1008u, 2u);

    // Under 180 deg: su=[0.05..0.40], sv=[0.10..0.40]
    KbdDirectRect f180 = logicalRectToSensorRect(floating, 180);
    assertNear(f180.x0, 84u, 2u);  assertNear(f180.x1, 672u, 2u);
    assertNear(f180.y0, 252u, 2u); assertNear(f180.y1, 1008u, 2u);

    // Under 270 deg (also test negative -90 deg normalization; su = 1 - v, sv = u): su=[0.10..0.40], sv=[0.60..0.95]
    KbdDirectRect f270 = logicalRectToSensorRect(floating, -90);
    assertNear(f270.x0, 168u, 2u);  assertNear(f270.x1, 672u, 2u);
    assertNear(f270.y0, 1511u, 2u); assertNear(f270.y1, 2393u, 2u);

    // Out-of-bounds clamping (floating dragged slightly past screen edge)
    const NormRect overshoot = { -0.2, 0.8, 0.4, 1.3 };
    KbdDirectRect fc = logicalRectToSensorRect(overshoot, 0);
    assert(fc.x0 == 0u && fc.y1 == 2519u);
    assert(isDirectRectEnabled(fc));

    // Degenerate / empty rect returns disabled {0,0,0,0}
    KbdDirectRect empty = logicalRectToSensorRect({ 0.5, 0.5, 0.5, 0.8 }, 0);
    assert(!isDirectRectEnabled(empty));
}

static void testStuckKeyWatchdogStateMachine() {
    KbdWatchdogState wd;
    initKbdWatchdog(wd);

    // Set active direct rect, no keys held -> watchdog MUST NOT trigger
    KbdDirectRect kbRect = { 0u, 1638u, 1679u, 2519u };
    kbdWatchdogOnSetRect(wd, kbRect);
    assert(isDirectRectEnabled(wd.directRect));
    assert(!kbdWatchdogCheckTimeout(wd, 10000));
    assert(isDirectRectEnabled(wd.directRect));
    assert(wd.watchdogReleases == 0u);

    // Press Shift + 'a' at t=1000 ms
    const uint8_t kA[6] = { 0x04u, 0, 0, 0, 0, 0 };
    kbdWatchdogOnKeyState(wd, kModLShift, kA, 1000);
    assert(wd.hasActiveInput);
    assert(wd.activeMods == kModLShift && wd.activeKeys[0] == 0x04u);

    // At t=3999 ms (2999 ms elapsed) -> still held, no timeout
    assert(!kbdWatchdogCheckTimeout(wd, 3999));
    assert(wd.hasActiveInput);

    // Heartbeat renewal at t=3999 ms extends window another 3000 ms
    kbdWatchdogOnKeyState(wd, kModLShift, kA, 3999);
    assert(!kbdWatchdogCheckTimeout(wd, 6998));

    // App crashes -> no heartbeat -> at t=6999 ms (3000 ms since renewal) watchdog fires!
    assert(kbdWatchdogCheckTimeout(wd, 6999));
    assert(!wd.hasActiveInput);
    assert(wd.activeMods == 0u && wd.activeKeys[0] == 0u);
    assert(!isDirectRectEnabled(wd.directRect));
    assert(wd.watchdogReleases == 1u);

    // Subsequent checks do not double-fire
    assert(!kbdWatchdogCheckTimeout(wd, 20000));
    assert(wd.watchdogReleases == 1u);

    // Normal press + explicit ClearAll -> does NOT wipe directRect or increment watchdogReleases
    kbdWatchdogOnSetRect(wd, kbRect);
    const uint8_t zero[6] = {};
    kbdWatchdogOnKeyState(wd, kModLCmd, zero, 25000); // modifier-only hold ALSO guarded!
    assert(wd.hasActiveInput);
    kbdWatchdogOnClear(wd);
    assert(!wd.hasActiveInput);
    assert(isDirectRectEnabled(wd.directRect));
    assert(!kbdWatchdogCheckTimeout(wd, 35000));
    assert(wd.watchdogReleases == 1u);

    // Modifier-only stuck key (e.g. stuck Cmd) MUST also be released by watchdog!
    kbdWatchdogOnKeyState(wd, kModLCmd, zero, 40000);
    assert(kbdWatchdogCheckTimeout(wd, 43000));
    assert(wd.activeMods == 0u && !isDirectRectEnabled(wd.directRect));
    assert(wd.watchdogReleases == 2u);
}

static void testTrackpad2DRectSplitRoutingAndCrossBoundary() {
    KbdTouchSplitState sp;
    initKbdTouchSplitState(sp);

    // 1. Portrait docked keyboard: y=[1638..2519], x=[0..1679]
    KbdDirectRect rect0 = logicalRectToSensorRect({ 0.0, 0.65, 1.0, 1.0 }, 0);
    assert(isDirectRectEnabled(rect0));

    // Finger 0 lands INSIDE keyboard rect (840, 2000) -> routed to DirectTouch, NOT trackpad!
    int32_t x1[1] = { 840 }, y1[1] = { 2000 }, id1[1] = { 0 }, w1[1] = { 220 };
    KbdTouchSplitResult r = splitTrackpadTouchesForDirectRect(sp, rect0, 1, x1, y1, id1, w1);
    assert(r.emitDirectTouch && r.directCount == 1u && r.directXs[0] == 840 && r.directYs[0] == 2000);
    assert(!r.emitTrackpadFrame && r.tpCount == 0u);
    assert(sp.directRoutedContacts == 1u);

    // Finger 0 crosses UPWARD outside rect (840, 1500) while still down -> MUST KEEP DirectTouch owner!
    y1[0] = 1500;
    r = splitTrackpadTouchesForDirectRect(sp, rect0, 1, x1, y1, id1, w1);
    assert(r.emitDirectTouch && r.directCount == 1u && r.directYs[0] == 1500);
    assert(r.tpCount == 0u);

    // Simultaneous 2nd finger (id=1) lands OUTSIDE rect (500, 700) -> DirectTouch + Trackpad coexist!
    int32_t x2[2] = { 840, 500 }, y2[2] = { 1500, 700 }, id2[2] = { 0, 1 }, w2[2] = { 220, 210 };
    r = splitTrackpadTouchesForDirectRect(sp, rect0, 2, x2, y2, id2, w2);
    assert(r.emitDirectTouch && r.directCount == 1u && r.directIds[0] == 0);
    assert(r.emitTrackpadFrame && r.tpCount == 1u && r.tpIds[0] == 1 && r.tpYs[0] == 700);

    // Finger 1 (trackpad owner) drifts DOWNWARD into keyboard rect (500, 1900) -> MUST KEEP Trackpad owner!
    y2[1] = 1900;
    r = splitTrackpadTouchesForDirectRect(sp, rect0, 2, x2, y2, id2, w2);
    assert(r.directCount == 1u && r.directIds[0] == 0);
    assert(r.tpCount == 1u && r.tpIds[0] == 1 && r.tpYs[0] == 1900);

    // Both lift -> clean lift-up frame emitted to BOTH direct touch and trackpad!
    r = splitTrackpadTouchesForDirectRect(sp, rect0, 0, nullptr, nullptr, nullptr, nullptr);
    assert(r.emitDirectTouch && r.directCount == 0u);
    assert(r.emitTrackpadFrame && r.tpCount == 0u);

    // Subsequent idle frame does NOT spam direct touch
    r = splitTrackpadTouchesForDirectRect(sp, rect0, 0, nullptr, nullptr, nullptr, nullptr);
    assert(!r.emitDirectTouch && r.emitTrackpadFrame);

    // 2. Verify 90 deg landscape (R0 Boot #126 verified: logical bottom -> physical RIGHT strip x=[~1091..1679])
    KbdDirectRect rect90 = logicalRectToSensorRect({ 0.0, 0.65, 1.0, 1.0 }, 90);
    int32_t lx[1] = { 1400 }, ly[1] = { 1260 }, lid[1] = { 2 };
    r = splitTrackpadTouchesForDirectRect(sp, rect90, 1, lx, ly, lid, nullptr);
    assert(r.emitDirectTouch && r.directCount == 1u && r.tpCount == 0u);
    r = splitTrackpadTouchesForDirectRect(sp, rect90, 0, nullptr, nullptr, nullptr, nullptr);
    assert(r.emitDirectTouch && r.directCount == 0u);

    // Touch outside right strip (x=250) -> 100% trackpad!
    lx[0] = 250;
    r = splitTrackpadTouchesForDirectRect(sp, rect90, 1, lx, ly, lid, nullptr);
    assert(!r.emitDirectTouch && r.emitTrackpadFrame && r.tpCount == 1u);
    splitTrackpadTouchesForDirectRect(sp, rect90, 0, nullptr, nullptr, nullptr, nullptr);

    // 3. Keyboard hides (rect={0,0,0,0}) -> 100% full-screen trackpad restored!
    KbdDirectRect empty = { 0u, 0u, 0u, 0u };
    int32_t bx[1] = { 840 }, by[1] = { 2100 }, bid[1] = { 0 };
    r = splitTrackpadTouchesForDirectRect(sp, empty, 1, bx, by, bid, nullptr);
    assert(!r.emitDirectTouch && r.emitTrackpadFrame && r.tpCount == 1u);
}

static void testFiveFingerKeyboardToggleNoConflictWithFourFinger() {
    opd2515_touch::TouchGestureEngine g;
    opd2515_touch::initGestureEngine(g);

    // 5-finger brief tap -> kGestKeyToggleKeyboard (does NOT trigger 4-finger mode toggle!)
    int32_t xs5[5] = { 300, 500, 700, 900, 1100 };
    int32_t ys5[5] = { 1200, 1200, 1200, 1200, 1200 };
    int32_t id5[5] = { 0, 1, 2, 3, 4 };
    auto o1 = opd2515_touch::processGestureFrame(g, opd2515_touch::kModeTouch, 5, xs5, ys5, id5, 1000);
    assert(o1.suppressDirectTouch);
    auto o2 = opd2515_touch::processGestureFrame(g, opd2515_touch::kModeTouch, 0, nullptr, nullptr, nullptr, 1120);
    assert(o2.keyAction == opd2515_touch::kGestKeyToggleKeyboard);
    assert(g.stats.modeToggles == 0u);
}

static void testSplitKeyboardDualDirectRects() {
    KbdTouchSplitState sp;
    initKbdTouchSplitState(sp);
    // Split keyboard left half [0..560, 1700..2519], right half [1120..1679, 1700..2519]; center gap [561..1119] stays trackpad!
    KbdDirectRect leftR  = { 0u, 1700u, 560u, 2519u };
    KbdDirectRect rightR = { 1120u, 1700u, 1679u, 2519u };

    // Left thumb + right thumb simultaneously -> both direct-touch!
    int32_t xs[2] = { 250, 1400 }, ys[2] = { 2100, 2100 }, ids[2] = { 0, 1 };
    auto r = splitTrackpadTouchesForDirectRects(sp, leftR, rightR, 2, xs, ys, ids, nullptr);
    assert(r.emitDirectTouch && r.directCount == 2u && r.tpCount == 0u);
    splitTrackpadTouchesForDirectRects(sp, leftR, rightR, 0, nullptr, nullptr, nullptr, nullptr);

    // Center gap touch (x=840, y=2100) -> trackpad!
    int32_t cx[1] = { 840 }, cy[1] = { 2100 }, cid[1] = { 2 };
    r = splitTrackpadTouchesForDirectRects(sp, leftR, rightR, 1, cx, cy, cid, nullptr);
    assert(!r.emitDirectTouch && r.emitTrackpadFrame && r.tpCount == 1u);
    splitTrackpadTouchesForDirectRects(sp, leftR, rightR, 0, nullptr, nullptr, nullptr, nullptr);
}

int main() {
    testDescriptorLayout();
    testEncodeDecodeRoundTripAndChecksumRejection();
    test6KroNormalizationAndIllegalUsageFiltering();
    testFourWayRotationDockedAndFloatingRects();
    testStuckKeyWatchdogStateMachine();
    testTrackpad2DRectSplitRoutingAndCrossBoundary();
    testFiveFingerKeyboardToggleNoConflictWithFourFinger();
    testSplitKeyboardDualDirectRects();
    printf("PASS: kbd_host_test (8/8 suites: ReportID7 desc, codec+csum, 6KRO norm/filter, 4-way 2D rect, 3000ms watchdog, K3 2D+Split router, 5f toggle)\n");
    return 0;
}
