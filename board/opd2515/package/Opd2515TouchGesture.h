// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency multi-finger gesture & virtual relative trackpad state machine
// for OPPO Pad Mini (OPD2515, 8.8" 1680x2520 @ ~125 Hz GT9966 HBP).
//
// Aligns 1:1 with macOS 27.3 System Settings -> Trackpad & Accessibility -> Trackpad Options.
// Shared directly between kernel driver (Opd2515TouchHid.cpp), userland UI (OPDHidBridge.mm),
// and Mac host ASan/UBSan tests (tests/touch_host_test.cpp -> Gate C).

#pragma once

#include <stdint.h>
#include <string.h>

#include "Opd2515TouchProto.h"

namespace opd2515_touch {

enum TouchMode : uint32_t {
    kModeTouch    = 1u, // Native macOS 27 Direct MultiTouch + 4-finger mode hot-switch
    kModeMouse    = 2u, // Legacy AbsPointer fallback
    kModeBoth     = 3u, // Dual Touch + AbsPointer debug
    kModeTrackpad = 4u, // Virtual Relative Trackpad (full macOS Trackpad gesture suite)
};

constexpr uint8_t  kTrackpadReportId   = 0x05u;
constexpr uint32_t kTrackpadReportLen  = 8u;  // [id=5, buttons, dx_lo, dx_hi, dy_lo, dy_hi, wheel, pan]
constexpr uint8_t  kTouchCtrlReportId  = 0x06u;
constexpr uint32_t kTouchCtrlReportLen = 16u; // [id=6, ver, mode, flagsLo, flagsHi, gainQ4, scrollStep, edgeMargin, modeSeq(4), flagsExt, rsv, applyMask, csum]
constexpr uint8_t  kTouchCtrlVersion   = 2u;

// TouchControlPacket flagsLo bitmask (buf[3], maps 1:1 to macOS System Settings -> Trackpad)
constexpr uint8_t kCtrlFlagNaturalScroll     = 1u << 0; // -g com.apple.swipescrolldirection
constexpr uint8_t kCtrlFlagTapToClick        = 1u << 1; // com.apple.AppleMultitouchTrackpad Clicking
constexpr uint8_t kCtrlFlagTwoFingerRClick   = 1u << 2; // com.apple.AppleMultitouchTrackpad TrackpadRightClick
constexpr uint8_t kCtrlFlagTapDrag           = 1u << 3; // com.apple.AppleMultitouchTrackpad Dragging
constexpr uint8_t kCtrlFlagInertiaScroll     = 1u << 4; // com.apple.AppleMultitouchTrackpad TrackpadMomentumScroll
constexpr uint8_t kCtrlFlagThreeFingerVert   = 1u << 5; // TrackpadThreeFingerVertSwipeGesture
constexpr uint8_t kCtrlFlagThreeFingerHoriz  = 1u << 6; // TrackpadThreeFingerHorizSwipeGesture
constexpr uint8_t kCtrlFlagFourFingerToggle  = 1u << 7; // 4-finger touch <-> trackpad hot-switch enable

// TouchControlPacket flagsHi bitmask (buf[4])
constexpr uint8_t kCtrlFlagHiEdgeFilter      = 1u << 0; // L/R bezel palm rejection
constexpr uint8_t kCtrlFlagHiThreeFingerAll  = 1u << 1; // Master 3-finger gesture enable
constexpr uint8_t kCtrlFlagHiThreeFingerDrag = 1u << 2; // TrackpadThreeFingerDrag (Item 1)
constexpr uint8_t kCtrlFlagHiThreeFingerLook = 1u << 3; // TrackpadThreeFingerTapGesture (Item 2)
constexpr uint8_t kCtrlFlagHiTwoFingerPinch  = 1u << 4; // TrackpadPinch (Item 3)
constexpr uint8_t kCtrlFlagHiDragLock        = 1u << 5; // DragLock (Item 4)
constexpr uint8_t kCtrlFlagHiSwipeNav        = 1u << 6; // -g AppleEnableSwipeNavigateWithScrolls (Item 6)
constexpr uint8_t kCtrlFlagHiFourFingerVert  = 1u << 7; // TrackpadFourFingerVertSwipeGesture (Item 7)

// TouchControlPacket flagsExt bitmask (buf[12])
constexpr uint8_t kCtrlFlagExtFourFingerHoriz   = 1u << 0; // TrackpadFourFingerHorizSwipeGesture (Item 7)
constexpr uint8_t kCtrlFlagExtRightEdgeNotif    = 1u << 1; // TrackpadTwoFingerFromRightEdgeSwipeGesture (Item 8)
constexpr uint8_t kCtrlFlagExtShowDesktopPinch  = 1u << 2; // TrackpadFiveFingerPinchGesture / FourFingerPinch (Item 9)
constexpr uint8_t kCtrlFlagExtSmartZoom         = 1u << 3; // TrackpadTwoFingerDoubleTapGesture (Item 10)
constexpr uint8_t kCtrlFlagExtFourSingleTap     = 1u << 4; // 0=4-finger double-tap, 1=4-finger single-tap (Item 11)
constexpr uint8_t kCtrlFlagExtCornerShift       = 5u;      // bits [6:5]: TrackpadCornerSecondaryClick (0=off, 1=BL, 2=BR) (Item 5)
constexpr uint8_t kCtrlFlagExtCornerMask        = 0x03u << kCtrlFlagExtCornerShift;
constexpr uint8_t kCtrlFlagExtDynamicVol        = 1u << 7; // bit 7: Dynamic Volume Keys (iPadOS rotation-aware Vol+/Vol-)

// TouchControlPacket rotFlags bitmask (buf[13], Phase R2 4-way auto-rotation)
constexpr uint8_t kCtrlRotMask               = 0x03u;    // bits[1:0]: displayRotation (0=0°, 1=90°, 2=180°, 3=270°)
constexpr uint8_t kCtrlRotAutoRotate         = 1u << 2;  // bit 2: autoRotateEnable
constexpr uint8_t kCtrlRotLocked             = 1u << 3;  // bit 3: rotationLocked
constexpr uint8_t kCtrlRotDirectKern         = 1u << 4;  // bit 4: directTouchKernelRotate (default 0: WindowServer rotates kDevTouch natively)
constexpr uint8_t kCtrlRotImuShift           = 5u;       // bits[6:5]: imuOrient (0..3, RO from kernel)
constexpr uint8_t kCtrlRotImuMask            = 0x03u << kCtrlRotImuShift;
constexpr uint8_t kCtrlRotImuValid           = 1u << 7;  // bit 7: imuValid (1 if IMU reported valid orientation)

// TouchControlPacket applyMask bits (buf[14], for setReport)
constexpr uint8_t kCtrlApplyMode             = 1u << 0;
constexpr uint8_t kCtrlApplyConfig           = 1u << 1;
constexpr uint8_t kCtrlApplyRotation         = 1u << 2;

// Dedicated Vendor-Defined Control HID Descriptor (VID 0x27c6, PID 0x9969, UsagePage 0xFF00, Usage 0x01).
// Kept separate from Mouse/Pointer (0x01/0x02) so macOS IOHIDLibUserClient allows normal non-root
// userland apps (OPDTouchControl.app) to read/write Feature Report ID 6 with ZERO TCC prompts.
#define OPD2515_VENDOR_CTRL_DESC \
    0x06, 0x00, 0xff,       /* Usage Page (Vendor Defined 0xFF00) */ \
    0x09, 0x01,             /* Usage (0x01 - OPD2515 Touch Control) */ \
    0xa1, 0x01,             /* Collection (Application) */ \
    0x85, opd2515_touch::kTouchCtrlReportId,/* Report ID (6) */ \
    0x09, 0x02,             /*   Usage (0x02 - Config & Mode Packet) */ \
    0x15, 0x00,             /*   Logical Minimum (0) */ \
    0x26, 0xff, 0x00,       /*   Logical Maximum (255) */ \
    0x75, 0x08,             /*   Report Size (8) */ \
    0x95, 0x0f,             /*   Report Count (15) */ \
    0xb1, 0x02,             /*   Feature (Data, Var, Abs) */ \
    0xc0,                   /* End Collection (Application) */

// Standard Relative Pointer + Vertical Wheel + Consumer AC Pan (Horizontal Scroll).
// Verified against macOS 27.3 IOHIDEventDriver::handleScrollReport (0x01/0x38 + 0x0c/0x0238)
// and UniXNU-sheng/package/KeyboardCover.cpp.
#define OPD2515_REL_TRACKPAD_DESC \
    0x05, 0x01,             /* Usage Page (Generic Desktop) */ \
    0x09, 0x02,             /* Usage (Mouse) */ \
    0xa1, 0x01,             /* Collection (Application) */ \
    0x85, opd2515_touch::kTrackpadReportId,/*   Report ID (5) */ \
    0x09, 0x01,             /*   Usage (Pointer) */ \
    0xa1, 0x00,             /*   Collection (Physical) */ \
    0x05, 0x09,             /*     Usage Page (Button) */ \
    0x19, 0x01,             /*     Usage Minimum (Button 1) */ \
    0x29, 0x03,             /*     Usage Maximum (Button 3) */ \
    0x15, 0x00,             /*     Logical Minimum (0) */ \
    0x25, 0x01,             /*     Logical Maximum (1) */ \
    0x75, 0x01,             /*     Report Size (1) */ \
    0x95, 0x03,             /*     Report Count (3) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0x75, 0x05,             /*     Report Size (5) */ \
    0x95, 0x01,             /*     Report Count (1) */ \
    0x81, 0x03,             /*     Input (Const, Var, Abs) */ \
    0x05, 0x01,             /*     Usage Page (Generic Desktop) */ \
    0x09, 0x30,             /*     Usage (X) */ \
    0x09, 0x31,             /*     Usage (Y) */ \
    0x16, 0x01, 0x80,       /*     Logical Minimum (-32767) */ \
    0x26, 0xff, 0x7f,       /*     Logical Maximum (32767) */ \
    0x75, 0x10,             /*     Report Size (16) */ \
    0x95, 0x02,             /*     Report Count (2) */ \
    0x81, 0x06,             /*     Input (Data, Var, Rel) */ \
    0x05, 0x01,             /*     Usage Page (Generic Desktop) */ \
    0x09, 0x38,             /*     Usage (Wheel - Vertical) */ \
    0x15, 0x81,             /*     Logical Minimum (-127) */ \
    0x25, 0x7f,             /*     Logical Maximum (127) */ \
    0x75, 0x08,             /*     Report Size (8) */ \
    0x95, 0x01,             /*     Report Count (1) */ \
    0x81, 0x06,             /*     Input (Data, Var, Rel) */ \
    0x05, 0x0c,             /*     Usage Page (Consumer) */ \
    0x0a, 0x38, 0x02,       /*     Usage (AC Pan - Horizontal) */ \
    0x81, 0x06,             /*     Input (Data, Var, Rel) */ \
    0xc0,                   /*   End Collection (Physical) */ \
    0xc0,                   /* End Collection (Application) */

enum GestureKeyAction : uint8_t {
    kGestKeyNone           = 0,
    kGestKeyMissionControl = 1,  // Ctrl + Up
    kGestKeyAppExpose      = 2,  // Ctrl + Down
    kGestKeySpaceLeft      = 3,  // Ctrl + Left
    kGestKeySpaceRight     = 4,  // Ctrl + Right
    kGestKeyDockToggle     = 5,  // Cmd + Opt + D
    kGestKeyToggleMode     = 6,  // Hot-switch kModeTouch <-> kModeTrackpad
    kGestKeyLookup         = 7,  // Ctrl + Cmd + D (3-finger tap Look Up)
    kGestKeyZoomIn         = 8,  // Cmd + = (2-finger pinch spread)
    kGestKeyZoomOut        = 9,  // Cmd + - (2-finger pinch contract)
    kGestKeyNavBack        = 10, // Cmd + [ (2-finger swipe navigate back)
    kGestKeyNavForward     = 11, // Cmd + ] (2-finger swipe navigate forward)
    kGestKeyNotifCenter    = 12, // Right-edge 2-finger swipe -> Notification Center
    kGestKeyShowDesktop    = 13, // 4~5 finger spread -> Show Desktop (CoreDock / F11)
    kGestKeyLaunchpad      = 14, // 4~5 finger pinch -> Apps / Launchpad (CoreDock)
    kGestKeySmartZoom      = 15, // 2-finger double-tap -> Smart Zoom toggle (Cmd+=/Cmd+0)
    kGestKeyToggleKeyboard = 16, // 5-finger brief tap -> Toggle OPD2515 Virtual Keyboard
    kGestKeyLockScreen     = 17, // Physical Power button -> OPDUnlock Path 2B (SACSwitchToLoginWindow / LockScreen)
    // Stage 2 (P1): Stock iPadOS 27 Direct-Touch System & Editing Gestures
    kGestKeyControlCenter  = 18, // Top-right edge swipe down -> Open OPDTouchControl Liquid Glass Control Center
    kGestKeySwitchAppNext  = 19, // Bottom Home Bar horizontal right swipe -> Next App / Space
    kGestKeySwitchAppPrev  = 20, // Bottom Home Bar horizontal left swipe -> Previous App / Space
    kGestKeyScreenshot     = 21, // Bottom corner diagonal swipe -> Screenshot (Shift+Cmd+4)
    kGestKeyUndo           = 22, // 3-finger direct-touch swipe left -> Undo (Cmd+Z)
    kGestKeyRedo           = 23, // 3-finger direct-touch swipe right -> Redo (Shift+Cmd+Z)
    kGestKeyCopy           = 24, // 3-finger direct-touch pinch -> Copy (Cmd+C)
    kGestKeyPaste          = 25, // 3-finger direct-touch spread -> Paste (Cmd+V)
};

struct GestureOutput {
    bool    emitTrackpad;
    uint8_t buttons;      // bit0=left, bit1=right, bit2=middle
    int16_t relX;
    int16_t relY;
    int8_t  scrollV;      // Wheel (+up, -down)
    int8_t  scrollH;      // AC Pan
    bool    suppressDirectTouch; // true when system gesture / 4f toggle / edge palm claims touch in kModeTouch
    bool    cancelDirectTouch;   // true on claim edge -> emit HID Confidence=0 cancel to WindowServer
    uint32_t edgeDropMask;       // bitmask of HID slots isolated as L/R bezel grip contacts (per-contact!)
    GestureKeyAction keyAction;
};

struct GestureConfig {
    uint32_t pauseGapMs;          // 60 ms lift/re-land reset rule (UniXNU-sheng Wn8030)
    int32_t  jitterDeadbandPx;    // 6 px micro-tremor suppression before motion unlocks
    int32_t  tapMaxMovePx;        // 28 px max travel for 1-finger tap
    uint32_t tapMaxDurMs;         // 240 ms max duration for 1-finger tap
    uint32_t dblTapGapMs;         // 280 ms max gap for double-tap-and-drag
    int32_t  twoTapMaxMovePx;     // 40 px max travel for 2-finger right-click / smart-zoom tap
    uint32_t twoTapMaxDurMs;      // 280 ms max duration for 2-finger tap
    int32_t  scrollStepPx;        // 22 px per wheel step (Q8 smooth accumulator)
    int32_t  threeSwipeThreshPx;  // 150 px swipe threshold for 3/4-finger MissionControl/Spaces
    uint32_t fourDblTapGapMs;     // 520 ms max gap for 4-finger double-tap mode toggle
    int32_t  edgeMarginPx;        // 18 px (~1.3 mm) L/R bezel palm rejection margin
    int32_t  bottomEdgePx;        // 48 px bottom edge band for Dock swipe-up
    int32_t  gainNum;             // 14/16 (~0.875x) base relative cursor scale
    int32_t  gainDen;             // 16
    bool     naturalScroll;       // true = macOS natural direction
    bool     enableThreeFinger;   // true = master enable for 3-finger trackpad swipes
    bool     enableEdgeFilter;    // true = L/R edge palm rejection
    bool     enableTapToClick;        // Clicking
    bool     enableTwoFingerRightClick;// TrackpadRightClick
    bool     enableTapDrag;           // Dragging (double-tap-and-hold)
    bool     enableInertiaScroll;     // TrackpadMomentumScroll
    bool     enableThreeFingerVert;   // TrackpadThreeFingerVertSwipeGesture
    bool     enableThreeFingerHoriz;  // TrackpadThreeFingerHorizSwipeGesture
    bool     enableFourFingerToggle;  // 4-finger mode hot-switch enable
    // Items 1–11 macOS Trackpad & Accessibility full parity:
    bool     enableThreeFingerDrag;   // Item 1: TrackpadThreeFingerDrag (auto-delegates swipes to 4f)
    bool     enableThreeFingerLookup; // Item 2: TrackpadThreeFingerTapGesture (Ctrl+Cmd+D)
    bool     enableTwoFingerPinch;    // Item 3: TrackpadPinch (Cmd+=/Cmd+-)
    bool     enableDragLock;          // Item 4: DragLock (~420ms grace release on tap-drag)
    uint8_t  cornerSecondaryClick;    // Item 5: TrackpadCornerSecondaryClick (0=off, 1=BL, 2=BR)
    bool     enableSwipeNav;          // Item 6: AppleEnableSwipeNavigateWithScrolls (Cmd+[/])
    bool     enableFourFingerVert;    // Item 7: TrackpadFourFingerVertSwipeGesture
    bool     enableFourFingerHoriz;   // Item 7: TrackpadFourFingerHorizSwipeGesture
    bool     enableRightEdgeNotif;    // Item 8: TrackpadTwoFingerFromRightEdgeSwipeGesture
    bool     enableShowDesktopPinch;  // Item 9: TrackpadFiveFingerPinchGesture / FourFingerPinch
    bool     enableSmartZoom;         // Item 10: TrackpadTwoFingerDoubleTapGesture
    bool     fourFingerSingleTapToggle;// Item 11: false=4f double-tap, true=4f single-tap
    // Phase R2: 4-way Display Rotation & IMU Orientation state (Report ID 6 buf[13])
    uint8_t  displayRotation;         // 0=0°, 1=90°, 2=180°, 3=270° (macOS CGDisplayRotation)
    bool     autoRotateEnable;        // true = follow IMU when unlocked
    bool     rotationLocked;          // true = lock current orientation
    bool     directTouchKernelRotate; // false (default, R0 proven: WindowServer rotates kDevTouch natively)
    bool     dynamicVolumeKeys;       // true = swap Vol+/Vol- on 180°/270° (iPadOS style)
    uint8_t  imuOrient;               // 0..3 (kernel -> userland telemetry)
    bool     imuValid;                // true if kernel IMU has a valid orientation
    // Stage 2 (P1): Stock iPadOS 27 Direct-Touch System & Editing Gestures
    bool     enableDirectSystemGestures; // Home Bar, Top-Right Control Center, Top-Left Notif, Corner Screenshot
    bool     enableDirectEditGestures;   // 3-finger Undo/Redo/Copy/Paste in Direct Touch
};

inline GestureConfig defaultGestureConfig() {
    GestureConfig c = {};
    c.pauseGapMs         = 60u;
    c.jitterDeadbandPx   = 6;
    c.tapMaxMovePx       = 28;
    c.tapMaxDurMs        = 240u;
    c.dblTapGapMs        = 280u;
    c.twoTapMaxMovePx    = 40;
    c.twoTapMaxDurMs     = 280u;
    c.scrollStepPx       = 22;
    c.threeSwipeThreshPx = 150;
    c.fourDblTapGapMs    = 520u;
    c.edgeMarginPx       = 18;
    c.bottomEdgePx       = 48;
    c.gainNum            = 14;
    c.gainDen            = 16;
    c.naturalScroll             = true;
    c.enableThreeFinger         = true;
    c.enableEdgeFilter          = true;
    c.enableTapToClick          = true;
    c.enableTwoFingerRightClick = true;
    c.enableTapDrag             = true;
    c.enableInertiaScroll       = true;
    c.enableThreeFingerVert     = true;
    c.enableThreeFingerHoriz    = true;
    c.enableFourFingerToggle    = true;
    c.enableThreeFingerDrag     = false;
    c.enableThreeFingerLookup   = true;
    c.enableTwoFingerPinch      = true;
    c.enableDragLock            = false;
    c.cornerSecondaryClick      = 0u;
    c.enableSwipeNav            = true;
    c.enableFourFingerVert      = true;
    c.enableFourFingerHoriz     = true;
    c.enableRightEdgeNotif      = true;
    c.enableShowDesktopPinch    = true;
    c.enableSmartZoom           = true;
    c.fourFingerSingleTapToggle = false;
    c.displayRotation           = 0u;
    c.autoRotateEnable          = true;
    c.rotationLocked            = false;
    c.directTouchKernelRotate   = false;
    c.dynamicVolumeKeys         = true;
    c.imuOrient                 = 0u;
    c.imuValid                  = false;
    c.enableDirectSystemGestures = true;
    c.enableDirectEditGestures   = true;
    return c;
}

// Pure-integer 4-way equidistant logical coordinate transform (R0 hardware-verified on Boot #126):
//   0°:   max=(1679, 2519), lx = px,          ly = py
//   90°:  max=(2519, 1679), lx = 2519 - py,   ly = px
//   180°: max=(1679, 2519), lx = 1679 - px,   ly = 2519 - py
//   270°: max=(2519, 1679), lx = py,          ly = 1679 - px
inline void logicalBoundsForRotation(uint8_t rot, int32_t &maxX, int32_t &maxY) {
    if ((rot & 1u) != 0u) {
        maxX = kPanelMaxY;
        maxY = kPanelMaxX;
    } else {
        maxX = kPanelMaxX;
        maxY = kPanelMaxY;
    }
}

inline void physToLogicalPx(int32_t px, int32_t py, uint8_t rot, int32_t &lx, int32_t &ly) {
    if (px < 0) px = 0; else if (px > kPanelMaxX) px = kPanelMaxX;
    if (py < 0) py = 0; else if (py > kPanelMaxY) py = kPanelMaxY;
    switch (rot & 3u) {
        case 1u: // 90°
            lx = kPanelMaxY - py;
            ly = px;
            break;
        case 2u: // 180°
            lx = kPanelMaxX - px;
            ly = kPanelMaxY - py;
            break;
        case 3u: // 270°
            lx = py;
            ly = kPanelMaxX - px;
            break;
        default: // 0°
            lx = px;
            ly = py;
            break;
    }
}

inline void logicalToPhysPx(int32_t lx, int32_t ly, uint8_t rot, int32_t &px, int32_t &py) {
    int32_t maxX = kPanelMaxX, maxY = kPanelMaxY;
    logicalBoundsForRotation(rot, maxX, maxY);
    if (lx < 0) lx = 0; else if (lx > maxX) lx = maxX;
    if (ly < 0) ly = 0; else if (ly > maxY) ly = maxY;
    switch (rot & 3u) {
        case 1u: // 90°: px = ly, py = 2519 - lx
            px = ly;
            py = kPanelMaxY - lx;
            break;
        case 2u: // 180°: px = 1679 - lx, py = 2519 - ly
            px = kPanelMaxX - lx;
            py = kPanelMaxY - ly;
            break;
        case 3u: // 270°: px = 1679 - ly, py = lx
            px = kPanelMaxX - ly;
            py = lx;
            break;
        default: // 0°
            px = lx;
            py = ly;
            break;
    }
}

inline uint8_t computeCtrlChecksum(const uint8_t buf[kTouchCtrlReportLen]) {
    uint8_t x = 0xA5u;
    for (uint32_t i = 0; i < kTouchCtrlReportLen - 1u; ++i) x ^= buf[i];
    return x;
}

#ifndef KERNEL
// Convert macOS `com.apple.trackpad.scaling` (0.0 .. 3.0, default ~0.6875) to Q4 gain [6..40] (0.375x .. 2.5x).
inline uint8_t macosTrackingScaleToGainQ4(double scaling) {
    if (scaling < 0.0) scaling = 0.0;
    if (scaling > 3.0) scaling = 3.0;
    int32_t q4 = static_cast<int32_t>(7.0 + scaling * 9.5 + 0.5);
    if (q4 < 6) q4 = 6;
    if (q4 > 40) q4 = 40;
    return static_cast<uint8_t>(q4);
}

inline double gainQ4ToMacosTrackingScale(uint8_t gainQ4) {
    double s = (static_cast<double>(gainQ4) - 7.0) / 9.5;
    if (s < 0.0) s = 0.0;
    if (s > 3.0) s = 3.0;
    return s;
}

// Convert macOS `com.apple.trackpad.scrolling` (0.0 .. 1.0, default ~0.3125) to scrollStepPx [10..34].
inline uint8_t macosScrollScaleToStepPx(double scrolling) {
    if (scrolling < 0.0) scrolling = 0.0;
    if (scrolling > 1.0) scrolling = 1.0;
    int32_t step = static_cast<int32_t>(32.0 - scrolling * 22.0 + 0.5);
    if (step < 10) step = 10;
    if (step > 36) step = 36;
    return static_cast<uint8_t>(step);
}

inline double scrollStepPxToMacosScrollScale(uint8_t stepPx) {
    double s = (32.0 - static_cast<double>(stepPx)) / 22.0;
    if (s < 0.0) s = 0.0;
    if (s > 1.0) s = 1.0;
    return s;
}
#endif

inline uint8_t encodeGainQ4(const GestureConfig &c) {
    int32_t den = c.gainDen > 0 ? c.gainDen : 16;
    int32_t q4 = (c.gainNum * 16 + den / 2) / den;
    if (q4 < 6) q4 = 6;
    if (q4 > 40) q4 = 40;
    return static_cast<uint8_t>(q4);
}

inline void encodeTouchControlReport(
    uint32_t mode,
    uint32_t modeSeq,
    const GestureConfig &cfg,
    uint8_t applyMask,
    uint8_t out[kTouchCtrlReportLen]
) {
    memset(out, 0, kTouchCtrlReportLen);
    out[0] = kTouchCtrlReportId;
    out[1] = kTouchCtrlVersion;
    out[2] = static_cast<uint8_t>(mode & 0xffu);

    uint8_t fl = 0;
    if (cfg.naturalScroll)             fl |= kCtrlFlagNaturalScroll;
    if (cfg.enableTapToClick)          fl |= kCtrlFlagTapToClick;
    if (cfg.enableTwoFingerRightClick) fl |= kCtrlFlagTwoFingerRClick;
    if (cfg.enableTapDrag)             fl |= kCtrlFlagTapDrag;
    if (cfg.enableInertiaScroll)       fl |= kCtrlFlagInertiaScroll;
    if (cfg.enableThreeFingerVert)     fl |= kCtrlFlagThreeFingerVert;
    if (cfg.enableThreeFingerHoriz)    fl |= kCtrlFlagThreeFingerHoriz;
    if (cfg.enableFourFingerToggle)    fl |= kCtrlFlagFourFingerToggle;
    out[3] = fl;

    uint8_t fh = 0;
    if (cfg.enableEdgeFilter)        fh |= kCtrlFlagHiEdgeFilter;
    if (cfg.enableThreeFinger)       fh |= kCtrlFlagHiThreeFingerAll;
    if (cfg.enableThreeFingerDrag)   fh |= kCtrlFlagHiThreeFingerDrag;
    if (cfg.enableThreeFingerLookup) fh |= kCtrlFlagHiThreeFingerLook;
    if (cfg.enableTwoFingerPinch)    fh |= kCtrlFlagHiTwoFingerPinch;
    if (cfg.enableDragLock)          fh |= kCtrlFlagHiDragLock;
    if (cfg.enableSwipeNav)          fh |= kCtrlFlagHiSwipeNav;
    if (cfg.enableFourFingerVert)    fh |= kCtrlFlagHiFourFingerVert;
    out[4] = fh;

    out[5] = encodeGainQ4(cfg);
    int32_t sp = cfg.scrollStepPx;
    if (sp < 8) sp = 8;
    if (sp > 48) sp = 48;
    out[6] = static_cast<uint8_t>(sp);

    int32_t em = cfg.edgeMarginPx;
    if (em < 0) em = 0;
    if (em > 64) em = 64;
    out[7] = static_cast<uint8_t>(em);

    out[8]  = static_cast<uint8_t>(modeSeq & 0xffu);
    out[9]  = static_cast<uint8_t>((modeSeq >> 8) & 0xffu);
    out[10] = static_cast<uint8_t>((modeSeq >> 16) & 0xffu);
    out[11] = static_cast<uint8_t>((modeSeq >> 24) & 0xffu);

    uint8_t fe = 0;
    if (cfg.enableFourFingerHoriz)     fe |= kCtrlFlagExtFourFingerHoriz;
    if (cfg.enableRightEdgeNotif)      fe |= kCtrlFlagExtRightEdgeNotif;
    if (cfg.enableShowDesktopPinch)    fe |= kCtrlFlagExtShowDesktopPinch;
    if (cfg.enableSmartZoom)           fe |= kCtrlFlagExtSmartZoom;
    if (cfg.fourFingerSingleTapToggle) fe |= kCtrlFlagExtFourSingleTap;
    uint8_t corner = cfg.cornerSecondaryClick <= 2u ? cfg.cornerSecondaryClick : 0u;
    fe |= static_cast<uint8_t>(corner << kCtrlFlagExtCornerShift);
    if (cfg.dynamicVolumeKeys)         fe |= kCtrlFlagExtDynamicVol;
    out[12] = fe;

    uint8_t rf = static_cast<uint8_t>(cfg.displayRotation & kCtrlRotMask);
    if (cfg.autoRotateEnable)        rf |= kCtrlRotAutoRotate;
    if (cfg.rotationLocked)          rf |= kCtrlRotLocked;
    if (cfg.directTouchKernelRotate) rf |= kCtrlRotDirectKern;
    rf |= static_cast<uint8_t>((cfg.imuOrient & 0x03u) << kCtrlRotImuShift);
    if (cfg.imuValid)                rf |= kCtrlRotImuValid;
    out[13] = rf;
    out[14] = applyMask;
    out[15] = computeCtrlChecksum(out);
}

struct TouchControlDecoded {
    uint8_t  applyMask;
    uint32_t mode;
    uint32_t modeSeq;
    GestureConfig cfg;
};

// Decode & validate a 16-byte TouchControlPacket (Report ID 6, accepts v1 or v2).
inline bool decodeTouchControlReport(
    const uint8_t in[kTouchCtrlReportLen],
    const GestureConfig &baseCfg,
    TouchControlDecoded &out
) {
    if (!in) return false;
    if (in[0] != kTouchCtrlReportId) return false;
    if (in[1] != 1u && in[1] != kTouchCtrlVersion) return false;
    if (computeCtrlChecksum(in) != in[15]) return false;

    out.applyMask = in[14];
    out.mode      = in[2];
    if ((out.applyMask & kCtrlApplyMode) != 0u && (out.mode < 1u || out.mode > 4u)) {
        return false;
    }
    out.modeSeq = static_cast<uint32_t>(in[8]) |
                  (static_cast<uint32_t>(in[9]) << 8) |
                  (static_cast<uint32_t>(in[10]) << 16) |
                  (static_cast<uint32_t>(in[11]) << 24);

    out.cfg = baseCfg;
    if ((out.applyMask & kCtrlApplyConfig) != 0u) {
        const uint8_t fl = in[3];
        const uint8_t fh = in[4];
        out.cfg.naturalScroll             = (fl & kCtrlFlagNaturalScroll) != 0u;
        out.cfg.enableTapToClick          = (fl & kCtrlFlagTapToClick) != 0u;
        out.cfg.enableTwoFingerRightClick = (fl & kCtrlFlagTwoFingerRClick) != 0u;
        out.cfg.enableTapDrag             = (fl & kCtrlFlagTapDrag) != 0u;
        out.cfg.enableInertiaScroll       = (fl & kCtrlFlagInertiaScroll) != 0u;
        out.cfg.enableThreeFingerVert     = (fl & kCtrlFlagThreeFingerVert) != 0u;
        out.cfg.enableThreeFingerHoriz    = (fl & kCtrlFlagThreeFingerHoriz) != 0u;
        out.cfg.enableFourFingerToggle    = (fl & kCtrlFlagFourFingerToggle) != 0u;
        out.cfg.enableEdgeFilter          = (fh & kCtrlFlagHiEdgeFilter) != 0u;
        out.cfg.enableThreeFinger         = (fh & kCtrlFlagHiThreeFingerAll) != 0u;

        if (in[1] >= 2u) {
            const uint8_t fe = in[12];
            out.cfg.enableThreeFingerDrag     = (fh & kCtrlFlagHiThreeFingerDrag) != 0u;
            out.cfg.enableThreeFingerLookup   = (fh & kCtrlFlagHiThreeFingerLook) != 0u;
            out.cfg.enableTwoFingerPinch      = (fh & kCtrlFlagHiTwoFingerPinch) != 0u;
            out.cfg.enableDragLock            = (fh & kCtrlFlagHiDragLock) != 0u;
            out.cfg.enableSwipeNav            = (fh & kCtrlFlagHiSwipeNav) != 0u;
            out.cfg.enableFourFingerVert      = (fh & kCtrlFlagHiFourFingerVert) != 0u;
            out.cfg.enableFourFingerHoriz     = (fe & kCtrlFlagExtFourFingerHoriz) != 0u;
            out.cfg.enableRightEdgeNotif      = (fe & kCtrlFlagExtRightEdgeNotif) != 0u;
            out.cfg.enableShowDesktopPinch    = (fe & kCtrlFlagExtShowDesktopPinch) != 0u;
            out.cfg.enableSmartZoom           = (fe & kCtrlFlagExtSmartZoom) != 0u;
            out.cfg.fourFingerSingleTapToggle = (fe & kCtrlFlagExtFourSingleTap) != 0u;
            uint8_t corner = static_cast<uint8_t>((fe & kCtrlFlagExtCornerMask) >> kCtrlFlagExtCornerShift);
            out.cfg.cornerSecondaryClick      = (corner <= 2u) ? corner : 0u;
            if ((out.applyMask & kCtrlApplyRotation) != 0u) {
                out.cfg.dynamicVolumeKeys = (fe & kCtrlFlagExtDynamicVol) != 0u;
            }
        }

        uint8_t q4 = in[5];
        if (q4 < 6u) q4 = 6u;
        if (q4 > 40u) q4 = 40u;
        out.cfg.gainNum = static_cast<int32_t>(q4);
        out.cfg.gainDen = 16;

        uint8_t sp = in[6];
        if (sp < 8u) sp = 8u;
        if (sp > 48u) sp = 48u;
        out.cfg.scrollStepPx = static_cast<int32_t>(sp);

        uint8_t em = in[7];
        if (em > 64u) em = 64u;
        out.cfg.edgeMarginPx = static_cast<int32_t>(em);
    }
    if ((out.applyMask & kCtrlApplyRotation) != 0u && in[1] >= 2u) {
        const uint8_t rf = in[13];
        out.cfg.displayRotation         = static_cast<uint8_t>(rf & kCtrlRotMask);
        out.cfg.autoRotateEnable        = (rf & kCtrlRotAutoRotate) != 0u;
        out.cfg.rotationLocked          = (rf & kCtrlRotLocked) != 0u;
        out.cfg.directTouchKernelRotate = (rf & kCtrlRotDirectKern) != 0u;
        out.cfg.dynamicVolumeKeys       = (in[12] & kCtrlFlagExtDynamicVol) != 0u;
        out.cfg.imuOrient               = static_cast<uint8_t>((rf & kCtrlRotImuMask) >> kCtrlRotImuShift);
        out.cfg.imuValid                = (rf & kCtrlRotImuValid) != 0u;
    }
    return true;
}

struct GestureStats {
    uint32_t frames;
    uint32_t relReports;
    uint32_t taps;
    uint32_t rclicks;
    uint32_t drags;
    uint32_t scrollSteps;
    uint32_t inertiaTicks;
    uint32_t threeSwipes;
    uint32_t dockSwipes;
    uint32_t modeToggles;
    uint32_t edgeDrops;
    uint32_t pauseResets;
    uint32_t threeDrags;
    uint32_t lookups;
    uint32_t pinchSteps;
    uint32_t navSwipes;
    uint32_t fourSwipes;
    uint32_t notifSwipes;
    uint32_t fivePinches;
    uint32_t smartZooms;
    uint32_t directSystemGestures;
    uint32_t directEditGestures;
    uint32_t directCancels;
};

struct TouchGestureEngine {
    GestureConfig cfg;
    GestureStats  stats;

