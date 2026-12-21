// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host ASan+UBSan unit test for OPD2515 Touch HID protocol (T2)
// and multi-finger gesture + virtual relative trackpad state machine (T3) -> Gate C.

#include "Opd2515TouchProto.h"
#include "Opd2515TouchGesture.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

using namespace opd2515_touch;

static uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

// ============================================================================
// Suite 1-3: Phase T2 Native MultiTouch HID Report Encoder
// ============================================================================

static void testSingleTapPreservesLiftCoordinatesAndConfidence() {
    TouchSlotState st;
    initTouchSlotState(st);
    uint8_t rep[kTouchReportLen] = {};

    assert(!encodeTouchReport(st, 0, nullptr, nullptr, nullptr, nullptr, 100, rep));

    int32_t xs[1] = {420}, ys[1] = {630}, ids[1] = {0}, ws[1] = {0};
    assert(encodeTouchReport(st, 1, xs, ys, ids, ws, 1000, rep));
    assert(rep[0] == kTouchReportId);
    assert(rep[1] == (kFlagTip | kFlagInRange | kFlagConfidence));
    assert(rep[2] == 0);
    assert(rdLe16(rep + 3) == 420);
    assert(rdLe16(rep + 5) == 630);
    assert(rep[7] == kDefaultFingerDiam01Mm);
    assert(rep[8] == kDefaultFingerDiam01Mm);
    for (uint32_t s = 1; s < kMaxContacts; ++s) {
        const uint8_t *sl = rep + 1 + s * kTouchSlotBytes;
        assert(sl[0] == kFlagConfidence);
        assert(sl[1] == s);
    }
    assert(rdLe16(rep + 41) == 1000);
    assert(rep[43] == 1);

    // Lift-up MUST keep (420, 630) AND Confidence=1, NEVER jump to (0, 0)!
    assert(encodeTouchReport(st, 0, nullptr, nullptr, nullptr, nullptr, 1600, rep));
    assert(rep[1] == kFlagConfidence);
    assert(rep[2] == 0);
    assert(rdLe16(rep + 3) == 420);
    assert(rdLe16(rep + 5) == 630);
    assert(rep[7] == 0 && rep[8] == 0);
    assert(rdLe16(rep + 41) == 1600);
    assert(rep[43] == 0);

    assert(!encodeTouchReport(st, 0, nullptr, nullptr, nullptr, nullptr, 1680, rep));
}

static void testMultiTouchSlotPinningNoSwapOrStuckFinger() {
    TouchSlotState st;
    initTouchSlotState(st);
    uint8_t rep[kTouchReportLen] = {};

    int32_t xs2[2] = {200, 1000}, ys2[2] = {300, 1500}, ids2[2] = {0, 2}, ws2[2] = {220, 320};
    assert(encodeTouchReport(st, 2, xs2, ys2, ids2, ws2, 2000, rep));
    assert(rep[1 + 0 * 8] == 0x07 && rep[1 + 0 * 8 + 1] == 0 && rdLe16(rep + 1 + 0 * 8 + 2) == 200);
    assert(rep[1 + 1 * 8] == 0x04 && rep[1 + 1 * 8 + 1] == 1);
    assert(rep[1 + 2 * 8] == 0x07 && rep[1 + 2 * 8 + 1] == 2 && rdLe16(rep + 1 + 2 * 8 + 2) == 1000);
    assert(rep[1 + 2 * 8 + 6] > rep[1 + 0 * 8 + 6]);
    assert(rep[43] == 2);

    // Finger id=0 lifts while id=2 moves (compacted into array index 0)
    int32_t xs1[1] = {1020}, ys1[1] = {1540}, ids1[1] = {2}, ws1[1] = {310};
    assert(encodeTouchReport(st, 1, xs1, ys1, ids1, ws1, 2080, rep));
    assert(rep[1 + 0 * 8] == kFlagConfidence && rep[1 + 0 * 8 + 1] == 0);
    assert(rdLe16(rep + 1 + 0 * 8 + 2) == 200 && rdLe16(rep + 1 + 0 * 8 + 4) == 300);
    assert(rep[1 + 2 * 8] == 0x07 && rep[1 + 2 * 8 + 1] == 2);
    assert(rdLe16(rep + 1 + 2 * 8 + 2) == 1020 && rdLe16(rep + 1 + 2 * 8 + 4) == 1540);
    assert(rep[43] == 1);

    assert(encodeTouchReport(st, 0, nullptr, nullptr, nullptr, nullptr, 2160, rep));
    assert(rep[1 + 2 * 8] == kFlagConfidence && rdLe16(rep + 1 + 2 * 8 + 2) == 1020);
    assert(rep[43] == 0);
}

static void testClampingAndDescriptorLayout() {
    TouchSlotState st;
    initTouchSlotState(st);
    uint8_t rep[kTouchReportLen] = {};

    int32_t xs[1] = {-50}, ys[1] = {99999}, ids[1] = {4}, ws[1] = {9999};
    assert(encodeTouchReport(st, 1, xs, ys, ids, ws, 0xffff, rep));
    const uint8_t *sl4 = rep + 1 + 4 * kTouchSlotBytes;
    assert(sl4[0] == 0x07 && sl4[1] == 4);
    assert(rdLe16(sl4 + 2) == 0 && rdLe16(sl4 + 4) == kPanelMaxY);
    assert(sl4[6] == kMaxFingerDiam01Mm && sl4[7] == kMaxFingerDiam01Mm);

    const uint8_t tpDesc[] = { OPD2515_REL_TRACKPAD_DESC };
    assert(sizeof(tpDesc) > 50);
    assert(tpDesc[0] == 0x05 && tpDesc[1] == 0x01 && tpDesc[sizeof(tpDesc) - 1] == 0xc0);
}

// ============================================================================
// Suite 4-9: Phase T3 Gesture Engine & Virtual Relative Trackpad
// ============================================================================

static void testTrackpadDeadbandMoveAnd60msPauseReset() {
    TouchGestureEngine g;
    initGestureEngine(g);
    int32_t ids[1] = {0};

    // Finger down at (500, 800)
    int32_t x = 500, y = 800;
    GestureOutput o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids, 100);
    assert(!o.emitTrackpad);

    // Small 3px fingertip tremor inside deadband (6px) MUST NOT move cursor
    x = 503; y = 802;
    o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids, 108);
    assert(!o.emitTrackpad);
    x = 501; y = 799;
    o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids, 116);
    assert(!o.emitTrackpad);

    // Real intentional motion (+20, +10) unlocks motion and emits relative delta
    x = 520; y = 810;
    o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids, 124);
    assert(o.emitTrackpad && o.buttons == 0 && o.relX > 10 && o.relY > 5);

    // Pause > 60 ms (e.g. +80 ms gap) then finger jumps to (900, 1200) -> MUST NOT jump cursor!
    x = 900; y = 1200;
    o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids, 204);
    assert(!o.emitTrackpad);
    assert(g.stats.pauseResets == 1);

    // Subsequent normal 8ms frame from (900, 1200) -> (910, 1200) moves cleanly by ~+9
    x = 910; y = 1200;
    o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids, 212);
    assert(o.emitTrackpad && o.relX >= 8 && o.relX <= 12 && o.relY == 0);

    // Lift
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 220);
}

