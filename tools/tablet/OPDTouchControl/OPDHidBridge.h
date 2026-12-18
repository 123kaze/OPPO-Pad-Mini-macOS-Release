// SPDX-License-Identifier: BSD-2-Clause-Patent
// Objective-C bridging interface between SwiftUI Liquid Glass UI and
// C++ Opd2515TouchGesture.h / IOKit HID Feature Report kernel bridge.

#import <Foundation/Foundation.h>
#import "OPDTelemetryBridge.h"

NS_ASSUME_NONNULL_BEGIN

@interface OPDTouchBridge : NSObject

@property (nonatomic, readonly) uint32_t mode; // 1=touch, 2=mouse, 4=trackpad
@property (nonatomic, readonly) uint32_t modeSeq;
@property (nonatomic, readonly) BOOL hidConnected;
@property (nonatomic, readonly) BOOL hasExternalHardwareKeyboard;

// Trackpad parameters synced 1:1 with macOS System Settings -> Trackpad
@property (nonatomic, readonly) double trackingScale; // 0.0 .. 3.0 (com.apple.trackpad.scaling)
@property (nonatomic, readonly) double gainMultiplier; // e.g. 0.94x
@property (nonatomic, readonly) double scrollScale;   // 0.0 .. 1.0 (com.apple.trackpad.scrolling)
@property (nonatomic, readonly) int32_t scrollStepPx;

@property (nonatomic, readonly) BOOL naturalScroll;
@property (nonatomic, readonly) BOOL tapToClick;
@property (nonatomic, readonly) BOOL twoFingerRightClick;
@property (nonatomic, readonly) BOOL tapDrag;
@property (nonatomic, readonly) BOOL inertiaScroll;
@property (nonatomic, readonly) BOOL threeFingerVert;
@property (nonatomic, readonly) BOOL threeFingerHoriz;
@property (nonatomic, readonly) BOOL fourFingerToggle;
@property (nonatomic, readonly) BOOL edgeFilter;
// Items 1–11 full macOS Trackpad & Accessibility parity:
@property (nonatomic, readonly) BOOL threeFingerDrag;
@property (nonatomic, readonly) BOOL threeFingerLookup;
@property (nonatomic, readonly) BOOL twoFingerPinch;
@property (nonatomic, readonly) BOOL dragLock;
@property (nonatomic, readonly) uint8_t cornerSecondaryClick; // 0=off, 1=bottom-left, 2=bottom-right
@property (nonatomic, readonly) BOOL swipeNav;
@property (nonatomic, readonly) BOOL fourFingerVert;
@property (nonatomic, readonly) BOOL fourFingerHoriz;
@property (nonatomic, readonly) BOOL rightEdgeNotif;
@property (nonatomic, readonly) BOOL showDesktopPinch;
@property (nonatomic, readonly) BOOL smartZoom;
@property (nonatomic, readonly) BOOL fourFingerSingleTapToggle;

// Phase R2/R3: 4-way Auto-Rotation, Rotation Lock & Dynamic Volume Keys
@property (nonatomic, readonly) int32_t displayRotationDeg; // 0, 90, 180, 270
@property (nonatomic, readonly) BOOL autoRotateEnable;
@property (nonatomic, readonly) BOOL rotationLocked;
@property (nonatomic, readonly) BOOL dynamicVolumeKeys;
@property (nonatomic, readonly) BOOL rotationAnimation;
@property (nonatomic, readonly) int32_t imuOrient; // -1 unknown, or 0..3
@property (nonatomic, readonly) uint32_t imuOrientSeq;