    // Frame tracking & 60 ms pause-gap detector
    uint32_t lastMs;
    uint8_t  prevFingers;
    uint8_t  prevIds[kMaxContacts];
    int32_t  prevCx;
    int32_t  prevCy;

    // Gesture epoch tracking (from 0 -> N fingers until back to 0)
    uint8_t  peakFingers;
    uint32_t downMs;
    int32_t  startCx;
    int32_t  startCy;
    int32_t  maxTravel;
    bool     motionUnlocked;
    bool     gestureFired;
    bool     startedAtBottom;
    bool     startedAtRightEdge;
    bool     edgeRejected;
    uint32_t prevRawMask;
    uint32_t edgeRejectedMask;
    int32_t  edgeStartLx[kMaxContacts];
    int32_t  edgeStartLy[kMaxContacts];
    bool     liftLocked;
    uint32_t liftLockUntilMs;
    int32_t  prevSlotLx[kMaxContacts];
    int32_t  prevSlotLy[kMaxContacts];

    // Relative cursor & scroll sub-pixel accumulators (Q8 = *256)
    int32_t  accMoveX;
    int32_t  accMoveY;
    int32_t  accScrollX;
    int32_t  accScrollY;

    // 2D speed-adaptive sliding-anchor pointer stabilizer (Q8 logical px)
    bool     tpAnchorValid;
    int32_t  tpAnchorXQ8;
    int32_t  tpAnchorYQ8;
    int32_t  tpSpeedQ8;
    uint8_t  tpStillFrames;