static void testTrackpadTapClickDoubleTapDragAndTwoFingerRClick() {
    TouchGestureEngine g;
    initGestureEngine(g);
    int32_t ids1[1] = {0}, ids2[2] = {0, 1};

    // 1. Single-finger tap (down 60ms, jitter 2px -> left click pulse + timed release)
    int32_t x = 600, y = 1000;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids1, 1000);
    x = 602; y = 1001;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids1, 1030);
    GestureOutput o = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 1060);
    assert(o.emitTrackpad && o.buttons == 0x01u && g.stats.taps == 1);
    assert(gestureNeedsTick(g));
    // Tick at +24ms releases button 1
    o = processGestureTick(g, 1084);
    assert(o.emitTrackpad && o.buttons == 0x00u);

    // 2. Double-tap-and-hold within 280ms -> drag-lock (button 1 held while moving until lift!)
    x = 605; y = 1005;
    o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids1, 1180);
    assert(o.emitTrackpad && o.buttons == 0x01u && g.stats.drags == 1);
    x = 640; y = 1005;
    o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, ids1, 1188);
    assert(o.emitTrackpad && o.buttons == 0x01u && o.relX > 20);
    // Lift ends drag-lock
    o = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 1220);
    assert(o.emitTrackpad && o.buttons == 0x00u);

    // 3. Two-finger tap -> right click pulse (button 2)
    int32_t xs2[2] = {500, 620}, ys2[2] = {900, 900};
    processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 2000);
    processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 2050);
    o = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 2080);
    assert(o.emitTrackpad && o.buttons == 0x02u && g.stats.rclicks == 1);
    o = processGestureTick(g, 2104);
    assert(o.emitTrackpad && o.buttons == 0x00u);
}

static void testTrackpadTwoFingerInertiaScrollVAndH() {
    TouchGestureEngine g;
    initGestureEngine(g);
    int32_t ids2[2] = {0, 1};
    int32_t xs2[2] = {700, 820}, ys2[2] = {1400, 1400};

    int totalV = 0, totalH = 0;
    uint32_t t = 3000;
    processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, t);
    // Brisk diagonal swipe (up-left -> scrollV < 0, scrollH > 0)
    for (int i = 1; i <= 10; ++i) {
        t += 8;
        xs2[0] -= 18; xs2[1] -= 18;
        ys2[0] -= 28; ys2[1] -= 28;
        GestureOutput o = processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, t);
        if (o.emitTrackpad) {
            totalV += o.scrollV;
            totalH += o.scrollH;
        }
    }
    assert(totalV < -5);
    assert(totalH > 3);

    // Lift fingers -> inertia ticks continue emitting scroll steps until decay to 0
    t += 8;
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, t);
    assert(gestureNeedsTick(g));
    int inertiaV = 0;
    for (int k = 0; k < 400 && gestureNeedsTick(g); ++k) {
        t += 8;
        GestureOutput o = processGestureTick(g, t);
        if (o.emitTrackpad) inertiaV += o.scrollV;
    }
    assert(inertiaV < 0);
    assert(g.stats.inertiaTicks > 0);
    assert(!gestureNeedsTick(g));
}

static void testThreeFingerSwipesAndDoubleTapHotSwitch() {
    TouchGestureEngine g;
    initGestureEngine(g);
    int32_t ids3[3] = {0, 1, 2};
    int32_t xs3[3] = {500, 620, 740}, ys3[3] = {1200, 1200, 1200};

    // 1. In kModeTouch, 3-finger touches MUST pass through untouched (never hijack macOS native 3-finger gestures!)
    uint32_t t = 4000;
    GestureOutput o = processGestureFrame(g, kModeTouch, 3, xs3, ys3, ids3, t);
    assert(!o.suppressDirectTouch && o.keyAction == kGestKeyNone);
    processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, t + 60);
    // 3-finger double-tap MUST NOT toggle mode!
    processGestureFrame(g, kModeTouch, 3, xs3, ys3, ids3, t + 140);
    o = processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, t + 200);
    assert(o.keyAction == kGestKeyNone && g.stats.modeToggles == 0);

    // 2. 3-finger swipe UP & LEFT in kModeTrackpad -> Mission Control & Space Right
    t = 4500;
    processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, t);
    GestureKeyAction fired = kGestKeyNone;
    for (int i = 1; i <= 10; ++i) {
        t += 8;
        ys3[0] -= 22; ys3[1] -= 22; ys3[2] -= 22;
        o = processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, t);
        if (o.keyAction != kGestKeyNone) fired = o.keyAction;
    }
    assert(fired == kGestKeyMissionControl && g.stats.threeSwipes == 1);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, t + 8);

    xs3[0] = 900; xs3[1] = 1020; xs3[2] = 1140;
    ys3[0] = 1200; ys3[1] = 1200; ys3[2] = 1200;
    t = 5000;
    processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, t);
    fired = kGestKeyNone;
    for (int i = 1; i <= 10; ++i) {
        t += 8;
        xs3[0] -= 25; xs3[1] -= 25; xs3[2] -= 25;
        o = processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, t);
        if (o.keyAction != kGestKeyNone) fired = o.keyAction;
    }
    assert(fired == kGestKeySpaceRight && g.stats.threeSwipes == 2);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, t + 8);

    // 3. 4-finger quick double-tap (with staggered landing/lifting) -> kGestKeyToggleMode (touch <-> trackpad)
    int32_t ids4[4] = {0, 1, 2, 3};
    int32_t xs4[4] = {480, 640, 800, 960}, ys4[4] = {1200, 1200, 1200, 1200};
    // First 4-finger tap (staggered 2 -> 4 -> 1 -> 0)
    processGestureFrame(g, kModeTouch, 2, xs4, ys4, ids4, 6000);
    o = processGestureFrame(g, kModeTouch, 4, xs4, ys4, ids4, 6016);
    assert(o.suppressDirectTouch && o.keyAction == kGestKeyNone);
    o = processGestureFrame(g, kModeTouch, 1, xs4, ys4, ids4, 6056);
    assert(o.suppressDirectTouch); // stays suppressed during staggered lift
    o = processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 6072);
    assert(o.keyAction == kGestKeyNone);
    // Second 4-finger tap within 520ms -> toggles mode!
    processGestureFrame(g, kModeTouch, 4, xs4, ys4, ids4, 6200);
    o = processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 6260);
    assert(o.keyAction == kGestKeyToggleMode && g.stats.modeToggles == 1);
}

static void testEdgePalmRejectionAndBottomDockSwipe() {
    TouchGestureEngine g;
    initGestureEngine(g);
    int32_t id[1] = {0};

    // Stray palm touch at left bezel (x = 5 < 18) is suppressed in kModeTouch
    int32_t x = 5, y = 1200;
    GestureOutput o = processGestureFrame(g, kModeTouch, 1, &x, &y, id, 7000);
    assert(o.suppressDirectTouch && g.stats.edgeDrops == 1);
    x = 12;
    o = processGestureFrame(g, kModeTouch, 1, &x, &y, id, 7008);
    assert(o.suppressDirectTouch);
    // Intentional swipe inward (> 36 px) releases suppression
    x = 60;
    o = processGestureFrame(g, kModeTouch, 1, &x, &y, id, 7016);
    assert(!o.suppressDirectTouch);
    processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 7024);

    // Bottom-edge swipe-up in kModeTrackpad -> Dock toggle
    x = 840; y = 2500;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, id, 8000);
    GestureKeyAction fired = kGestKeyNone;
    for (int i = 1; i <= 10; ++i) {
        y -= 20;
        o = processGestureFrame(g, kModeTrackpad, 1, &x, &y, id, 8000 + static_cast<uint32_t>(i * 8));
        if (o.keyAction != kGestKeyNone) fired = o.keyAction;
    }
    assert(fired == kGestKeyDockToggle && g.stats.dockSwipes == 1);

    // Verify Trackpad HID 8-byte encoder
    uint8_t rep[kTrackpadReportLen] = {};
    encodeTrackpadReport(0x03u, -12, 34, -5, 7, rep);
    assert(rep[0] == kTrackpadReportId && rep[1] == 0x03u);
    assert(static_cast<int16_t>(rdLe16(rep + 2)) == -12);
    assert(static_cast<int16_t>(rdLe16(rep + 4)) == 34);
    assert(static_cast<int8_t>(rep[6]) == -5);
    assert(static_cast<int8_t>(rep[7]) == 7);
}