@property (nonatomic, copy, nullable) void (^onStateChanged)(void);
@property (nonatomic, copy, nullable) void (^onModeSwitched)(uint32_t newMode);
@property (nonatomic, copy, nullable) void (^onTogglePanelRequested)(void);
@property (nonatomic, copy, nullable) void (^onExternalKeyboardChanged)(BOOL connected);
@property (nonatomic, copy, nullable) void (^onToggleKeyboardRequested)(void);
@property (nonatomic, copy, nullable) void (^onLockScreenRequested)(void);
@property (nonatomic, copy, nullable) void (^onBeforeDisplayRotation)(int32_t targetDeg);
@property (nonatomic, copy, nullable) void (^onRotationWillChange)(int32_t targetDeg, void (^commit)(void));
@property (nonatomic, copy, nullable) void (^onOrientationHUD)(int32_t deg, BOOL locked, BOOL lockToggleOnly);
@property (nonatomic, copy, nullable) void (^onControlAction)(NSString *action, NSString *value);

- (void)start;
- (void)stop;
- (void)refreshNow;

- (void)setTouchMode:(uint32_t)newMode;
- (void)toggleTouchTrackpadMode;

- (void)setTrackingScaleValue:(double)scaling;
- (void)setScrollScaleValue:(double)scrolling;
- (void)setNaturalScrollValue:(BOOL)v;
- (void)setTapToClickValue:(BOOL)v;
- (void)setTwoFingerRightClickValue:(BOOL)v;
- (void)setTapDragValue:(BOOL)v;
- (void)setInertiaScrollValue:(BOOL)v;
- (void)setThreeFingerVertValue:(BOOL)v;
- (void)setThreeFingerHorizValue:(BOOL)v;
- (void)setFourFingerToggleValue:(BOOL)v;
- (void)setEdgeFilterValue:(BOOL)v;
- (void)setThreeFingerDragValue:(BOOL)v;
- (void)setThreeFingerLookupValue:(BOOL)v;
- (void)setTwoFingerPinchValue:(BOOL)v;
- (void)setDragLockValue:(BOOL)v;
- (void)setCornerSecondaryClickValue:(uint8_t)v;
- (void)setSwipeNavValue:(BOOL)v;
- (void)setFourFingerVertValue:(BOOL)v;
- (void)setFourFingerHorizValue:(BOOL)v;
- (void)setRightEdgeNotifValue:(BOOL)v;
- (void)setShowDesktopPinchValue:(BOOL)v;
- (void)setSmartZoomValue:(BOOL)v;
- (void)setFourFingerSingleTapToggleValue:(BOOL)v;
- (void)resetDefaults;

// Phase R2/R3: 4-way Auto-Rotation controls (SLSSetDisplayRotation + Report ID 6 sync)
- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser;
- (void)setAutoRotateEnableValue:(BOOL)v;
- (void)setRotationLockedValue:(BOOL)v;
- (void)toggleRotationLock;
- (void)setDynamicVolumeKeysValue:(BOOL)v;
- (void)setRotationAnimationValue:(BOOL)v;

// Zero-TCC 0->1 / 1->0 single-finger touch edge observer for OPD2515 GT9966 TouchScreen (0x27c6:0x9966).
// Coordinates are normalized [0, 1] in upright display-logical space (top-left origin, rotation-aware).
@property (nonatomic, copy, nullable) void (^onTouchScreenEdge)(BOOL isDown, double normX, double normY);

// Virtual Keyboard zero-TCC Feature Report ID 7 injection & 2D physical sensor direct-touch rect
- (BOOL)sendKeyStateMods:(uint8_t)mods keys:(nullable const uint8_t *)keys count:(uint32_t)count;
- (BOOL)sendConsumerTap:(uint16_t)usage;
- (BOOL)clearAllKeys;
- (BOOL)setDirectTouchRectX0:(uint16_t)x0 y0:(uint16_t)y0 x1:(uint16_t)x1 y1:(uint16_t)y1 flags:(uint8_t)flags;
- (BOOL)syncLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg;
- (BOOL)syncSecondaryLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg;
- (BOOL)clearDirectTouchRect;

+ (void)postRemoteCommand:(NSString *)notificationName object:(nullable NSString *)obj;
- (void)syncControlWidgetStateWithKeyboardVisible:(BOOL)kbdVis
                                        alsEnable:(BOOL)als
                                    chargeLimitOn:(BOOL)chgOn
                                   chargeLimitPct:(int32_t)chgPct;

@end

NS_ASSUME_NONNULL_END