    // Inertia scroll velocity (Q8 px per 8.33 ms frame) + 4-frame weighted history
    int32_t  velScrollX;
    int32_t  velScrollY;
    int32_t  velHistX[4];
    int32_t  velHistY[4];
    uint8_t  velHistCount;
    uint32_t lastInertiaMs;

    // Stage 2 (P1): Direct-Touch iPadOS 27 edge & 3-finger editing arbiter
    uint8_t  directEdgeZone;     // 0=none, 1=bottomHome, 2=topRightCC, 3=topLeftNotif, 4=cornerBL, 5=cornerBR
    bool     directEdgeClaimed;
    bool     directEdgeFired;
    int32_t  directEdgeStartX;
    int32_t  directEdgeStartY;
    uint32_t directEdgeStartMs;
    uint32_t directHomePauseMs;  // continuous ms with low velocity while pulling Home Bar up
    bool     directThreeActive;
    bool     directThreeFired;
    int32_t  directThreeStartCx;
    int32_t  directThreeStartCy;
    int32_t  directThreeStartSpread;
    bool     directTouchSuppressedPrev;

    // Click / tap-and-drag / Drag Lock / pending pulse state
    uint8_t  heldButtons;
    bool     tapDragging;
    bool     dragLockPending;
    uint32_t dragLockExpireMs;
    uint32_t lastTapUpMs;
    int32_t  lastTapUpX;
    int32_t  lastTapUpY;
    uint8_t  pulseButton;     // non-zero while emitting timed click pulse
    uint32_t pulseReleaseMs;