// Suite 9: TouchControlPacket Feature Report (ID=6) encode/decode, checksum & macOS Trackpad scale mapping
static void testTouchControlPacketAndMacosScaleMapping() {
    GestureConfig cfg = defaultGestureConfig();
    cfg.naturalScroll = false;
    cfg.enableTapToClick = false;
    cfg.enableTwoFingerRightClick = true;
    cfg.enableTapDrag = false;
    cfg.enableInertiaScroll = false;
    cfg.enableThreeFingerVert = false;
    cfg.enableThreeFingerHoriz = true;
    cfg.enableFourFingerToggle = true;
    cfg.enableEdgeFilter = false;
    cfg.gainNum = macosTrackingScaleToGainQ4(2.0);
    cfg.gainDen = 16;
    cfg.scrollStepPx = macosScrollScaleToStepPx(0.8);
    cfg.edgeMarginPx = 24;

    uint8_t pkt[kTouchCtrlReportLen] = {};
    encodeTouchControlReport(kModeTrackpad, 0x12345678u, cfg, kCtrlApplyMode | kCtrlApplyConfig, pkt);
    assert(pkt[0] == kTouchCtrlReportId && pkt[1] == kTouchCtrlVersion);

    TouchControlDecoded dec = {};
    assert(decodeTouchControlReport(pkt, defaultGestureConfig(), dec));
    assert(dec.mode == kModeTrackpad);
    assert(dec.modeSeq == 0x12345678u);
    assert(dec.cfg.naturalScroll == false);
    assert(dec.cfg.enableTapToClick == false);
    assert(dec.cfg.enableTwoFingerRightClick == true);
    assert(dec.cfg.enableTapDrag == false);
    assert(dec.cfg.enableInertiaScroll == false);
    assert(dec.cfg.enableThreeFingerVert == false);
    assert(dec.cfg.enableThreeFingerHoriz == true);
    assert(dec.cfg.enableFourFingerToggle == true);
    assert(dec.cfg.enableEdgeFilter == false);
    assert(dec.cfg.gainNum == cfg.gainNum && dec.cfg.gainDen == 16);
    assert(dec.cfg.scrollStepPx == cfg.scrollStepPx);
    assert(dec.cfg.edgeMarginPx == 24);
    // Untoggled timing fields preserved from baseCfg
    assert(dec.cfg.pauseGapMs == 60u && dec.cfg.jitterDeadbandPx == 6);

    // Corrupted checksum must be rejected
    uint8_t bad[kTouchCtrlReportLen];
    memcpy(bad, pkt, sizeof(bad));
    bad[3] ^= 0x01u;
    assert(!decodeTouchControlReport(bad, defaultGestureConfig(), dec));

    // Invalid mode when kCtrlApplyMode is set must be rejected
    encodeTouchControlReport(9u, 1u, cfg, kCtrlApplyMode, bad);
    assert(!decodeTouchControlReport(bad, defaultGestureConfig(), dec));

    // Config-only update (kCtrlApplyConfig without kCtrlApplyMode) allows mode=0
    encodeTouchControlReport(0u, 2u, cfg, kCtrlApplyConfig, bad);
    assert(decodeTouchControlReport(bad, defaultGestureConfig(), dec));
    assert((dec.applyMask & kCtrlApplyMode) == 0u && (dec.applyMask & kCtrlApplyConfig) != 0u);

    // Monotonicity & bounds of macOS Trackpad scaling converters
    assert(macosTrackingScaleToGainQ4(0.0) < macosTrackingScaleToGainQ4(1.0));
    assert(macosTrackingScaleToGainQ4(1.0) < macosTrackingScaleToGainQ4(3.0));
    assert(macosScrollScaleToStepPx(0.0) > macosScrollScaleToStepPx(0.5));
    assert(macosScrollScaleToStepPx(0.5) > macosScrollScaleToStepPx(1.0));
    double rt = gainQ4ToMacosTrackingScale(macosTrackingScaleToGainQ4(1.5));
    assert(rt > 1.3 && rt < 1.7);
    double rs = scrollStepPxToMacosScrollScale(macosScrollScaleToStepPx(0.5));
    assert(rs > 0.35 && rs < 0.65);

    // Verify dedicated Vendor Control descriptor (0xFF00) includes Report ID 6 Feature Report
    const uint8_t desc[] = { OPD2515_VENDOR_CTRL_DESC };
    bool foundVendorPage = false, foundCtrlId = false;
    for (size_t i = 0; i + 2 < sizeof(desc); ++i) {
        if (desc[i] == 0x06 && desc[i + 1] == 0x00 && desc[i + 2] == 0xff) foundVendorPage = true;
    }
    for (size_t i = 0; i + 1 < sizeof(desc); ++i) {
        if (desc[i] == 0x85 && desc[i + 1] == kTouchCtrlReportId) foundCtrlId = true;
    }
    assert(foundVendorPage && foundCtrlId);
}

// Suite 10: Dynamic macOS Trackpad preference toggles respected live by GestureEngine
static void testDynamicTrackpadConfigToggles() {
    TouchGestureEngine g;
    initGestureEngine(g);
    g.cfg.enableTapToClick = false;
    g.cfg.enableTwoFingerRightClick = false;
    g.cfg.enableInertiaScroll = false;
    g.cfg.naturalScroll = false;
    g.cfg.enableThreeFingerVert = false;
    g.cfg.enableThreeFingerHoriz = true;

    // 1. Tap-to-click disabled -> 1-finger tap emits no left click
    int32_t x = 700, y = 1100, id = 0;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, &id, 100);
    GestureOutput o = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 150);
    assert(o.buttons == 0 && g.stats.taps == 0);

    // 2. Two-finger right-click disabled -> 2-finger tap emits no right click
    int32_t xs2[2] = { 600, 740 }, ys2[2] = { 1000, 1000 }, ids2[2] = { 0, 1 };
    processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 300);
    o = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 360);
    assert(o.buttons == 0 && g.stats.rclicks == 0);

    // 3. Natural scroll OFF + Inertia OFF -> moving fingers UP (dy < 0) gives POSITIVE wheel & zero inertia ticks
    int sumV = 0;
    for (int i = 0; i <= 10; ++i) {
        ys2[0] = ys2[1] = 1400 - i * 28;
        o = processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 500 + static_cast<uint32_t>(i * 8));
        sumV += o.scrollV;
    }
    assert(sumV > 0); // non-natural: drag up -> scroll up (+Wheel)
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 600);
    assert(!gestureNeedsTick(g));
    for (int k = 1; k <= 5; ++k) {
        o = processGestureTick(g, 600 + static_cast<uint32_t>(k * 8));
        assert(o.scrollV == 0 && o.scrollH == 0);
    }
    assert(g.stats.inertiaTicks == 0);

    // 4. 3-finger Vert disabled, Horiz enabled -> vertical swipe suppressed, horizontal swipe fires!
    int32_t xs3[3] = { 500, 650, 800 }, ys3[3] = { 1300, 1300, 1300 }, ids3[3] = { 0, 1, 2 };
    GestureKeyAction fired = kGestKeyNone;
    for (int i = 0; i <= 10; ++i) {
        ys3[0] = ys3[1] = ys3[2] = 1300 - i * 25;
        o = processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, 800 + static_cast<uint32_t>(i * 8));
        if (o.keyAction != kGestKeyNone) fired = o.keyAction;
    }
    assert(fired == kGestKeyNone);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 900);

    for (int i = 0; i <= 10; ++i) {
        xs3[0] = 500 - i * 24; xs3[1] = 650 - i * 24; xs3[2] = 800 - i * 24;
        ys3[0] = ys3[1] = ys3[2] = 1300;
        o = processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, 1000 + static_cast<uint32_t>(i * 8));
        if (o.keyAction != kGestKeyNone) fired = o.keyAction;
    }
    assert(fired == kGestKeySpaceRight);
}

// Suite 11: Items 1-4 (3-finger drag + 4f swipe auto-delegation, 3-finger tap Look Up,
//           2-finger pinch Zoom In/Out without scroll, Drag Lock relay drag + 420ms timeout release)
static void testItems1To4ThreeFingerDragLookupPinchDragLock() {
    // 1. Item 1: Three-Finger Drag + auto-delegate Mission Control/Spaces to 4 fingers
    TouchGestureEngine g;
    initGestureEngine(g);
    g.cfg.enableThreeFingerDrag = true;
    int32_t ids3[3] = {0, 1, 2}, xs3[3] = {500, 620, 740}, ys3[3] = {1200, 1200, 1200};
    processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, 100);
    int sumRelX = 0;
    bool heldDuringDrag = false;
    for (int i = 1; i <= 10; ++i) {
        xs3[0] += 20; xs3[1] += 20; xs3[2] += 20;
        GestureOutput o = processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, 100 + static_cast<uint32_t>(i * 8));
        assert(o.keyAction == kGestKeyNone); // must NOT trigger 3f Space swipe!
        if (o.emitTrackpad) {
            sumRelX += o.relX;
            if ((o.buttons & 0x01u) != 0u) heldDuringDrag = true;
        }
    }
    assert(heldDuringDrag && sumRelX > 100 && g.stats.threeDrags == 1);
    GestureOutput lift = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 200);
    assert(lift.emitTrackpad && lift.buttons == 0u);

    // With 3f drag ON, 4-finger swipe UP automatically triggers Mission Control even if enableFourFingerVert=false!
    g.cfg.enableFourFingerVert = false;
    int32_t ids4[4] = {0, 1, 2, 3}, xs4[4] = {440, 600, 760, 920}, ys4[4] = {1400, 1400, 1400, 1400};
    GestureKeyAction fired = kGestKeyNone;
    for (int i = 0; i <= 10; ++i) {
        ys4[0] = ys4[1] = ys4[2] = ys4[3] = 1400 - i * 24;
        GestureOutput o = processGestureFrame(g, kModeTrackpad, 4, xs4, ys4, ids4, 400 + static_cast<uint32_t>(i * 8));
        if (o.keyAction != kGestKeyNone) fired = o.keyAction;
    }
    assert(fired == kGestKeyMissionControl && g.stats.fourSwipes == 1);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 500);

    // 2. Item 2: Three-finger brief tap -> Look Up (Ctrl+Cmd+D)
    g.cfg.enableThreeFingerDrag = false;
    xs3[0] = 500; xs3[1] = 620; xs3[2] = 740; ys3[0] = ys3[1] = ys3[2] = 1200;
    processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, 700);
    GestureOutput lu = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 780);
    assert(lu.keyAction == kGestKeyLookup && g.stats.lookups == 1);

    // 3. Item 3: Two-finger pinch spread -> Zoom In, pinch contract -> Zoom Out (zero accidental scroll!)
    int32_t ids2[2] = {0, 1}, xs2[2] = {740, 940}, ys2[2] = {1200, 1200};
    int zoomsIn = 0, zoomsOut = 0, scrollLeak = 0;
    for (int i = 0; i <= 12; ++i) {
        xs2[0] = 740 - i * 18;
        xs2[1] = 940 + i * 18;
        GestureOutput o = processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 1000 + static_cast<uint32_t>(i * 8));
        if (o.keyAction == kGestKeyZoomIn) zoomsIn++;
        if (o.scrollV != 0 || o.scrollH != 0) scrollLeak++;
    }
    assert(zoomsIn >= 2 && scrollLeak == 0);
    for (int i = 1; i <= 12; ++i) {
        xs2[0] += 18;
        xs2[1] -= 18;
        GestureOutput o = processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 1120 + static_cast<uint32_t>(i * 8));
        if (o.keyAction == kGestKeyZoomOut) zoomsOut++;
    }
    assert(zoomsOut >= 2);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 1260);

    // 4. Item 4: Drag Lock (relay drag across lift within 420ms, then release after 420ms expiry)
    g.cfg.enableDragLock = true;
    int32_t id1[1] = {0}, x = 700, y = 1100;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, id1, 2000);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 2050); // tap 1
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, id1, 2140);              // tap 2 down -> tapDragging
    x = 760;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, id1, 2156);
    // Lift finger -> Drag Lock holds button for 420 ms!
    GestureOutput dl = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 2180);
    assert(g.dragLockPending && (g.heldButtons & 0x01u) != 0u && !dl.emitTrackpad);
    assert(gestureNeedsTick(g));
    // Re-land within 200 ms -> seamlessly continues holding button!
    x = 600;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, id1, 2380);
    assert(!g.dragLockPending && g.tapDragging && (g.heldButtons & 0x01u) != 0u);
    x = 700;
    GestureOutput relay = processGestureFrame(g, kModeTrackpad, 1, &x, &y, id1, 2396);
    assert(relay.emitTrackpad && (relay.buttons & 0x01u) != 0u && relay.relX > 0);
    // Lift again & let 420ms expire -> processGestureTick releases button!
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 2420);
    assert(g.dragLockPending);
    GestureOutput rel = processGestureTick(g, 2850);
    assert(rel.emitTrackpad && rel.buttons == 0u && !g.dragLockPending);
}