    // 2-finger pinch zoom & Smart Zoom double-tap trackers
    int32_t  twoStartSpan;
    int32_t  twoPinchAnchorSpan;
    bool     twoPinchActive;
    uint32_t lastTwoTapUpMs;
    int32_t  lastTwoTapUpX;
    int32_t  lastTwoTapUpY;

    // 4/5-finger mode toggle, 4-finger swipe & 4~5-finger spread/pinch tracker
    bool     fourActive;
    bool     fourFired;
    uint8_t  fourPeakFingers;
    uint32_t fourStartMs;
    int32_t  fourStartCx;
    int32_t  fourStartCy;
    int32_t  fourStartSpread;
    int32_t  fourMaxTravel;
    uint32_t lastFourTapUpMs;

    // 3-finger swipe / drag / lookup tracker (trackpad mode only)
    bool     threeActive;
    bool     threeDragging;
    uint32_t threeStartMs;
    int32_t  threeStartCx;
    int32_t  threeStartCy;
    int32_t  threeMaxTravel;
    bool     threeFired;
};

inline void initGestureEngine(TouchGestureEngine &g) {
    memset(&g, 0, sizeof(g));
    g.cfg = defaultGestureConfig();
}

inline void resetGestureSession(TouchGestureEngine &g) {
    g.prevFingers = 0;
    g.peakFingers = 0;
    g.motionUnlocked = false;
    g.gestureFired = false;
    g.startedAtBottom = false;
    g.startedAtRightEdge = false;
    g.edgeRejected = false;
    g.prevRawMask = 0u;
    g.edgeRejectedMask = 0u;
    g.liftLocked = false;
    g.liftLockUntilMs = 0u;
    memset(g.edgeStartLx, 0, sizeof(g.edgeStartLx));
    memset(g.edgeStartLy, 0, sizeof(g.edgeStartLy));
    memset(g.prevSlotLx, 0, sizeof(g.prevSlotLx));
    memset(g.prevSlotLy, 0, sizeof(g.prevSlotLy));
    g.accMoveX = g.accMoveY = 0;
    g.accScrollX = g.accScrollY = 0;
    g.tpAnchorValid = false;
    g.tpAnchorXQ8 = g.tpAnchorYQ8 = 0;
    g.tpSpeedQ8 = 0;
    g.tpStillFrames = 0u;
    g.velScrollX = g.velScrollY = 0;
    g.velHistCount = 0;
    memset(g.velHistX, 0, sizeof(g.velHistX));
    memset(g.velHistY, 0, sizeof(g.velHistY));
    g.directEdgeZone = 0;
    g.directEdgeClaimed = false;
    g.directEdgeFired = false;
    g.directHomePauseMs = 0;
    g.directThreeActive = false;
    g.directThreeFired = false;
    g.directTouchSuppressedPrev = false;
    g.heldButtons = 0;
    g.tapDragging = false;
    g.dragLockPending = false;
    g.pulseButton = 0;
    g.twoPinchActive = false;
    g.threeActive = false;
    g.threeDragging = false;
    g.threeFired = false;
    g.fourActive = false;
    g.fourFired = false;
    g.fourPeakFingers = 0;
}

inline int32_t iabs32(int32_t v) { return v < 0 ? -v : v; }

inline int16_t clampI16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32767) return -32767;
    return static_cast<int16_t>(v);
}

inline int8_t clampI8(int32_t v) {
    if (v > 127) return 127;
    if (v < -127) return -127;
    return static_cast<int8_t>(v);
}

inline void encodeTrackpadReport(uint8_t buttons, int16_t dx, int16_t dy, int8_t scrollV, int8_t scrollH, uint8_t out[kTrackpadReportLen]) {
    out[0] = kTrackpadReportId;
    out[1] = static_cast<uint8_t>(buttons & 0x07u);
    out[2] = static_cast<uint8_t>(static_cast<uint16_t>(dx) & 0xffu);
    out[3] = static_cast<uint8_t>((static_cast<uint16_t>(dx) >> 8) & 0xffu);
    out[4] = static_cast<uint8_t>(static_cast<uint16_t>(dy) & 0xffu);
    out[5] = static_cast<uint8_t>((static_cast<uint16_t>(dy) >> 8) & 0xffu);
    out[6] = static_cast<uint8_t>(scrollV);
    out[7] = static_cast<uint8_t>(scrollH);
}

inline bool gestureNeedsTick(const TouchGestureEngine &g) {
    return g.pulseButton != 0u || g.dragLockPending ||
           iabs32(g.velScrollX) >= 32 || iabs32(g.velScrollY) >= 32;
}

// Compute sorted contact IDs and centroid across up to kMaxContacts fingers.
inline void computeCentroid(uint32_t count, const int32_t *xs, const int32_t *ys, const int32_t *ids,
                            uint8_t sortedIds[kMaxContacts], int32_t &cx, int32_t &cy) {
    memset(sortedIds, 0, kMaxContacts);
    cx = 0; cy = 0;
    if (count == 0) return;
    if (count > kMaxContacts) count = kMaxContacts;
    int64_t sx = 0, sy = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t id = static_cast<uint8_t>((ids ? ids[i] : static_cast<int32_t>(i)) & 0xff);
        uint32_t at = i;
        while (at > 0 && sortedIds[at - 1] > id) {
            sortedIds[at] = sortedIds[at - 1];
            --at;
        }
        sortedIds[at] = id;
        sx += xs ? xs[i] : 0;
        sy += ys ? ys[i] : 0;
    }
    cx = static_cast<int32_t>(sx / static_cast<int64_t>(count));
    cy = static_cast<int32_t>(sy / static_cast<int64_t>(count));
}

// Mean Manhattan radial spread around centroid (pure integer, zero FP).
inline int32_t computeSpread(uint32_t count, const int32_t *xs, const int32_t *ys, int32_t cx, int32_t cy) {
    if (count < 2u || !xs || !ys) return 0;
    if (count > kMaxContacts) count = kMaxContacts;
    int64_t sum = 0;
    for (uint32_t i = 0; i < count; ++i) {
        sum += iabs32(xs[i] - cx) + iabs32(ys[i] - cy);
    }
    return static_cast<int32_t>(sum / static_cast<int64_t>(count));
}

// Adaptive pointer acceleration in Q8: slow precise movements keep base gain,
// brisk finger swipes scale smoothly up to ~2.4x so one swipe crosses the 8.8" screen.
inline int32_t applyPointerGainQ8(int32_t deltaPx, int32_t speedPx, int32_t gainNum, int32_t gainDen) {
    if (gainDen <= 0) gainDen = 16;
    int32_t multQ8 = (gainNum * 256) / gainDen;
    if (speedPx > 8) {
        int32_t boost = (speedPx - 8) * 14;
        if (boost > 384) boost = 384;
        multQ8 += boost;
    }
    return deltaPx * multQ8;
}

inline void resetTrackpadAnchor(TouchGestureEngine &g) {
    g.tpAnchorValid = false;
    g.tpAnchorXQ8 = 0;
    g.tpAnchorYQ8 = 0;
    g.tpSpeedQ8 = 0;
    g.tpStillFrames = 0u;
}

// Pure-integer Q8 2D speed-adaptive sliding-anchor pointer stabilizer for Virtual Trackpad
// (both 1-finger pointing and 3-finger drag):
// - At rest, expands radial hysteresis up to 5.0 px (1280 Q8) to absorb residual sensor noise.
// - During smooth motion, shrinks radius linearly with velocity to 0 px for zero-lag tracking.
// - Deliberate single-frame moves >= 10 px bypass hysteresis immediately for crisp starts.
inline void stepTrackpadPointerMove(
    TouchGestureEngine &g,
    int32_t cx,
    int32_t cy,
    int32_t &outRelX,
    int32_t &outRelY
) {
    if (!g.tpAnchorValid) {
        g.tpAnchorValid = true;
        g.tpAnchorXQ8 = g.prevCx * 256;
        g.tpAnchorYQ8 = g.prevCy * 256;
        g.tpSpeedQ8 = 0;
        g.tpStillFrames = 0u;
    }
    const int32_t ex = cx * 256 - g.tpAnchorXQ8;
    const int32_t ey = cy * 256 - g.tpAnchorYQ8;
    const int32_t ax = iabs32(ex);
    const int32_t ay = iabs32(ey);
    const int32_t dist = (ax > ay) ? (ax + ay / 2) : (ay + ax / 2);

    // 2.5 px on stop -> 5.0 px after 10 still frames (~80 ms); shrinks to 0 px with velocity
    int32_t rad = 640 + static_cast<int32_t>(g.tpStillFrames) * 64;
    if (rad > 1280) rad = 1280;
    rad -= (g.tpSpeedQ8 * 3) / 4;
    if (dist >= 10 * 256) rad = 0;
    if (rad < 0) rad = 0;

    int32_t stepXQ8 = 0, stepYQ8 = 0;
    if (dist > rad) {
        const int32_t moveDist = dist - rad;
        stepXQ8 = static_cast<int32_t>((static_cast<int64_t>(ex) * moveDist) / dist);
        stepYQ8 = static_cast<int32_t>((static_cast<int64_t>(ey) * moveDist) / dist);
        g.tpAnchorXQ8 += stepXQ8;
        g.tpAnchorYQ8 += stepYQ8;
        g.tpSpeedQ8 = (g.tpSpeedQ8 * 3 + moveDist) / 4;
        g.tpStillFrames = 0u;
    } else {
        g.tpSpeedQ8 = (g.tpSpeedQ8 * 3) / 4;
        if (g.tpStillFrames < 16u) g.tpStillFrames++;
    }

    if (stepXQ8 != 0 || stepYQ8 != 0) {
        const int32_t spdPx = (iabs32(stepXQ8) + iabs32(stepYQ8)) / 256;
        const int32_t multQ8 = applyPointerGainQ8(1, spdPx, g.cfg.gainNum, g.cfg.gainDen);
        g.accMoveX += static_cast<int32_t>((static_cast<int64_t>(stepXQ8) * multQ8) / 256);
        g.accMoveY += static_cast<int32_t>((static_cast<int64_t>(stepYQ8) * multQ8) / 256);
        outRelX = g.accMoveX / 256;
        outRelY = g.accMoveY / 256;
        g.accMoveX -= outRelX * 256;
        g.accMoveY -= outRelY * 256;
    }
}