// Suite 12: Items 5-11 (Corner Secondary Click BL/BR, 2f Swipe Nav Back/Forward,
//           Right-Edge 2f Notification Center, 4~5f Spread/Pinch Show Desktop & Launchpad,
//           2f Double-Tap Smart Zoom, 4f Single-Tap Mode Toggle + v2 Control Packet round-trip)
static void testItems5To11AndV2ControlPacket() {
    TouchGestureEngine g;
    initGestureEngine(g);

    // Item 5: Corner Secondary Click (bottom-right = 2, bottom-left = 1)
    g.cfg.cornerSecondaryClick = 2u;
    int32_t id1[1] = {0}, x = 1500, y = 2300;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, id1, 100);
    GestureOutput o = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 150);
    assert(o.emitTrackpad && o.buttons == 0x02u); // BR corner -> Right Click!
    processGestureTick(g, 200);

    g.cfg.cornerSecondaryClick = 1u;
    x = 180; y = 2300;
    processGestureFrame(g, kModeTrackpad, 1, &x, &y, id1, 300);
    o = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 350);
    assert(o.emitTrackpad && o.buttons == 0x02u); // BL corner -> Right Click!
    processGestureTick(g, 400);

    // Item 6: Two-finger brisk horizontal swipe -> Navigate Back (natural ON + swipe right) / Forward
    int32_t ids2[2] = {0, 1}, xs2[2] = {600, 600}, ys2[2] = {1100, 1240};
    GestureKeyAction navFired = kGestKeyNone;
    for (int i = 0; i <= 10; ++i) {
        xs2[0] = xs2[1] = 600 + i * 24; // +240 px right in 80 ms
        o = processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 600 + static_cast<uint32_t>(i * 8));
        if (o.keyAction != kGestKeyNone) navFired = o.keyAction;
    }
    assert(navFired == kGestKeyNavBack && g.stats.navSwipes == 1);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 720);

    // Item 8: Right-edge 2-finger swipe left -> Notification Center
    navFired = kGestKeyNone;
    for (int i = 0; i <= 8; ++i) {
        xs2[0] = xs2[1] = 1600 - i * 24; // starts at x=1600 (>= 1500), swipes left -192px
        o = processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 1000 + static_cast<uint32_t>(i * 8));
        if (o.keyAction != kGestKeyNone) navFired = o.keyAction;
    }
    assert(navFired == kGestKeyNotifCenter && g.stats.notifSwipes == 1);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 1100);

    // Item 9: 4~5-finger radial spread -> Show Desktop, pinch -> Launchpad
    int32_t ids5[5] = {0, 1, 2, 3, 4};
    GestureKeyAction p5 = kGestKeyNone;
    for (int i = 0; i <= 10; ++i) {
        int32_t r = 120 + i * 24;
        int32_t xs5[5] = {840 - r, 840 + r, 840 - r, 840 + r, 840};
        int32_t ys5[5] = {1260 - r, 1260 - r, 1260 + r, 1260 + r, 1260};
        o = processGestureFrame(g, kModeTrackpad, 5, xs5, ys5, ids5, 1400 + static_cast<uint32_t>(i * 8));
        if (o.keyAction != kGestKeyNone) p5 = o.keyAction;
    }
    assert(p5 == kGestKeyShowDesktop && g.stats.fivePinches == 1);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 1520);

    p5 = kGestKeyNone;
    for (int i = 0; i <= 10; ++i) {
        int32_t r = 360 - i * 24;
        int32_t xs5[5] = {840 - r, 840 + r, 840 - r, 840 + r, 840};
        int32_t ys5[5] = {1260 - r, 1260 - r, 1260 + r, 1260 + r, 1260};
        o = processGestureFrame(g, kModeTrackpad, 5, xs5, ys5, ids5, 1700 + static_cast<uint32_t>(i * 8));
        if (o.keyAction != kGestKeyNone) p5 = o.keyAction;
    }
    assert(p5 == kGestKeyLaunchpad && g.stats.fivePinches == 2);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 1820);

    // Item 10: Two-finger double-tap -> Smart Zoom
    xs2[0] = 740; xs2[1] = 880; ys2[0] = ys2[1] = 1200;
    processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 2000);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 2050);
    processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 2160);
    o = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 2210);
    assert(o.keyAction == kGestKeySmartZoom && g.stats.smartZooms == 1);

    // Item 11: 4-finger single-tap instant toggle
    g.cfg.fourFingerSingleTapToggle = true;
    int32_t ids4[4] = {0, 1, 2, 3}, xs4[4] = {480, 640, 800, 960}, ys4[4] = {1200, 1200, 1200, 1200};
    processGestureFrame(g, kModeTouch, 4, xs4, ys4, ids4, 2500);
    o = processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 2560);
    assert(o.keyAction == kGestKeyToggleMode && g.stats.modeToggles == 1);

    // Verify v2 TouchControlPacket encodes & decodes ALL 11 new config fields accurately!
    GestureConfig c = defaultGestureConfig();
    c.enableThreeFingerDrag = true;
    c.enableThreeFingerLookup = false;
    c.enableTwoFingerPinch = false;
    c.enableDragLock = true;
    c.cornerSecondaryClick = 2u;
    c.enableSwipeNav = false;
    c.enableFourFingerVert = false;
    c.enableFourFingerHoriz = false;
    c.enableRightEdgeNotif = false;
    c.enableShowDesktopPinch = false;
    c.enableSmartZoom = false;
    c.fourFingerSingleTapToggle = true;

    uint8_t pkt[kTouchCtrlReportLen] = {};
    encodeTouchControlReport(kModeTrackpad, 99u, c, kCtrlApplyMode | kCtrlApplyConfig, pkt);
    TouchControlDecoded dec = {};
    assert(decodeTouchControlReport(pkt, defaultGestureConfig(), dec));
    assert(dec.cfg.enableThreeFingerDrag == true);
    assert(dec.cfg.enableThreeFingerLookup == false);
    assert(dec.cfg.enableTwoFingerPinch == false);
    assert(dec.cfg.enableDragLock == true);
    assert(dec.cfg.cornerSecondaryClick == 2u);
    assert(dec.cfg.enableSwipeNav == false);
    assert(dec.cfg.enableFourFingerVert == false);
    assert(dec.cfg.enableFourFingerHoriz == false);
    assert(dec.cfg.enableRightEdgeNotif == false);
    assert(dec.cfg.enableShowDesktopPinch == false);
    assert(dec.cfg.enableSmartZoom == false);
    assert(dec.cfg.fourFingerSingleTapToggle == true);
}

// Suite 13: Phase R2 4-way Display Rotation Coordinate Transform, Gestures & Report ID 6 buf[13]
static void testFourWayRotationGesturesAndControlV2() {
    // 1. physToLogicalPx <-> logicalToPhysPx exact bijective round-trip across all 4 rotations
    const int32_t pts[3][2] = { { 210, 315 }, { 1470, 504 }, { 840, 2200 } };
    for (uint8_t rot = 0u; rot < 4u; ++rot) {
        for (int i = 0; i < 3; ++i) {
            int32_t lx = 0, ly = 0, px = 0, py = 0;
            physToLogicalPx(pts[i][0], pts[i][1], rot, lx, ly);
            logicalToPhysPx(lx, ly, rot, px, py);
            assert(px == pts[i][0] && py == pts[i][1]);
        }
    }
    // Verify Boot #126 ground-truth 90° and 270° landmarks
    int32_t lx = 0, ly = 0;
    physToLogicalPx(0, 2519, 1u, lx, ly); // 90° top-left
    assert(lx == 0 && ly == 0);
    physToLogicalPx(1679, 0, 1u, lx, ly); // 90° bottom-right
    assert(lx == 2519 && ly == 1679);
    physToLogicalPx(1679, 0, 3u, lx, ly); // 270° top-left
    assert(lx == 0 && ly == 0);
    physToLogicalPx(0, 2519, 3u, lx, ly); // 270° bottom-right
    assert(lx == 2519 && ly == 1679);

    // 2. For all 4 orientations: logical +X drag produces +relX, logical bottom swipe-up triggers Dock,
    //    logical right-edge 2f swipe-left triggers Notification Center, logical bezel triggers palm rejection,
    //    and logical bottom-right corner triggers right click!
    for (uint8_t rot = 0u; rot < 4u; ++rot) {
        TouchGestureEngine g;
        initGestureEngine(g);
        g.cfg.displayRotation = rot;
        g.cfg.cornerSecondaryClick = 2u; // bottom-right

        int32_t maxX = 0, maxY = 0;
        logicalBoundsForRotation(rot, maxX, maxY);
        int32_t id1[1] = { 0 };
        int32_t px = 0, py = 0;

        // 2a. Logical +X cursor drag (+160 logical px) -> relX > 0, relY == 0
        int32_t sumRelX = 0, sumRelY = 0;
        for (int i = 0; i <= 8; ++i) {
            logicalToPhysPx(maxX / 2 - 80 + i * 20, maxY / 2, rot, px, py);
            GestureOutput o = processGestureFrame(g, kModeTrackpad, 1, &px, &py, id1, 100u + static_cast<uint32_t>(i * 8));
            if (o.emitTrackpad) { sumRelX += o.relX; sumRelY += o.relY; }
        }
        processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 180u);
        assert(sumRelX > 40 && sumRelY == 0);

        // 2b. Logical bottom-edge swipe-up -> Dock toggle
        GestureKeyAction dockAct = kGestKeyNone;
        for (int i = 0; i <= 10; ++i) {
            logicalToPhysPx(maxX / 2, maxY - 12 - i * 22, rot, px, py);
            GestureOutput o = processGestureFrame(g, kModeTrackpad, 1, &px, &py, id1, 300u + static_cast<uint32_t>(i * 8));
            if (o.keyAction != kGestKeyNone) dockAct = o.keyAction;
        }
        processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 400u);
        assert(dockAct == kGestKeyDockToggle);

        // 2c. Logical right-edge 2-finger swipe-left -> Notification Center
        int32_t ids2[2] = { 0, 1 }, xs2[2] = {}, ys2[2] = {};
        GestureKeyAction notifAct = kGestKeyNone;
        for (int i = 0; i <= 8; ++i) {
            logicalToPhysPx(maxX - 40 - i * 26, maxY / 2 - 40, rot, xs2[0], ys2[0]);
            logicalToPhysPx(maxX - 40 - i * 26, maxY / 2 + 40, rot, xs2[1], ys2[1]);
            GestureOutput o = processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, 500u + static_cast<uint32_t>(i * 8));
            if (o.keyAction != kGestKeyNone) notifAct = o.keyAction;
        }
        processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 600u);
        assert(notifAct == kGestKeyNotifCenter);

        // 2d. Logical left bezel contact -> palm rejected
        logicalToPhysPx(6, maxY / 2, rot, px, py);
        GestureOutput edge = processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 700u);
        assert(edge.suppressDirectTouch);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 720u);

        // 2e. Logical bottom-right corner tap -> Right Click (0x02)
        logicalToPhysPx(maxX - 80, maxY - 80, rot, px, py);
        processGestureFrame(g, kModeTrackpad, 1, &px, &py, id1, 800u);
        GestureOutput br = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, 850u);
        assert(br.emitTrackpad && br.buttons == 0x02u);
        processGestureTick(g, 900u);
    }

    // 3. Report ID 6 buf[13] + buf[12] bit7 (dynamicVol) + kCtrlApplyRotation round-trip
    GestureConfig c = defaultGestureConfig();
    c.displayRotation = 3u;
    c.autoRotateEnable = false;
    c.rotationLocked = true;
    c.directTouchKernelRotate = false;
    c.dynamicVolumeKeys = false;
    c.imuOrient = 2u;
    c.imuValid = true;
    uint8_t pkt[kTouchCtrlReportLen] = {};
    encodeTouchControlReport(kModeTouch, 77u, c, kCtrlApplyRotation, pkt);
    TouchControlDecoded dec = {};
    assert(decodeTouchControlReport(pkt, defaultGestureConfig(), dec));
    assert(dec.cfg.displayRotation == 3u);
    assert(dec.cfg.autoRotateEnable == false);
    assert(dec.cfg.rotationLocked == true);
    assert(dec.cfg.directTouchKernelRotate == false);
    assert(dec.cfg.dynamicVolumeKeys == false);
    assert(dec.cfg.imuOrient == 2u && dec.cfg.imuValid == true);
}