// Stage 1 (P0): Exact integer exponential decay matching iPadOS 27.0 UIScrollViewDecelerationRateNormal (0.998/ms).
// Computes vel * (0.998 ^ dtMs) in pure integer Q16 math (zero FP registers in kernel).
inline int32_t decayBy0998PowMs(int32_t vel, uint32_t dtMs) {
    if (vel == 0 || dtMs == 0u) return vel;
    if (dtMs > 250u) dtMs = 250u;
    // 0.998 in Q16 = 65405 / 65536; binary exponentiation takes <= 8 iterations
    uint32_t baseQ16 = 65405u;
    uint32_t multQ16 = 65536u;
    uint32_t e = dtMs;
    while (e > 0u) {
        if (e & 1u) multQ16 = static_cast<uint32_t>((static_cast<uint64_t>(multQ16) * baseQ16 + 32768ULL) >> 16);
        baseQ16 = static_cast<uint32_t>((static_cast<uint64_t>(baseQ16) * baseQ16 + 32768ULL) >> 16);
        e >>= 1u;
    }
    return static_cast<int32_t>((static_cast<int64_t>(vel) * static_cast<int64_t>(multQ16)) / 65536LL);
}

// Stage 1 (P0): 4-frame weighted velocity window (weights [4, 3, 2, 1] / 10) with
// lift-off slowdown protection (if the very latest sample drops <25% of previous sample,
// keep prior momentum so finger roll-off never halves launch velocity).
inline void pushScrollVelocitySample(TouchGestureEngine &g, int32_t svQ8, int32_t shQ8) {
    const int32_t magNew = iabs32(svQ8) + iabs32(shQ8);
    if (g.velHistCount > 0u) {
        const int32_t magPrev = iabs32(g.velHistY[0]) + iabs32(g.velHistX[0]);
        if (magPrev >= 512 && magNew * 4 < magPrev) {
            return; // ignore final lift-off deceleration frame
        }
    }
    g.velHistX[3] = g.velHistX[2]; g.velHistY[3] = g.velHistY[2];
    g.velHistX[2] = g.velHistX[1]; g.velHistY[2] = g.velHistY[1];
    g.velHistX[1] = g.velHistX[0]; g.velHistY[1] = g.velHistY[0];
    g.velHistX[0] = shQ8;          g.velHistY[0] = svQ8;
    if (g.velHistCount < 4u) g.velHistCount++;

    static constexpr int32_t kW[4] = { 4, 3, 2, 1 };
    int64_t wx = 0, wy = 0, wsum = 0;
    for (uint8_t i = 0; i < g.velHistCount; ++i) {
        wx += static_cast<int64_t>(g.velHistX[i]) * kW[i];
        wy += static_cast<int64_t>(g.velHistY[i]) * kW[i];
        wsum += kW[i];
    }
    if (wsum > 0) {
        g.velScrollX = static_cast<int32_t>(wx / wsum);
        g.velScrollY = static_cast<int32_t>(wy / wsum);
    }
}

// Stage 2 (P1): Stock iPadOS 27 Direct-Touch Edge & 3-Finger Editing Gesture Arbiter
// Calibrated against SpringBoard.framework SBHomeGestureSettings / SBCornerFingerPanGestureSettings:
//   - All coordinates are already normalized into 4-way logical screen space (0..logMaxX, 0..logMaxY).
//   - Non-edge 1/2-finger touches pass straight through at 0 ms latency.
//   - When an edge/3f system gesture claims the touch, sets out.suppressDirectTouch=true and
//     out.cancelDirectTouch=true so WindowServer cancels any in-flight AppKit/UIKit touch cleanly.
inline void processDirectSystemGestures(
    TouchGestureEngine &g,
    uint32_t count,
    const int32_t *pxs,
    const int32_t *pys,
    int32_t cx,
    int32_t cy,
    int32_t logMaxX,
    int32_t logMaxY,
    uint32_t nowMs,
    uint32_t dtMs,
    GestureOutput &out
) {
    if (g.fourActive || out.suppressDirectTouch) {
        g.directEdgeZone = 0;
        g.directEdgeClaimed = false;
        g.directEdgeFired = false;
        g.directHomePauseMs = 0;
        g.directThreeActive = false;
        g.directThreeFired = false;
        return;
    }

    // 1. 3-finger Direct-Touch Editing Gestures (Undo / Redo / Copy / Paste)
    if (g.cfg.enableDirectEditGestures) {
        if (count == 3u) {
            const int32_t spread = computeSpread(count, pxs, pys, cx, cy);
            if (!g.directThreeActive) {
                g.directThreeActive = true;
                g.directThreeFired = false;
                g.directThreeStartCx = cx;
                g.directThreeStartCy = cy;
                g.directThreeStartSpread = spread;
            } else if (!g.directThreeFired) {
                const int32_t dx = cx - g.directThreeStartCx;
                const int32_t dy = cy - g.directThreeStartCy;
                const int32_t adx = iabs32(dx);
                const int32_t ady = iabs32(dy);
                const int32_t tr = adx > ady ? adx : ady;
                const int32_t dSpread = spread - g.directThreeStartSpread;
                if (iabs32(dSpread) >= 90 && iabs32(dSpread) > tr) {
                    g.directThreeFired = true;
                    g.stats.directEditGestures++;
                    out.keyAction = (dSpread < 0) ? kGestKeyCopy : kGestKeyPaste;
                    out.suppressDirectTouch = true;
                } else if (adx >= 135 && adx * 10 > ady * 16) {
                    g.directThreeFired = true;
                    g.stats.directEditGestures++;
                    out.keyAction = (dx < 0) ? kGestKeyUndo : kGestKeyRedo;
                    out.suppressDirectTouch = true;
                }
            }
            if (g.directThreeFired) out.suppressDirectTouch = true;
        } else if (g.directThreeActive) {
            if (count == 0u) {
                g.directThreeActive = false;
                g.directThreeFired = false;
            } else if (g.directThreeFired) {
                out.suppressDirectTouch = true;
            }
        }
    }

    if (!g.cfg.enableDirectSystemGestures) return;

    // 2. Single-finger Screen-Edge System Gestures (Home Bar / Control Center / Notif Center / Corner Screenshot)
    const int32_t bottomBand = g.cfg.bottomEdgePx > 0 ? g.cfg.bottomEdgePx : 48;
    const int32_t topBand = 52;
    const int32_t cornerBand = 88;
    const bool isLandscape = (logMaxX > logMaxY);

    if (count == 1u && g.prevFingers == 0u) {
        g.directEdgeZone = 0;
        g.directEdgeClaimed = false;
        g.directEdgeFired = false;
        g.directHomePauseMs = 0;
        g.directEdgeStartX = cx;
        g.directEdgeStartY = cy;
        g.directEdgeStartMs = nowMs;

        if (cy >= (logMaxY - cornerBand) && cx <= cornerBand) {
            g.directEdgeZone = 4u; // Bottom-Left corner -> diagonal screenshot
        } else if (cy >= (logMaxY - cornerBand) && cx >= (logMaxX - cornerBand)) {
            g.directEdgeZone = 5u; // Bottom-Right corner -> diagonal screenshot
        } else if (cy >= (logMaxY - bottomBand)) {
            g.directEdgeZone = 1u; // Bottom Home Bar
        } else if (cy <= topBand) {
            g.directEdgeZone = (cx >= (logMaxX * 2) / 3) ? 2u : 3u; // Top-Right CC vs Top-Left Notif
        }
    } else if (count == 1u && g.directEdgeZone != 0u) {
        const int32_t dx = cx - g.directEdgeStartX;
        const int32_t dy = cy - g.directEdgeStartY;
        const int32_t adx = iabs32(dx);
        const int32_t ady = iabs32(dy);

        if (g.directEdgeZone == 1u && !g.directEdgeFired) {
            // Bottom Home Bar (SBHomeGestureSettings):
            //   - Horizontal arc along bottom edge -> Switch recent App / Space
            //   - Upward swipe >= 260 px OR pull up >= 140 px & pause >= 96 ms -> Mission Control
            //   - Short upward swipe released between 96..259 px -> Dock (evaluated on lift)
            const int32_t arcMinX = isLandscape ? 110 : 72;
            if (adx >= arcMinX && ady <= 65 && adx > ady * 2) {
                g.directEdgeClaimed = true;
                g.directEdgeFired = true;
                g.stats.directSystemGestures++;
                out.keyAction = (dx > 0) ? kGestKeySwitchAppNext : kGestKeySwitchAppPrev;
            } else if (-dy >= 28 && (-dy) * 10 >= adx * 8) {
                g.directEdgeClaimed = true;
                const int32_t stepSpd = iabs32(cx - g.prevCx) + iabs32(cy - g.prevCy);
                if (-dy >= 140 && stepSpd <= 3) {
                    g.directHomePauseMs += (dtMs > 0u && dtMs < 50u) ? dtMs : 8u;
                } else {
                    g.directHomePauseMs = 0;
                }
                if (-dy >= 260 || g.directHomePauseMs >= 96u) {
                    g.directEdgeFired = true;
                    g.stats.directSystemGestures++;
                    out.keyAction = kGestKeyMissionControl;
                }
            }
        } else if ((g.directEdgeZone == 2u || g.directEdgeZone == 3u) && !g.directEdgeFired) {
            // Top-Right Control Center / Top-Left Notification Center pull-down
            if (dy >= 28 && dy * 10 >= adx * 12) {
                g.directEdgeClaimed = true;
                if (dy >= 115) {
                    g.directEdgeFired = true;
                    g.stats.directSystemGestures++;
                    out.keyAction = (g.directEdgeZone == 2u) ? kGestKeyControlCenter : kGestKeyNotifCenter;
                }
            } else if (adx > 48 && ady < 24) {
                g.directEdgeZone = 0; // horizontal drag near menu bar -> release to normal touch
            }
        } else if ((g.directEdgeZone == 4u || g.directEdgeZone == 5u) && !g.directEdgeFired) {
            // Bottom-Corner Diagonal Swipe (SBCornerFingerGestureClassifier: inward ~45 deg)
            const int32_t inwardX = (g.directEdgeZone == 4u) ? dx : -dx;
            const int32_t inwardY = -dy;
            if (inwardX >= 32 && inwardY >= 32 &&
                inwardY * 10 >= inwardX * 4 && inwardY * 10 <= inwardX * 22) {
                g.directEdgeClaimed = true;
                if ((inwardX + inwardY) >= 180) {
                    g.directEdgeFired = true;
                    g.stats.directSystemGestures++;
                    out.keyAction = kGestKeyScreenshot;
                }
            } else if (inwardX < -16 || inwardY < -16) {
                g.directEdgeZone = 0;
            }
        }

        if (g.directEdgeClaimed) {
            out.suppressDirectTouch = true;
        }
    } else if (count == 0u && g.directEdgeZone != 0u) {
        if (g.directEdgeZone == 1u && g.directEdgeClaimed && !g.directEdgeFired) {
            const int32_t dy = g.prevCy - g.directEdgeStartY;
            const int32_t adx = iabs32(g.prevCx - g.directEdgeStartX);
            if (-dy >= 96 && -dy < 260 && adx < 120) {
                g.stats.directSystemGestures++;
                g.stats.dockSwipes++;
                out.keyAction = kGestKeyDockToggle;
            }
        }
        if (g.directEdgeClaimed) out.suppressDirectTouch = true;
        g.directEdgeZone = 0;
        g.directEdgeClaimed = false;
        g.directEdgeFired = false;
        g.directHomePauseMs = 0;
    } else if (count >= 2u && g.directEdgeZone != 0u) {
        g.directEdgeZone = 0;
        g.directEdgeClaimed = false;
        g.directEdgeFired = false;
        g.directHomePauseMs = 0;
    }
}