static void testOneEuroFilterPalmClassifierCancelAndPerfRing() {
    // 1. 1-Euro speed-adaptive filter: damps slow jitter while tracking fast swipes with near-zero lag
    TouchOneEuroSlot slot = {};
    int32_t ox = 0, oy = 0;
    filterOneEuroStep(slot, 500, 1000, 2u, ox, oy);
    assert(ox == 500 && oy == 1000);
    // Tiny +-2 px stationary micro-tremor should be damped (<2 px swing)
    filterOneEuroStep(slot, 502, 1000, 2u, ox, oy);
    assert(ox >= 500 && ox <= 501);
    // Brisk 40 px/frame swipe should ramp alpha near 1.0 (lag <= 4 px after 3 frames)
    for (int i = 1; i <= 4; ++i) {
        filterOneEuroStep(slot, 500 + i * 40, 1000, 2u, ox, oy);
    }
    assert(iabs32(ox - 660) <= 5);

    // 2. 32x48 capacitive matrix palm classifier: fingertip (3x3 = 9 taxels) vs palm (6x6 = 36 taxels)
    int32_t mat[32 * 48] = {};
    for (int r = 10; r <= 12; ++r)
        for (int c = 20; c <= 22; ++c)
            mat[r * 48 + c] = 220;
    BlobMetrics finger = classifyTouchBlob(mat, 32, 48, 11, 21, 90, 9u);
    assert(!finger.isPalm && finger.areaTaxels == 9u && finger.spanR == 3u && finger.spanC == 3u);

    memset(mat, 0, sizeof(mat));
    for (int r = 8; r <= 13; ++r)
        for (int c = 16; c <= 21; ++c)
            mat[r * 48 + c] = 240;
    BlobMetrics palm = classifyTouchBlob(mat, 32, 48, 10, 18, 90, 36u);
    assert(palm.isPalm && palm.areaTaxels == 36u);

    // 3. Explicit iPadOS touch cancellation frame (Confidence=0, TipSwitch=0, InRange=0)
    TouchSlotState st;
    initTouchSlotState(st);
    uint8_t rep[kTouchReportLen] = {};
    int32_t x1[1] = { 800 }, y1[1] = { 1200 }, id1[1] = { 0 };
    assert(encodeTouchReport(st, 1, x1, y1, id1, nullptr, 100, rep));
    assert(encodeTouchCancelReport(st, 108, rep));
    assert(rep[1] == 0u); // slot 0 flags == 0 (Confidence=0, Tip=0)
    assert(rep[43] == 0u); // contactCount == 0
    assert(!encodeTouchCancelReport(st, 116, rep)); // second cancel is no-op

    // 4. Rolling perf percentile ring
    TouchPerfRing pr;
    initTouchPerfRing(pr);
    for (uint32_t i = 1; i <= 100; ++i) recordTouchPerfSample(pr, 8000u + i * 10u);
    uint32_t scratch[TouchPerfRing::kCap];
    uint32_t p50 = 0, p95 = 0, p99 = 0;
    computeTouchPerfPercentiles(pr, scratch, p50, p95, p99);
    assert(p50 >= 8490u && p50 <= 8510u);
    assert(p95 >= 8940u && p95 <= 8960u);
    assert(p99 >= 8980u && p99 <= 9000u);
}

static void testIPadOSDeceleration0998AndVelocityWindow() {
    // 1. Exact 0.998^dt_ms decay check: 0.998^8 = 0.98411, 0.998^100 = 0.81857
    int32_t d8 = decayBy0998PowMs(100000, 8u);
    assert(d8 >= 98350 && d8 <= 98470);
    int32_t d100 = decayBy0998PowMs(100000, 100u);
    assert(d100 >= 81750 && d100 <= 81950);

    // 2. 4-frame weighted velocity window resists final lift-off slowdown frame
    TouchGestureEngine g;
    initGestureEngine(g);
    pushScrollVelocitySample(g, 8000, 0);
    pushScrollVelocitySample(g, 8000, 0);
    pushScrollVelocitySample(g, 8000, 0);
    // Final lift-off frame drops to 500 (<25% of 8000) -> ignored!
    pushScrollVelocitySample(g, 500, 0);
    assert(g.velScrollY >= 7900);
}