// Shared 4/5-finger recognizer:
//   - BOTH modes: 4-finger double-tap (or single-tap if fourFingerSingleTapToggle) -> mode toggle
//   - BOTH modes: 5-finger tap -> toggle virtual keyboard; 4f swipes & 4~5f spread/pinch -> multitasking
inline void processFourFinger(TouchGestureEngine &g, uint32_t mode, uint32_t count,
                              const int32_t *xs, const int32_t *ys,
                              int32_t cx, int32_t cy, uint32_t nowMs, GestureOutput &out) {
    if (count >= 4u) {
        out.suppressDirectTouch = true;
        // Cancel any transient 3-finger tracking when 4th finger lands
        g.threeActive = false;
        g.threeFired = false;
        const int32_t spread = computeSpread(count, xs, ys, cx, cy);
        if (!g.fourActive) {
            g.fourActive = true;
            g.fourFired = false;
            g.fourPeakFingers = static_cast<uint8_t>(count);
            g.fourStartMs = nowMs;
            g.fourStartCx = cx;
            g.fourStartCy = cy;
            g.fourStartSpread = spread;
            g.fourMaxTravel = 0;
        } else if (!g.fourFired) {
            if (count > g.fourPeakFingers) g.fourPeakFingers = static_cast<uint8_t>(count);
            const int32_t dx = cx - g.fourStartCx;
            const int32_t dy = cy - g.fourStartCy;
            const int32_t adx = iabs32(dx);
            const int32_t ady = iabs32(dy);
            const int32_t tr = adx > ady ? adx : ady;
            if (tr > g.fourMaxTravel) g.fourMaxTravel = tr;

            if (mode == kModeTrackpad || (mode == kModeTouch && g.cfg.enableDirectSystemGestures)) {
                const int32_t dSpread = spread - g.fourStartSpread;
                // Item 9: 4~5-finger spread/pinch -> Show Desktop / Launchpad
                if (g.cfg.enableShowDesktopPinch && iabs32(dSpread) >= 130 && iabs32(dSpread) > tr) {
                    g.fourFired = true;
                    g.stats.fivePinches++;
                    out.keyAction = (dSpread > 0) ? kGestKeyShowDesktop : kGestKeyLaunchpad;
                } else if (tr >= g.cfg.threeSwipeThreshPx) {
                    // Item 7: 4-finger vert/horiz swipes (also auto-enabled when 3-finger drag is ON)
                    const bool en4v = g.cfg.enableFourFingerVert || g.cfg.enableThreeFingerDrag;
                    const bool en4h = g.cfg.enableFourFingerHoriz || g.cfg.enableThreeFingerDrag;
                    if (ady >= adx && en4v) {
                        g.fourFired = true;
                        g.stats.fourSwipes++;
                        out.keyAction = (dy < 0) ? kGestKeyMissionControl : kGestKeyAppExpose;
                    } else if (adx > ady && en4h) {
                        g.fourFired = true;
                        g.stats.fourSwipes++;
                        out.keyAction = (dx < 0) ? kGestKeySpaceRight : kGestKeySpaceLeft;
                    }
                }
            }
        }
    } else if (g.fourActive) {
        if (count == 0u) {
            const uint32_t dur = nowMs - g.fourStartMs;
            if (!g.fourFired && g.fourPeakFingers >= 5u && dur <= 320u && g.fourMaxTravel <= 55) {
                // 5-finger brief tap -> Toggle Virtual Keyboard (zero conflict with 4-finger mode switch!)
                g.lastFourTapUpMs = 0u;
                out.keyAction = kGestKeyToggleKeyboard;
            } else if (!g.fourFired && g.cfg.enableFourFingerToggle && dur <= 360u && g.fourMaxTravel <= 60) {
                if (g.cfg.fourFingerSingleTapToggle) {
                    // Item 11: 4-finger single-tap instant toggle
                    g.lastFourTapUpMs = 0u;
                    g.stats.modeToggles++;
                    out.keyAction = kGestKeyToggleMode;
                } else if (g.lastFourTapUpMs != 0u && (nowMs - g.lastFourTapUpMs) <= g.cfg.fourDblTapGapMs) {
                    // Default: 4-finger double-tap toggle
                    g.lastFourTapUpMs = 0u;
                    g.stats.modeToggles++;
                    out.keyAction = kGestKeyToggleMode;
                } else {
                    g.lastFourTapUpMs = nowMs;
                }
            }
            g.fourActive = false;
            g.fourFired = false;
            g.fourPeakFingers = 0;
        } else {
            // Staggered lift after 4-finger contact: keep suppressing until all fingers lift
            out.suppressDirectTouch = true;
        }
    }
}

// 3-finger recognizer (ONLY active in kModeTrackpad; never intercepts native 3-finger direct touch!):
//   - Item 1: 3-finger drag (hold left button + relative cursor move; yields swipes to 4 fingers)
//   - Item 2: 3-finger brief tap -> Look Up (Ctrl + Cmd + D)
//   - Standard: 3-finger swipe up/down/left/right -> Mission Control / App Expose / Space switch
inline void processThreeFinger(TouchGestureEngine &g, uint32_t count, int32_t cx, int32_t cy,
                               bool sameSet, bool paused, uint32_t nowMs,
                               GestureOutput &out, int32_t &outRelX, int32_t &outRelY, bool &buttonChanged) {
    if (g.fourActive) return;

    if (count == 3u) {
        if (!g.threeActive) {
            g.threeActive = true;
            g.threeDragging = false;
            g.threeStartMs = nowMs;
            g.threeStartCx = cx;
            g.threeStartCy = cy;
            g.threeMaxTravel = 0;
            g.threeFired = false;
            resetTrackpadAnchor(g);
        } else {
            const int32_t dx = cx - g.threeStartCx;
            const int32_t dy = cy - g.threeStartCy;
            const int32_t adx = iabs32(dx);
            const int32_t ady = iabs32(dy);
            const int32_t tr = adx > ady ? adx : ady;
            if (tr > g.threeMaxTravel) g.threeMaxTravel = tr;

            if (g.cfg.enableThreeFingerDrag) {
                // Item 1: Three-Finger Drag (Accessibility -> Trackpad Options)
                if (!g.threeDragging && g.threeMaxTravel >= g.cfg.jitterDeadbandPx) {
                    g.threeDragging = true;
                    g.heldButtons |= 0x01u;
                    g.stats.threeDrags++;
                    buttonChanged = true;
                }
                if (g.threeDragging && sameSet && !paused) {
                    stepTrackpadPointerMove(g, cx, cy, outRelX, outRelY);
                } else if (g.threeDragging && (!sameSet || paused)) {
                    resetTrackpadAnchor(g);
                }
            } else if (g.cfg.enableThreeFinger && !g.threeFired && tr >= g.cfg.threeSwipeThreshPx) {
                if (ady >= adx && g.cfg.enableThreeFingerVert) {
                    g.threeFired = true;
                    g.stats.threeSwipes++;
                    out.keyAction = (dy < 0) ? kGestKeyMissionControl : kGestKeyAppExpose;
                } else if (adx > ady && g.cfg.enableThreeFingerHoriz) {
                    g.threeFired = true;
                    g.stats.threeSwipes++;
                    out.keyAction = (dx < 0) ? kGestKeySpaceRight : kGestKeySpaceLeft;
                }
            }
        }
    } else if (g.threeActive) {
        if (g.threeDragging && (count == 0u || count >= 4u)) {
            g.threeDragging = false;
            g.heldButtons &= static_cast<uint8_t>(~0x01u);
            buttonChanged = true;
            resetTrackpadAnchor(g);
        }
        if (count == 0u) {
            const uint32_t dur = nowMs - g.threeStartMs;
            // Item 2: Three-finger brief tap -> Look Up (Ctrl + Cmd + D)
            if (g.cfg.enableThreeFingerLookup && !g.threeFired && !g.threeDragging &&
                dur <= 280u && g.threeMaxTravel <= 42) {
                g.stats.lookups++;
                out.keyAction = kGestKeyLookup;
            }
            g.threeActive = false;
            g.threeFired = false;
        } else if (count >= 4u) {
            g.threeActive = false;
            g.threeFired = false;
        }
    }
}

// Process one 8 ms idle tick (called when count == 0) to drain timed click pulses,
// Drag Lock grace release, and exponentially decaying 2-finger inertia scroll.
inline GestureOutput processGestureTick(TouchGestureEngine &g, uint32_t nowMs) {
    GestureOutput out = {};
    bool dirty = false;

    if (g.pulseButton != 0u && static_cast<int32_t>(nowMs - g.pulseReleaseMs) >= 0) {
        g.pulseButton = 0u;
        dirty = true;
    }

    // Item 4: Drag Lock grace timer expiry -> release held left button
    if (g.dragLockPending && static_cast<int32_t>(nowMs - g.dragLockExpireMs) >= 0) {
        g.dragLockPending = false;
        g.heldButtons &= static_cast<uint8_t>(~0x01u);
        dirty = true;
    }

    out.buttons = static_cast<uint8_t>(g.heldButtons | g.pulseButton);

    if (g.cfg.enableInertiaScroll && g.prevFingers == 0u && (iabs32(g.velScrollX) >= 32 || iabs32(g.velScrollY) >= 32)) {
        const uint32_t dtMs = (g.lastInertiaMs == 0u) ? 8u : (nowMs - g.lastInertiaMs);
        if (dtMs >= 6u) {
            g.lastInertiaMs = nowMs;
            // Scale displacement proportionally to dtMs / 8.33ms, then decay by exact iPadOS 0.998^dtMs
            const int32_t dtClamp = static_cast<int32_t>(dtMs > 32u ? 32u : dtMs);
            g.accScrollX += (g.velScrollX * dtClamp) / 8;
            g.accScrollY += (g.velScrollY * dtClamp) / 8;
            g.velScrollX = decayBy0998PowMs(g.velScrollX, dtMs);
            g.velScrollY = decayBy0998PowMs(g.velScrollY, dtMs);
            if (iabs32(g.velScrollX) < 32) g.velScrollX = 0;
            if (iabs32(g.velScrollY) < 32) g.velScrollY = 0;

            const int32_t unitQ8 = (g.cfg.scrollStepPx > 0 ? g.cfg.scrollStepPx : 22) * 256;
            int32_t sv = g.accScrollY / unitQ8;
            int32_t sh = g.accScrollX / unitQ8;
            if (sv != 0 || sh != 0) {
                g.accScrollY -= sv * unitQ8;
                g.accScrollX -= sh * unitQ8;
                out.scrollV = clampI8(sv);
                out.scrollH = clampI8(sh);
                g.stats.scrollSteps += static_cast<uint32_t>(iabs32(sv) + iabs32(sh));
                g.stats.inertiaTicks++;
                dirty = true;
            }
        }
    }

    if (dirty) {
        out.emitTrackpad = true;
        g.stats.relReports++;
    }
    return out;
}