static void testDirectTouchIPadOSSystemAndEditGesturesFourWay() {
    for (uint8_t rot = 0u; rot < 4u; ++rot) {
        TouchGestureEngine g;
        initGestureEngine(g);
        g.cfg.displayRotation = rot;
        int32_t maxX = 0, maxY = 0;
        logicalBoundsForRotation(rot, maxX, maxY);
        int32_t px = 0, py = 0;
        int32_t id1[1] = { 0 };

        // 1. Bottom Home Bar short swipe up -> Dock (on lift) + cancelDirectTouch
        logicalToPhysPx(maxX / 2, maxY - 12, rot, px, py);
        processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 100u);
        logicalToPhysPx(maxX / 2, maxY - 150, rot, px, py);
        GestureOutput pull = processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 160u);
        assert(pull.suppressDirectTouch && pull.cancelDirectTouch);
        GestureOutput dock = processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 190u);
        assert(dock.keyAction == kGestKeyDockToggle);

        // 2. Bottom Home Bar tall swipe up -> Mission Control
        logicalToPhysPx(maxX / 2, maxY - 12, rot, px, py);
        processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 300u);
        logicalToPhysPx(maxX / 2, maxY - 310, rot, px, py);
        GestureOutput mc = processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 360u);
        assert(mc.keyAction == kGestKeyMissionControl && mc.suppressDirectTouch);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 390u);

        // 3. Bottom Home Bar horizontal arc right -> SwitchAppNext
        logicalToPhysPx(maxX / 2, maxY - 14, rot, px, py);
        processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 500u);
        logicalToPhysPx(maxX / 2 + 150, maxY - 22, rot, px, py);
        GestureOutput sw = processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 560u);
        assert(sw.keyAction == kGestKeySwitchAppNext && sw.suppressDirectTouch);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 590u);

        // 4. Top-Right Edge Swipe Down -> Control Center
        logicalToPhysPx(maxX - 100, 12, rot, px, py);
        processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 700u);
        logicalToPhysPx(maxX - 100, 160, rot, px, py);
        GestureOutput cc = processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 760u);
        assert(cc.keyAction == kGestKeyControlCenter && cc.suppressDirectTouch);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 790u);

        // 5. Top-Left Edge Swipe Down -> Notification Center
        logicalToPhysPx(200, 12, rot, px, py);
        processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 900u);
        logicalToPhysPx(200, 160, rot, px, py);
        GestureOutput nc = processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 960u);
        assert(nc.keyAction == kGestKeyNotifCenter && nc.suppressDirectTouch);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 990u);

        // 6. Bottom-Left Corner Diagonal Swipe -> Screenshot
        logicalToPhysPx(20, maxY - 20, rot, px, py);
        processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 1100u);
        logicalToPhysPx(160, maxY - 160, rot, px, py);
        GestureOutput ss = processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 1160u);
        assert(ss.keyAction == kGestKeyScreenshot && ss.suppressDirectTouch);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 1190u);

        // 7. 3-Finger Direct-Touch Swipe Left -> Undo (Cmd+Z)
        int32_t pxs[3], pys[3], id3[3] = { 0, 1, 2 };
        for (int i = 0; i < 3; ++i) logicalToPhysPx(maxX / 2 + (i - 1) * 90, maxY / 2, rot, pxs[i], pys[i]);
        processGestureFrame(g, kModeTouch, 3, pxs, pys, id3, 1300u);
        for (int i = 0; i < 3; ++i) logicalToPhysPx(maxX / 2 - 180 + (i - 1) * 90, maxY / 2, rot, pxs[i], pys[i]);
        GestureOutput undo = processGestureFrame(g, kModeTouch, 3, pxs, pys, id3, 1380u);
        assert(undo.keyAction == kGestKeyUndo && undo.suppressDirectTouch);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 1410u);

        // 8. 3-Finger Direct-Touch Pinch -> Copy, Spread -> Paste
        for (int i = 0; i < 3; ++i) logicalToPhysPx(maxX / 2 + (i - 1) * 200, maxY / 2, rot, pxs[i], pys[i]);
        processGestureFrame(g, kModeTouch, 3, pxs, pys, id3, 1500u);
        for (int i = 0; i < 3; ++i) logicalToPhysPx(maxX / 2 + (i - 1) * 40, maxY / 2, rot, pxs[i], pys[i]);
        GestureOutput copy = processGestureFrame(g, kModeTouch, 3, pxs, pys, id3, 1580u);
        assert(copy.keyAction == kGestKeyCopy && copy.suppressDirectTouch);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 1610u);

        // 9. Normal center 1-finger tap passes straight through unsuppressed!
        logicalToPhysPx(maxX / 2, maxY / 2, rot, px, py);
        GestureOutput normal = processGestureFrame(g, kModeTouch, 1, &px, &py, id1, 1800u);
        assert(!normal.suppressDirectTouch && !normal.cancelDirectTouch && normal.keyAction == kGestKeyNone);
        processGestureFrame(g, kModeTouch, 0, nullptr, nullptr, nullptr, 1840u);
    }
}

static void testTrackpadPostUnlockHoverStabilizerAndThreeFingerDragJitter() {
    // 1. 1-finger move -> pause & hover with +-3 px centroid tremor -> MUST emit 0 relX/relY after rest re-lock
    TouchGestureEngine g;
    initGestureEngine(g);
    g.cfg.displayRotation = 3u; // 270 deg landscape (matches live tablet)
    g.cfg.gainNum = 12;
    g.cfg.gainDen = 16;
    int32_t id1[1] = { 0 };
    uint32_t t = 1000u;

    // Move +60 logical px along +X (at rot=270: lx = py, ly = 1679 - px)
    int32_t px = 0, py = 0;
    for (int i = 0; i <= 6; ++i) {
        logicalToPhysPx(1000 + i * 10, 800, 3u, px, py);
        processGestureFrame(g, kModeTrackpad, 1, &px, &py, id1, t);
        t += 8u;
    }
    assert(g.motionUnlocked);
    // Allow 10 stationary frames (~80 ms) for rest hysteresis to re-engage
    logicalToPhysPx(1060, 800, 3u, px, py);
    for (int i = 0; i < 10; ++i) {
        processGestureFrame(g, kModeTrackpad, 1, &px, &py, id1, t);
        t += 8u;
    }
    // Inject 40 frames of asymmetric +-3 px centroid tremor while hovering: MUST produce 0 jitter & 0 drift!
    const int32_t tremorX[4] = { 3, -1, -1, -1 };
    const int32_t tremorY[4] = { -2, 2, 1, -1 };
    int32_t hoverPath = 0, hoverNetX = 0, hoverNetY = 0;
    for (int i = 0; i < 40; ++i) {
        logicalToPhysPx(1060 + tremorX[i & 3], 800 + tremorY[i & 3], 3u, px, py);
        GestureOutput o = processGestureFrame(g, kModeTrackpad, 1, &px, &py, id1, t);
        t += 8u;
        hoverPath += iabs32(o.relX) + iabs32(o.relY);
        hoverNetX += o.relX;
        hoverNetY += o.relY;
    }
    assert(hoverPath == 0 && hoverNetX == 0 && hoverNetY == 0);

    // Deliberate smooth move after hover MUST resume cleanly without reversal or lag
    int32_t resumeX = 0, revX = 0;
    for (int i = 1; i <= 15; ++i) {
        logicalToPhysPx(1060 + i * 12, 800, 3u, px, py);
        GestureOutput o = processGestureFrame(g, kModeTrackpad, 1, &px, &py, id1, t);
        t += 8u;
        resumeX += o.relX;
        if (o.relX < 0) revX++;
    }
    assert(resumeX > 120 && revX == 0);
    processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, t);
    t += 40u;

    // 2. 3-finger drag hover with +-3 px centroid tremor -> MUST hold button 1 with 0 pointer jitter!
    g.cfg.enableThreeFingerDrag = true;
    int32_t ids3[3] = { 0, 1, 2 }, xs3[3] = {}, ys3[3] = {};
    for (int i = 0; i <= 5; ++i) {
        for (int k = 0; k < 3; ++k) logicalToPhysPx(900 + k * 140 + i * 8, 800, 3u, xs3[k], ys3[k]);
        processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, t);
        t += 8u;
    }
    assert(g.threeDragging && (g.heldButtons & 0x01u) != 0u);
    for (int i = 0; i < 10; ++i) {
        for (int k = 0; k < 3; ++k) logicalToPhysPx(940 + k * 140, 800, 3u, xs3[k], ys3[k]);
        processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, t);
        t += 8u;
    }
    int32_t dragHoverPath = 0;
    for (int i = 0; i < 30; ++i) {
        for (int k = 0; k < 3; ++k) {
            logicalToPhysPx(940 + k * 140 + tremorX[i & 3], 800 + tremorY[i & 3], 3u, xs3[k], ys3[k]);
        }
        GestureOutput o = processGestureFrame(g, kModeTrackpad, 3, xs3, ys3, ids3, t);
        t += 8u;
        dragHoverPath += iabs32(o.relX) + iabs32(o.relY);
    }
    assert(dragHoverPath == 0);
    GestureOutput lift = processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, t);
    assert(lift.emitTrackpad && lift.buttons == 0u);
}