// Main per-frame entry point for both kModeTouch (edge filter + 4-finger mode toggle)
// and kModeTrackpad (full virtual relative trackpad + complete macOS Trackpad gestures).
inline GestureOutput processGestureFrame(
    TouchGestureEngine &g,
    uint32_t mode,
    uint32_t count,
    const int32_t *xs,
    const int32_t *ys,
    const int32_t *ids,
    uint32_t nowMs
) {
    GestureOutput out = {};
    g.stats.frames++;
    if (count > kMaxContacts) count = kMaxContacts;

    // 1. Check 60 ms pause-gap reset rule (prevents jump if SPI stalled or fingers paused)
    const uint32_t frameDtMs = (g.lastMs != 0u && nowMs >= g.lastMs) ? (nowMs - g.lastMs) : 8u;
    const bool paused = (g.lastMs != 0u) && (frameDtMs > g.cfg.pauseGapMs);
    g.lastMs = nowMs;

    // 1b. Transform physical sensor (px, py) into equidistant logical screen coordinates (lx, ly)
    int32_t logMaxX = kPanelMaxX, logMaxY = kPanelMaxY;
    logicalBoundsForRotation(g.cfg.displayRotation, logMaxX, logMaxY);
    int32_t rawLxs[kMaxContacts] = {};
    int32_t rawLys[kMaxContacts] = {};
    int32_t rawIds[kMaxContacts] = {};
    uint32_t curRawMask = 0u;
    const uint32_t rawCount = count;
    if (rawCount > 0u && xs && ys) {
        for (uint32_t i = 0; i < rawCount; ++i) {
            physToLogicalPx(xs[i], ys[i], g.cfg.displayRotation, rawLxs[i], rawLys[i]);
            int32_t rid = ids ? ids[i] : static_cast<int32_t>(i);
            uint32_t slot = static_cast<uint32_t>(rid < 0 ? 0 : rid) % kMaxContacts;
            rawIds[i] = static_cast<int32_t>(slot);
            curRawMask |= (1u << slot);
        }
    }

    // 1c. Per-contact L/R bezel edge grip rejection (NEVER dropped just because a 2nd finger
    //     lands in the center of the screen! Only the isolated grip contact is filtered out.)
    g.edgeRejectedMask &= curRawMask;
    int32_t lxs[kMaxContacts] = {};
    int32_t lys[kMaxContacts] = {};
    int32_t fids[kMaxContacts] = {};
    uint32_t fCount = 0u;
    if (g.cfg.enableEdgeFilter && g.cfg.edgeMarginPx > 0 &&
        (mode == kModeTouch || mode == kModeTrackpad)) {
        for (uint32_t i = 0; i < rawCount; ++i) {
            uint32_t slot = static_cast<uint32_t>(rawIds[i]);
            uint32_t bit = (1u << slot);
            const bool isNew = ((g.prevRawMask & bit) == 0u);
            const int32_t lx = rawLxs[i];
            const int32_t ly = rawLys[i];
            if (isNew) {
                const bool inCornerUi = (ly < 140) || (ly > (logMaxY - 170));
                if (!inCornerUi && (lx < g.cfg.edgeMarginPx || lx > (logMaxX - g.cfg.edgeMarginPx))) {
                    g.edgeRejectedMask |= bit;
                    g.edgeStartLx[slot] = lx;
                    g.edgeStartLy[slot] = ly;
                    g.stats.edgeDrops++;
                } else {
                    g.edgeRejectedMask &= ~bit;
                }
            } else if ((g.edgeRejectedMask & bit) != 0u) {
                const bool fromLeft = (g.edgeStartLx[slot] < g.cfg.edgeMarginPx);
                const int32_t inward = fromLeft ? (lx - g.edgeStartLx[slot]) : (g.edgeStartLx[slot] - lx);
                if (inward > 36) {
                    g.edgeRejectedMask &= ~bit;
                }
            }
            if ((g.edgeRejectedMask & bit) == 0u) {
                lxs[fCount] = lx;
                lys[fCount] = ly;
                fids[fCount] = static_cast<int32_t>(slot);
                fCount++;
            }
        }
        out.edgeDropMask = g.edgeRejectedMask;
        g.edgeRejected = (rawCount > 0u && fCount == 0u);
        count = fCount;
    } else {
        g.edgeRejectedMask = 0u;
        g.edgeRejected = false;
        for (uint32_t i = 0; i < rawCount; ++i) {
            lxs[i] = rawLxs[i];
            lys[i] = rawLys[i];
            fids[i] = rawIds[i];
        }
        fCount = rawCount;
    }
    g.prevRawMask = curRawMask;

    const int32_t *pxs = lxs;
    const int32_t *pys = lys;

    uint8_t curIds[kMaxContacts] = {};
    int32_t cx = 0, cy = 0;
    computeCentroid(count, pxs, pys, fids, curIds, cx, cy);

    // 2. Check 4/5-finger gestures (4f mode toggle works in BOTH modes; 4f swipes & 4~5f pinch in Trackpad)
    if (mode == kModeTouch || mode == kModeTrackpad) {
        processFourFinger(g, mode, count, pxs, pys, cx, cy, nowMs, out);
    }

    // If all active contacts were isolated as edge grips, suppress direct touch cleanly
    if (g.edgeRejected) {
        out.suppressDirectTouch = true;
    }

    // In direct-touch mode: run stock iPadOS 27 edge/3f/4f system gesture arbiter;
    // normal non-edge 1/2-finger touches pass straight through to native macOS 27 at 0 ms latency!
    if (mode != kModeTrackpad) {
        if (mode == kModeTouch) {
            processDirectSystemGestures(g, count, pxs, pys, cx, cy, logMaxX, logMaxY, nowMs, frameDtMs, out);
            if (out.suppressDirectTouch && !g.directTouchSuppressedPrev && g.prevFingers > 0u) {
                out.cancelDirectTouch = true;
                g.stats.directCancels++;
            }
            g.directTouchSuppressedPrev = out.suppressDirectTouch && (count > 0u);
        }
        g.prevFingers = static_cast<uint8_t>(count);
        g.prevCx = cx;
        g.prevCy = cy;
        memcpy(g.prevIds, curIds, kMaxContacts);
        return out;
    }

    // === Virtual Relative Trackpad Mode (kModeTrackpad) ===
    bool buttonChanged = false;
    if (g.pulseButton != 0u && static_cast<int32_t>(nowMs - g.pulseReleaseMs) >= 0) {
        g.pulseButton = 0u;
        buttonChanged = true;
    }
    if (g.dragLockPending && count == 0u && static_cast<int32_t>(nowMs - g.dragLockExpireMs) >= 0) {
        g.dragLockPending = false;
        g.heldButtons &= static_cast<uint8_t>(~0x01u);
        buttonChanged = true;
    }

    if (g.edgeRejected) {
        resetTrackpadAnchor(g);
        g.prevFingers = static_cast<uint8_t>(count);
        g.prevCx = cx;
        g.prevCy = cy;
        memcpy(g.prevIds, curIds, kMaxContacts);
        return out;
    }

    if (count > 0u) {
        g.velScrollX = 0;
        g.velScrollY = 0;
    }

    bool sameSet = (count == g.prevFingers);
    for (uint32_t i = 0; sameSet && i < count; ++i) {
        sameSet = (curIds[i] == g.prevIds[i]);
    }
    if (count > 0u && sameSet && paused) {
        g.stats.pauseResets++;
    }

    int32_t outRelX = 0, outRelY = 0;
    int32_t outScrollV = 0, outScrollH = 0;

    // 3-finger trackpad gestures (Item 1 drag, Item 2 lookup, standard 3f swipes)
    processThreeFinger(g, count, cx, cy, sameSet, paused, nowMs, out, outRelX, outRelY, buttonChanged);

    // Staggered multi-finger lift-off lockout: when lifting from >=2 fingers down to 1 finger
    // (e.g. ending a 2-finger scroll/pinch or 3-finger swipe), lock out 1-finger cursor motion
    // and clicks for 70 ms / until full lift so the cursor NEVER whips at the end of a scroll!
    if (g.prevFingers >= 2u && count == 1u && !g.tapDragging && !g.threeDragging) {
        g.liftLocked = true;
        g.liftLockUntilMs = nowMs + 70u;
    } else if (count == 0u) {
        g.liftLocked = false;
    } else if (g.liftLocked && count == 1u && g.peakFingers < 2u &&
               static_cast<int32_t>(nowMs - g.liftLockUntilMs) >= 0) {
        g.liftLocked = false;
    }

    // Epoch start: 0 -> N fingers
    if (count > 0u && g.prevFingers == 0u) {
        g.downMs = nowMs;
        g.peakFingers = static_cast<uint8_t>(count);
        g.startCx = cx;
        g.startCy = cy;
        g.maxTravel = 0;
        g.motionUnlocked = false;
        g.gestureFired = false;
        g.startedAtBottom = (count == 1u && cy >= (logMaxY - g.cfg.bottomEdgePx));
        g.startedAtRightEdge = (count == 2u && cx >= (logMaxX - 180));
        g.twoPinchActive = false;
        if (count == 2u && pxs && pys) {
            g.twoStartSpan = iabs32(pxs[1] - pxs[0]) + iabs32(pys[1] - pys[0]);
            g.twoPinchAnchorSpan = g.twoStartSpan;
        }
        g.accMoveX = g.accMoveY = 0;
        g.accScrollX = g.accScrollY = 0;

        if (count == 1u && g.dragLockPending) {
            // Item 4: Resume locked drag seamlessly within 420ms grace window!
            g.dragLockPending = false;
            g.tapDragging = true;
            g.heldButtons |= 0x01u;
        } else if (g.cfg.enableTapDrag && count == 1u && g.lastTapUpMs != 0u &&
                   (nowMs - g.lastTapUpMs) <= g.cfg.dblTapGapMs &&
                   iabs32(cx - g.lastTapUpX) <= 64 && iabs32(cy - g.lastTapUpY) <= 64) {
            // Double-tap-and-hold (tap-and-drag)
            g.tapDragging = true;
            g.heldButtons = 0x01u;
            g.pulseButton = 0u;
            g.lastTapUpMs = 0u;
            g.stats.drags++;
            buttonChanged = true;
        } else if (g.dragLockPending) {
            // Multi-finger touch cancels pending drag lock
            g.dragLockPending = false;
            g.heldButtons &= static_cast<uint8_t>(~0x01u);
            buttonChanged = true;
        }
    }

    if (count > g.peakFingers) {
        g.peakFingers = static_cast<uint8_t>(count);
        if (g.tapDragging && count >= 2u && (nowMs - g.downMs) < 80u) {
            g.tapDragging = false;
            g.heldButtons &= static_cast<uint8_t>(~0x01u);
            buttonChanged = true;
        }
    }

    if (count > 0u && sameSet && !paused && !g.threeActive && !g.fourActive) {
        const int32_t dx = cx - g.prevCx;
        const int32_t dy = cy - g.prevCy;
        const int32_t totalDx = cx - g.startCx;
        const int32_t totalDy = cy - g.startCy;
        const int32_t tr = iabs32(totalDx) > iabs32(totalDy) ? iabs32(totalDx) : iabs32(totalDy);
        if (tr > g.maxTravel) g.maxTravel = tr;

        if (count == 1u) {
            if (g.liftLocked) {
                // Suppress residual 1-finger cursor drift during staggered multi-finger liftoff
                resetTrackpadAnchor(g);
            } else if (g.startedAtBottom && !g.gestureFired && totalDy <= -140 && iabs32(totalDx) < 120) {
                g.gestureFired = true;
                g.stats.dockSwipes++;
                out.keyAction = kGestKeyDockToggle;
                resetTrackpadAnchor(g);
            } else if (!g.gestureFired) {
                if (!g.motionUnlocked && g.maxTravel >= g.cfg.jitterDeadbandPx) {
                    g.motionUnlocked = true;
                }
                if (g.motionUnlocked) {
                    stepTrackpadPointerMove(g, cx, cy, outRelX, outRelY);
                }
            }
        } else if (count == 2u) {
            // Item 8: Two-finger swipe from right edge -> Notification Center
            if (g.cfg.enableRightEdgeNotif && g.startedAtRightEdge && !g.gestureFired &&
                totalDx <= -150 && iabs32(totalDx) * 2 > iabs32(totalDy) * 3) {
                g.gestureFired = true;
                g.velScrollX = g.velScrollY = 0;
    g.velHistCount = 0;
    memset(g.velHistX, 0, sizeof(g.velHistX));
    memset(g.velHistY, 0, sizeof(g.velHistY));
    g.directEdgeZone = 0;
    g.directEdgeClaimed = false;
    g.directEdgeFired = false;
    g.directHomePauseMs = 0;
    g.directThreeActive = false;
    g.directThreeFired = false;
    g.directTouchSuppressedPrev = false;
                g.stats.notifSwipes++;
                out.keyAction = kGestKeyNotifCenter;
            }
            // Item 3: Two-finger pinch zoom (Cmd+= / Cmd+-)
            if (!g.gestureFired && g.cfg.enableTwoFingerPinch && pxs && pys) {
                const int32_t span = iabs32(pxs[1] - pxs[0]) + iabs32(pys[1] - pys[0]);
                const int32_t spanDelta = span - g.twoStartSpan;
                if (!g.twoPinchActive && iabs32(spanDelta) >= 95 && iabs32(spanDelta) > tr) {
                    g.twoPinchActive = true;
                    g.twoPinchAnchorSpan = g.twoStartSpan;
                    g.velScrollX = g.velScrollY = 0;
    g.velHistCount = 0;
    memset(g.velHistX, 0, sizeof(g.velHistX));
    memset(g.velHistY, 0, sizeof(g.velHistY));
    g.directEdgeZone = 0;
    g.directEdgeClaimed = false;
    g.directEdgeFired = false;
    g.directHomePauseMs = 0;
    g.directThreeActive = false;
    g.directThreeFired = false;
    g.directTouchSuppressedPrev = false;
                }
                if (g.twoPinchActive) {
                    const int32_t stepDelta = span - g.twoPinchAnchorSpan;
                    if (stepDelta >= 105) {
                        g.twoPinchAnchorSpan = span;
                        g.stats.pinchSteps++;
                        out.keyAction = kGestKeyZoomIn;
                    } else if (stepDelta <= -105) {
                        g.twoPinchAnchorSpan = span;
                        g.stats.pinchSteps++;
                        out.keyAction = kGestKeyZoomOut;
                    }
                }
            }
            // Item 6: Two-finger brisk horizontal swipe -> Navigate Back/Forward (Cmd+[ / Cmd+])
            if (!g.gestureFired && !g.twoPinchActive && g.cfg.enableSwipeNav &&
                iabs32(totalDx) >= 190 && iabs32(totalDx) > iabs32(totalDy) * 2 &&
                (nowMs - g.downMs) <= 380u) {
                g.gestureFired = true;
                g.velScrollX = g.velScrollY = 0;
    g.velHistCount = 0;
    memset(g.velHistX, 0, sizeof(g.velHistX));
    memset(g.velHistY, 0, sizeof(g.velHistY));
    g.directEdgeZone = 0;
    g.directEdgeClaimed = false;
    g.directEdgeFired = false;
    g.directHomePauseMs = 0;
    g.directThreeActive = false;
    g.directThreeFired = false;
    g.directTouchSuppressedPrev = false;
                g.stats.navSwipes++;
                const bool goBack = g.cfg.naturalScroll ? (totalDx > 0) : (totalDx < 0);
                out.keyAction = goBack ? kGestKeyNavBack : kGestKeyNavForward;
            }
            // Standard 2-finger smooth vertical + horizontal scroll with speed-symmetry guard
            if (!g.gestureFired && !g.twoPinchActive) {
                bool allowScrollStart = true;
                if (!g.motionUnlocked && count == 2u) {
                    const uint32_t s0 = static_cast<uint32_t>(fids[0]);
                    const uint32_t s1 = static_cast<uint32_t>(fids[1]);
                    const int32_t dx0 = pxs[0] - g.prevSlotLx[s0];
                    const int32_t dy0 = pys[0] - g.prevSlotLy[s0];
                    const int32_t dx1 = pxs[1] - g.prevSlotLx[s1];
                    const int32_t dy1 = pys[1] - g.prevSlotLy[s1];
                    const int32_t m0 = iabs32(dx0) + iabs32(dy0);
                    const int32_t m1 = iabs32(dx1) + iabs32(dy1);
                    const int64_t dot = static_cast<int64_t>(dx0) * dx1 + static_cast<int64_t>(dy0) * dy1;
                    // Reject asymmetric 1-resting-thumb + 1-moving-finger or opposing pinch motion
                    if ((m0 <= 2 && m1 >= 10) || (m1 <= 2 && m0 >= 10) || (m0 >= 6 && m1 >= 6 && dot < 0)) {
                        allowScrollStart = false;
                    }
                }
                if (!g.motionUnlocked && allowScrollStart && g.maxTravel >= (g.cfg.jitterDeadbandPx + 4)) {
                    g.motionUnlocked = true;
                }
                if (g.motionUnlocked) {
                    const int32_t dir = g.cfg.naturalScroll ? 1 : -1;
                    const int32_t svQ8 = (dy * dir) * 256;
                    const int32_t shQ8 = (-dx * dir) * 256;
                    g.accScrollY += svQ8;
                    g.accScrollX += shQ8;

                    if (g.cfg.enableInertiaScroll) {
                        pushScrollVelocitySample(g, svQ8, shQ8);
                        g.lastInertiaMs = nowMs;
                    } else {
                        g.velScrollY = 0;
                        g.velScrollX = 0;
                        g.velHistCount = 0;
                    }

                    const int32_t unitQ8 = (g.cfg.scrollStepPx > 0 ? g.cfg.scrollStepPx : 22) * 256;
                    outScrollV = g.accScrollY / unitQ8;
                    outScrollH = g.accScrollX / unitQ8;
                    g.accScrollY -= outScrollV * unitQ8;
                    g.accScrollX -= outScrollH * unitQ8;
                    if (outScrollV != 0 || outScrollH != 0) {
                        g.stats.scrollSteps += static_cast<uint32_t>(iabs32(outScrollV) + iabs32(outScrollH));
                    }
                }
            }
        }
    } else if (count != g.prevFingers || paused || !sameSet) {
        g.accMoveX = g.accMoveY = 0;
        resetTrackpadAnchor(g);
        if (count != 2u) {
            g.accScrollX = g.accScrollY = 0;
            g.velHistCount = 0;
            g.twoPinchActive = false;
        }
        if (count == 2u && g.prevFingers == 1u) {
            g.startCx = cx;
            g.startCy = cy;
            g.maxTravel = 0;
            g.motionUnlocked = false;
            g.startedAtRightEdge = (cx >= (logMaxX - 180));
            if (pxs && pys) {
                g.twoStartSpan = iabs32(pxs[1] - pxs[0]) + iabs32(pys[1] - pys[0]);
                g.twoPinchAnchorSpan = g.twoStartSpan;
            }
        }
    }

    // Epoch end: all fingers lifted (N -> 0)
    if (count == 0u && g.prevFingers > 0u) {
        const uint32_t dur = nowMs - g.downMs;
        if (g.tapDragging) {
            g.tapDragging = false;
            if (g.cfg.enableDragLock && g.maxTravel >= g.cfg.jitterDeadbandPx) {
                // Item 4: Hold button for 420 ms grace window so user can relay-drag!
                g.dragLockPending = true;
                g.dragLockExpireMs = nowMs + 420u;
            } else {
                g.heldButtons &= static_cast<uint8_t>(~0x01u);
                buttonChanged = true;
            }
        } else if (!g.gestureFired && !g.twoPinchActive && !g.threeFired && !g.fourActive && out.keyAction == kGestKeyNone) {
            if (g.peakFingers == 1u && dur <= g.cfg.tapMaxDurMs && g.maxTravel <= g.cfg.tapMaxMovePx) {
                // Item 5: Corner Secondary Click (bottom-left=1, bottom-right=2) in logical screen space
                const int32_t cornerW = (logMaxX + 1) / 4;
                const int32_t cornerY = (logMaxY * 4) / 5;
                const bool cornerBL = (g.cfg.cornerSecondaryClick == 1u && g.prevCx <= cornerW && g.prevCy >= cornerY);
                const bool cornerBR = (g.cfg.cornerSecondaryClick == 2u && g.prevCx >= (logMaxX - cornerW) && g.prevCy >= cornerY);
                if (cornerBL || cornerBR) {
                    g.pulseButton = 0x02u;
                    g.pulseReleaseMs = nowMs + 24u;
                    g.stats.rclicks++;
                    buttonChanged = true;
                } else if (g.cfg.enableTapToClick) {
                    g.pulseButton = 0x01u;
                    g.pulseReleaseMs = nowMs + 24u;
                    g.lastTapUpMs = nowMs;
                    g.lastTapUpX = g.prevCx;
                    g.lastTapUpY = g.prevCy;
                    g.stats.taps++;
                    buttonChanged = true;
                }
            } else if (g.peakFingers == 2u && dur <= g.cfg.twoTapMaxDurMs && g.maxTravel <= g.cfg.twoTapMaxMovePx) {
                // Item 10: Two-finger double-tap -> Smart Zoom (else 2-finger tap -> Right Click)
                const bool isDbl2f = g.cfg.enableSmartZoom && g.lastTwoTapUpMs != 0u &&
                                     (nowMs - g.lastTwoTapUpMs) <= 360u &&
                                     iabs32(g.prevCx - g.lastTwoTapUpX) <= 80 &&
                                     iabs32(g.prevCy - g.lastTwoTapUpY) <= 80;
                if (isDbl2f) {
                    g.lastTwoTapUpMs = 0u;
                    g.velScrollX = g.velScrollY = 0;
    g.velHistCount = 0;
    memset(g.velHistX, 0, sizeof(g.velHistX));
    memset(g.velHistY, 0, sizeof(g.velHistY));
    g.directEdgeZone = 0;
    g.directEdgeClaimed = false;
    g.directEdgeFired = false;
    g.directHomePauseMs = 0;
    g.directThreeActive = false;
    g.directThreeFired = false;
    g.directTouchSuppressedPrev = false;
                    g.stats.smartZooms++;
                    out.keyAction = kGestKeySmartZoom;
                } else {
                    g.lastTwoTapUpMs = nowMs;
                    g.lastTwoTapUpX = g.prevCx;
                    g.lastTwoTapUpY = g.prevCy;
                    if (g.cfg.enableTwoFingerRightClick) {
                        g.pulseButton = 0x02u;
                        g.pulseReleaseMs = nowMs + 24u;
                        g.velScrollX = g.velScrollY = 0;
    g.velHistCount = 0;
    memset(g.velHistX, 0, sizeof(g.velHistX));
    memset(g.velHistY, 0, sizeof(g.velHistY));
    g.directEdgeZone = 0;
    g.directEdgeClaimed = false;
    g.directEdgeFired = false;
    g.directHomePauseMs = 0;
    g.directThreeActive = false;
    g.directThreeFired = false;
    g.directTouchSuppressedPrev = false;
                        g.stats.rclicks++;
                        buttonChanged = true;
                    }
                }
            }
        }
        g.peakFingers = 0;
        g.startedAtBottom = false;
        g.startedAtRightEdge = false;
        g.gestureFired = false;
        g.motionUnlocked = false;
        g.twoPinchActive = false;
    }

    g.prevFingers = static_cast<uint8_t>(count);
    g.prevCx = cx;
    g.prevCy = cy;
    memcpy(g.prevIds, curIds, kMaxContacts);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t sl = static_cast<uint32_t>(fids[i]);
        g.prevSlotLx[sl] = pxs[i];
        g.prevSlotLy[sl] = pys[i];
    }

    const uint8_t effButtons = static_cast<uint8_t>(g.heldButtons | g.pulseButton);
    if (outRelX != 0 || outRelY != 0 || outScrollV != 0 || outScrollH != 0 || buttonChanged) {
        out.emitTrackpad = true;
        out.buttons = effButtons;
        out.relX = clampI16(outRelX);
        out.relY = clampI16(outRelY);
        out.scrollV = clampI8(outScrollV);
        out.scrollH = clampI8(outScrollH);
        g.stats.relReports++;
    }
    return out;
}

} // namespace opd2515_touch