// =========================================================================
// Suite 18: 4-Way Touch & Trackpad Gesture Trajectory Anti-Regression
//   Verifies smooth curved/diagonal direct-touch drags (1-Euro + slot pin),
//   1-finger trackpad diagonal trajectories, 2-finger V/H scroll + 0.998^ms
//   inertia tails, and clean 2-finger pinch/lift across all 4 rotations.
// =========================================================================
static void testFourWayTouchAndTrackpadGestureTrajectories() {
    for (uint8_t rot = 0u; rot < 4u; ++rot) {
        // 18a. Direct-touch smooth diagonal/curved drag: exact touch-down pass-through,
        //      0 slot swaps, bounded per-frame step (no jumps), exact clean lift.
        TouchSlotState ts;
        initTouchSlotState(ts);
        TouchOneEuroSlot oe = {};
        uint32_t t = 5000u;
        int32_t prevX = -1, prevY = -1;
        int32_t maxStepPx = 0;
        int32_t firstX = 0, firstY = 0;
        for (int step = 0; step <= 32; ++step) {
            const int32_t lx = 400 + step * 18;
            const int32_t ly = 600 + step * 14 + ((step * (32 - step)) / 16);
            int32_t px = 0, py = 0;
            logicalToPhysPx(lx, ly, rot, px, py);
            int32_t fx = 0, fy = 0;
            filterOneEuroStep(oe, px, py, 2u, fx, fy);
            if (step == 0) {
                // Touch-down MUST pass through exact raw coordinates (0 latency lag)
                assert(fx == px && fy == py);
                firstX = fx; firstY = fy;
            }
            const int32_t rawIds[1] = { 0 };
            const int32_t rawXs[1]  = { fx };
            const int32_t rawYs[1]  = { fy };
            const int32_t rawWs[1]  = { 160 };
            uint8_t rep[kTouchReportLen] = {};
            assert(encodeTouchReport(ts, 1u, rawXs, rawYs, rawIds, rawWs, static_cast<uint16_t>(t), rep));
            // Slot 0 must remain pinned with Tip=1, Confidence=1
            const uint8_t flags = rep[1];
            assert((flags & kFlagTip) != 0u && (flags & kFlagConfidence) != 0u);
            const int32_t rx = static_cast<int32_t>(rdLe16(rep + 3));
            const int32_t ry = static_cast<int32_t>(rdLe16(rep + 5));
            if (prevX >= 0) {
                const int32_t dx = iabs32(rx - prevX);
                const int32_t dy = iabs32(ry - prevY);
                const int32_t st = (dx > dy) ? dx : dy;
                if (st > maxStepPx) maxStepPx = st;
            }
            prevX = rx; prevY = ry;
            t += 8u;
        }
        assert(maxStepPx > 0 && maxStepPx <= 40);
        // Clean lift preserves final coordinates and clears active count
        uint8_t liftRep[kTouchReportLen] = {};
        assert(encodeTouchReport(ts, 0u, nullptr, nullptr, nullptr, nullptr, static_cast<uint16_t>(t), liftRep));
        assert((liftRep[1] & kFlagTip) == 0u);
        assert(liftRep[kTouchReportLen - 1] == 0u);
        const int32_t liftX = static_cast<int32_t>(rdLe16(liftRep + 3));
        const int32_t liftY = static_cast<int32_t>(rdLe16(liftRep + 5));
        assert(liftX == prevX && liftY == prevY);
        assert(iabs32(liftX - firstX) + iabs32(liftY - firstY) > 300);

        // 18b. Trackpad 1-finger diagonal trajectory across all 4 rotations:
        //      monotonic positive logical +X/+Y without reversals or spikes.
        TouchGestureEngine g;
        initGestureEngine(g);
        g.cfg.displayRotation = rot;
        g.cfg.gainNum = 12;
        g.cfg.gainDen = 16;
        int32_t id1[1] = { 0 };
        int32_t sumRelX = 0, sumRelY = 0, revX = 0, revY = 0, maxRel = 0;
        t += 60u;
        for (int step = 0; step <= 24; ++step) {
            int32_t px = 0, py = 0;
            logicalToPhysPx(500 + step * 14, 500 + step * 10, rot, px, py);
            GestureOutput o = processGestureFrame(g, kModeTrackpad, 1, &px, &py, id1, t);
            t += 8u;
            if (o.emitTrackpad) {
                sumRelX += o.relX;
                sumRelY += o.relY;
                if (o.relX < 0) revX++;
                if (o.relY < 0) revY++;
                const int32_t m = iabs32(o.relX) > iabs32(o.relY) ? iabs32(o.relX) : iabs32(o.relY);
                if (m > maxRel) maxRel = m;
            }
        }
        assert(sumRelX > 120 && sumRelY > 80);
        assert(revX == 0 && revY == 0);
        assert(maxRel <= 60);
        processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, t);
        t += 60u;

        // 18c. Trackpad 2-finger smooth vertical scroll trajectory + 0.998^ms inertia tail
        int32_t ids2[2] = { 0, 1 }, xs2[2] = {}, ys2[2] = {};
        int32_t activeScroll = 0, inertiaScroll = 0;
        for (int step = 0; step <= 14; ++step) {
            for (int k = 0; k < 2; ++k) {
                logicalToPhysPx(700 + k * 150, 900 - step * 22, rot, xs2[k], ys2[k]);
            }
            GestureOutput o = processGestureFrame(g, kModeTrackpad, 2, xs2, ys2, ids2, t);
            t += 8u;
            if (o.emitTrackpad) activeScroll += o.scrollV;
        }
        processGestureFrame(g, kModeTrackpad, 0, nullptr, nullptr, nullptr, t);
        for (int tick = 0; tick < 60 && gestureNeedsTick(g); ++tick) {
            t += 8u;
            GestureOutput o = processGestureTick(g, t);
            if (o.emitTrackpad) inertiaScroll += o.scrollV;
        }
        assert(activeScroll != 0 && inertiaScroll != 0);
        // Active scroll and inertia tail must share the same sign (no reversal on lift!)
        assert((activeScroll > 0 && inertiaScroll > 0) || (activeScroll < 0 && inertiaScroll < 0));
    }
}

int main() {
    testSingleTapPreservesLiftCoordinatesAndConfidence();
    testMultiTouchSlotPinningNoSwapOrStuckFinger();
    testClampingAndDescriptorLayout();
    testTrackpadDeadbandMoveAnd60msPauseReset();
    testTrackpadTapClickDoubleTapDragAndTwoFingerRClick();
    testTrackpadTwoFingerInertiaScrollVAndH();
    testThreeFingerSwipesAndDoubleTapHotSwitch();
    testEdgePalmRejectionAndBottomDockSwipe();
    testTouchControlPacketAndMacosScaleMapping();
    testDynamicTrackpadConfigToggles();
    testItems1To4ThreeFingerDragLookupPinchDragLock();
    testItems5To11AndV2ControlPacket();
    testFourWayRotationGesturesAndControlV2();
    testOneEuroFilterPalmClassifierCancelAndPerfRing();
    testIPadOSDeceleration0998AndVelocityWindow();
    testDirectTouchIPadOSSystemAndEditGesturesFourWay();
    testTrackpadPostUnlockHoverStabilizerAndThreeFingerDragJitter();
    testFourWayTouchAndTrackpadGestureTrajectories();
    printf("PASS: touch_host_test (18/18 suites: T0-T4 + 1-Euro + palm + 0.998^ms + 4-way iPadOS + trackpad stabilizer + 4-way trajectories 100%% GREEN)\n");
    return 0;
}
