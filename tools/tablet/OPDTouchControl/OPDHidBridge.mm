// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDHidBridge — Zero-TCC IOKit HID Feature Report (0x27c6:0x9969, Vendor 0xFF00)
// + IORegistry Interest Notification + macOS Trackpad Settings bidirectional sync.
// Shares Opd2515TouchGesture.h directly with the kernel driver (Opd2515TouchHid.cpp).

#import "OPDHidBridge.h"
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOKit/hid/IOHIDManager.h>
#import <CoreFoundation/CoreFoundation.h>

#include <dlfcn.h>
#include <math.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>
#include <vector>
#include "Opd2515TouchGesture.h"
#include "Opd2515KbdProto.h"
#include "OPDUnlockCore.h"

extern "C" void opd_reload_control_center(void);

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);
static CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    static SLSSetDisplayRotationFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = (SLSSetDisplayRotationFn)dlsym(h, "SLSSetDisplayRotation");
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(d, deg);
}

static double currentEffectiveScale(CGDirectDisplayID d) {
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return 0.0;
    size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    CGDisplayModeRelease(cur);
    size_t shortSide = w < h ? w : h;
    return shortSide ? (1680.0 / (double)shortSide) : 0.0;
}

static void preserveHiDPIScale(CGDirectDisplayID d, double targetEff) {
    if (targetEff <= 0.5) return;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    BOOL landscape = (cw > ch);
    CGDisplayModeRelease(cur);

    size_t shortTarget = (size_t)llround(1680.0 / targetEff);
    size_t longTarget  = (size_t)llround(2520.0 / targetEff);
    size_t tw = landscape ? longTarget : shortTarget;
    size_t th = landscape ? shortTarget : longTarget;
    if (cw == tw && ch == th) return;

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) return;

    CGDisplayModeRef best = NULL;
    double bestDiff = 1e9;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        if (pw != w * 2) continue;
        if ((landscape && w <= h) || (!landscape && h <= w)) continue;
        double diff = fabs((double)w - (double)tw) + fabs((double)h - (double)th);
        if (diff < bestDiff) { bestDiff = diff; best = m; }
    }
    if (best) {
        CGDisplayConfigRef cfg = NULL;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            CGConfigureDisplayWithDisplayMode(cfg, d, best, NULL);
            CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently);
        }
    }
    CFRelease(modes);
}

static uint32_t readCurrentEffectiveScaleMilli(CGDirectDisplayID d) {
    double eff = currentEffectiveScale(d);
    if (eff <= 0.5) return 0u;
    return opd_unlock::clampDisplayScaleMilli((uint32_t)llround(eff * 1000.0));
}

static constexpr const char *kUnlockDaemonSockPath = "/var/run/org.unixnu.opdunlock.sock";

static bool unlockDaemonRpc(const std::string &reqJson, std::string &respJson) {
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 1, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kUnlockDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) { close(fd); return false; }
        off += static_cast<size_t>(w);
    }
    char buf[2048];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 8192) break;
    }
    close(fd);
    return !respJson.empty();
}

static int32_t readCurrentDisplayRotationDeg(void) {
    double r = CGDisplayRotation(CGMainDisplayID());
    return (int32_t)opd2515_kbd::normalizeRotationDeg((int)llround(r));
}

static BOOL isSessionOnConsole(void) {
    NSDictionary *sess = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    if (!sess) return YES;
    NSNumber *onCon = sess[(__bridge NSString *)kCGSessionOnConsoleKey];
    if (!onCon) return YES;
    return onCon.boolValue;
}

typedef void (*CoreDockSendNotifFn)(CFStringRef notification, void *unused);
static void sendCoreDockNotification(CFStringRef notif) {
    static CoreDockSendNotifFn fn = NULL;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/Frameworks/ApplicationServices.framework/ApplicationServices", RTLD_LAZY);
        if (h) fn = (CoreDockSendNotifFn)dlsym(h, "CoreDockSendNotification");
    });
    if (fn && notif) fn(notif, NULL);
}

static NSString *const kDomainApp        = @"org.unixnu.OPDTouchControl";
static NSString *const kDomainMultitouch = @"com.apple.AppleMultitouchTrackpad";
static NSString *const kNotifSetMode        = @"org.unixnu.opdtouch.SetMode";
static NSString *const kNotifTogglePanel    = @"org.unixnu.opdtouch.TogglePanel";
static NSString *const kNotifSetRotation    = @"org.unixnu.opdtouch.SetRotation";
static NSString *const kNotifToggleRotLock  = @"org.unixnu.opdtouch.ToggleRotationLock";
static NSString *const kNotifSetAutoRotate  = @"org.unixnu.opdtouch.SetAutoRotate";
static NSString *const kNotifSetDynVol      = @"org.unixnu.opdtouch.SetDynamicVolume";
static NSString *const kNotifSetRotAnim     = @"org.unixnu.opdtouch.SetRotationAnimation";
static NSString *const kNotifOrientDidChg   = @"org.unixnu.opdtouch.OrientationDidChange";
static NSString *const kStateFilePath       = @"/tmp/opd2515_touch_mode.txt";
static NSString *const kControlStatePath    = @"/tmp/opd2515_control_state.json";
static NSString *const kNotifControlAction  = @"org.unixnu.opdtouch.ControlAction";
static NSString *const kRotStateFilePath    = @"/tmp/opd2515_display_rot.txt";

@implementation OPDTouchBridge {
    IOHIDManagerRef       _hidMgr;
    IOHIDManagerRef       _touchMgr;
    uint32_t              _prevTouchMask;
    double                _lastTouchNormX;
    double                _lastTouchNormY;
    IOHIDDeviceRef        _ctrlDev;
    IOHIDManagerRef       _extKbdMgr;
    NSMutableSet<NSValue *> *_extKbdSet;
    IONotificationPortRef _notifyPort;
    io_object_t           _interestNotif;
    io_service_t          _ctrlService;
    NSTimer              *_pollTimer;

    uint32_t _mode;
    uint32_t _modeSeq;
    uint32_t _lastActionSeq;
    int32_t  _imuOrient;
    uint32_t _imuOrientSeq;
    int32_t  _displayRotDeg;
    uint32_t _displayScaleMilli;
    dispatch_queue_t _displaySyncQueue;
    dispatch_queue_t _hidIoQueue;
    BOOL     _rotationAnimation;
    BOOL     _rotationInFlight;
    BOOL     _hidConnected;
    BOOL     _hasExternalHardwareKeyboard;
    BOOL     _suppressPrefLoop;
    opd2515_touch::GestureConfig _cfg;
}

static void onServiceInterest(void *refcon, io_service_t service, uint32_t messageType, void *messageArgument) {
    (void)service; (void)messageArgument;
    if (messageType == kIOMessageServicePropertyChange) {
        OPDTouchBridge *self = (__bridge OPDTouchBridge *)refcon;
        dispatch_async(dispatch_get_main_queue(), ^{
            [self handleKernelModePropertyChange];
        });
    }
}

static void onHidDeviceMatched(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    [self attachControlDevice:dev];
}

static void onHidDeviceRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (self->_ctrlDev == dev) {
        self->_ctrlDev = NULL;
        self->_hidConnected = NO;
        [self notifyStateChanged];
    }
}

static BOOL isSelfVirtualKeyboard(IOHIDDeviceRef dev) {
    if (!dev) return YES;
    CFTypeRef vidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDVendorIDKey));
    CFTypeRef pidRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductIDKey));
    int vid = 0, pid = 0;
    if (vidRef && CFGetTypeID(vidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)vidRef, kCFNumberIntType, &vid);
    if (pidRef && CFGetTypeID(pidRef) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)pidRef, kCFNumberIntType, &pid);
    if (vid == 0x0627 && pid == 0x0001) return YES;
    // Exclude OPPO Pencil 3 BLE HOGP descriptor (F21 double-tap button, not a typing keyboard).
    if (vid == 0x00d2 && pid == 0x0580) return YES;
    CFTypeRef prodRef = IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey));
    if (prodRef && CFGetTypeID(prodRef) == CFStringGetTypeID()) {
        if (CFStringCompare((CFStringRef)prodRef, CFSTR("OPD2515 Virtual Keyboard"), 0) == kCFCompareEqualTo) {
            return YES;
        }
        CFRange penRange = CFStringFind((CFStringRef)prodRef, CFSTR("OPPO Pencil"), kCFCompareCaseInsensitive);
        if (penRange.location != kCFNotFound) {
            return YES;
        }
    }
    return NO;
}

static void onExtKbdMatched(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self || isSelfVirtualKeyboard(dev)) return;
    [self handleExternalKeyboardDevice:dev added:YES];
}

static void onExtKbdRemoved(void *ctx, IOReturn res, void *sender, IOHIDDeviceRef dev) {
    (void)res; (void)sender;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    if (!self) return;
    [self handleExternalKeyboardDevice:dev added:NO];
}

- (instancetype)init {
    self = [super init];
    if (self) {
        _mode = opd2515_touch::kModeTouch;
        _modeSeq = 0;
        _imuOrient = -1;
        _imuOrientSeq = 0;
        _displayRotDeg = 0;
        _displayScaleMilli = 0u;
        _displaySyncQueue = dispatch_queue_create("org.unixnu.opdtouch.displaysync", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_attr_t hiAttr = dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _hidIoQueue = dispatch_queue_create("org.unixnu.opdtouch.hidio", hiAttr);
        _rotationAnimation = YES;
        _rotationInFlight = NO;
        _cfg = opd2515_touch::defaultGestureConfig();
        _extKbdSet = [NSMutableSet set];
    }
    return self;
}

- (void)start {
    [self loadMacOSTrackpadPreferencesIntoCfg];
    _displayRotDeg = readCurrentDisplayRotationDeg();
    _cfg.displayRotation = (uint8_t)((_displayRotDeg / 90) & 3);
    [self setupIOKitBridge];
    [self setupExternalKeyboardMonitor];
    [self setupDistributedNotifications];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChanged:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];
    [[[NSWorkspace sharedWorkspace] notificationCenter] addObserver:self
                                                           selector:@selector(onSessionDidBecomeActive:)
                                                               name:NSWorkspaceSessionDidBecomeActiveNotification
                                                             object:nil];
    [self pullFromKernelNotify:NO];
    [self pushConfigToKernelWithMode:0];
    [self clearAllKeys];
    [self clearDirectTouchRect];
    [self writeSharedModeState];
    [self writeSharedRotationState];
    [self reconcileDisplayStateFromUnlockDaemon];
    [self checkKernelOrientPropertyAnimated:NO];
    _displayScaleMilli = readCurrentEffectiveScaleMilli(CGMainDisplayID());
    [self syncDisplayStateToUnlockDaemon];
    [self notifyStateChanged];

    __weak __typeof__(self) weakSelf = self;
    _pollTimer = [NSTimer scheduledTimerWithTimeInterval:2.0 repeats:YES block:^(NSTimer * _Nonnull t) {
        (void)t;
        OPDTouchBridge *s = weakSelf;
        if (!s) return;
        if (!s->_hidConnected) [s reconnectIOKitIfNeeded];
        [s pollKernelModeAndPrefsLight];
    }];
}

- (void)stop {
    [self clearAllKeys];
    [self clearDirectTouchRect];
    [_pollTimer invalidate];
    _pollTimer = nil;
    [[NSNotificationCenter defaultCenter] removeObserver:self];
    [[[NSWorkspace sharedWorkspace] notificationCenter] removeObserver:self];
    [[NSDistributedNotificationCenter defaultCenter] removeObserver:self];
    if (_interestNotif) { IOObjectRelease(_interestNotif); _interestNotif = 0; }
    if (_ctrlService)   { IOObjectRelease(_ctrlService); _ctrlService = 0; }
    if (_notifyPort)    { IONotificationPortDestroy(_notifyPort); _notifyPort = NULL; }
    if (_extKbdMgr)     { IOHIDManagerClose(_extKbdMgr, kIOHIDOptionsTypeNone); CFRelease(_extKbdMgr); _extKbdMgr = NULL; }
    [_extKbdSet removeAllObjects];
    if (_touchMgr)      { IOHIDManagerClose(_touchMgr, kIOHIDOptionsTypeNone); CFRelease(_touchMgr); _touchMgr = NULL; }
    if (_hidMgr)        { IOHIDManagerClose(_hidMgr, kIOHIDOptionsTypeNone); CFRelease(_hidMgr); _hidMgr = NULL; }
}

- (void)refreshNow {
    [self loadMacOSTrackpadPreferencesIntoCfg];
    [self pullFromKernelNotify:NO];
    [self notifyStateChanged];
}

// -----------------------------------------------------------------------------
// Property accessors
// -----------------------------------------------------------------------------
- (uint32_t)mode                { return _mode; }
- (uint32_t)modeSeq             { return _modeSeq; }
- (BOOL)hidConnected            { return _hidConnected; }
- (BOOL)hasExternalHardwareKeyboard { return _hasExternalHardwareKeyboard; }
- (double)trackingScale         { return opd2515_touch::gainQ4ToMacosTrackingScale(opd2515_touch::encodeGainQ4(_cfg)); }
- (double)gainMultiplier        { return (double)opd2515_touch::encodeGainQ4(_cfg) / 16.0; }
- (double)scrollScale           { return opd2515_touch::scrollStepPxToMacosScrollScale((uint8_t)_cfg.scrollStepPx); }
- (int32_t)scrollStepPx         { return _cfg.scrollStepPx; }
- (BOOL)naturalScroll           { return _cfg.naturalScroll; }
- (BOOL)tapToClick              { return _cfg.enableTapToClick; }
- (BOOL)twoFingerRightClick     { return _cfg.enableTwoFingerRightClick; }
- (BOOL)tapDrag                 { return _cfg.enableTapDrag; }
- (BOOL)inertiaScroll           { return _cfg.enableInertiaScroll; }
- (BOOL)threeFingerVert         { return _cfg.enableThreeFingerVert; }
- (BOOL)threeFingerHoriz        { return _cfg.enableThreeFingerHoriz; }
- (BOOL)fourFingerToggle          { return _cfg.enableFourFingerToggle; }
- (BOOL)edgeFilter                { return _cfg.enableEdgeFilter; }
- (BOOL)threeFingerDrag           { return _cfg.enableThreeFingerDrag; }
- (BOOL)threeFingerLookup         { return _cfg.enableThreeFingerLookup; }
- (BOOL)twoFingerPinch            { return _cfg.enableTwoFingerPinch; }
- (BOOL)dragLock                  { return _cfg.enableDragLock; }
- (uint8_t)cornerSecondaryClick   { return _cfg.cornerSecondaryClick; }
- (BOOL)swipeNav                  { return _cfg.enableSwipeNav; }
- (BOOL)fourFingerVert            { return _cfg.enableFourFingerVert; }
- (BOOL)fourFingerHoriz           { return _cfg.enableFourFingerHoriz; }
- (BOOL)rightEdgeNotif            { return _cfg.enableRightEdgeNotif; }
- (BOOL)showDesktopPinch          { return _cfg.enableShowDesktopPinch; }
- (BOOL)smartZoom                 { return _cfg.enableSmartZoom; }
- (BOOL)fourFingerSingleTapToggle { return _cfg.fourFingerSingleTapToggle; }
- (int32_t)displayRotationDeg     { return _displayRotDeg; }
- (BOOL)autoRotateEnable          { return _cfg.autoRotateEnable; }
- (BOOL)rotationLocked            { return _cfg.rotationLocked; }
- (BOOL)dynamicVolumeKeys         { return _cfg.dynamicVolumeKeys; }
- (BOOL)rotationAnimation         { return _rotationAnimation; }
- (int32_t)imuOrient              { return _imuOrient; }
- (uint32_t)imuOrientSeq          { return _imuOrientSeq; }

- (void)notifyStateChanged {
    if (self.onStateChanged) self.onStateChanged();
}

- (void)notifyModeSwitched:(uint32_t)m {
    opd_reload_control_center();
    if (self.onModeSwitched) self.onModeSwitched(m);
}

// -----------------------------------------------------------------------------
// Mutators (UI -> Kernel HID + macOS Trackpad Settings defaults)
// -----------------------------------------------------------------------------
- (void)setTouchMode:(uint32_t)newMode {
    if (newMode < 1u || newMode > 4u) return;
    [self pushConfigToKernelWithMode:newMode];
}

- (void)toggleTouchTrackpadMode {
    uint32_t nxt = (_mode == opd2515_touch::kModeTrackpad)
                       ? opd2515_touch::kModeTouch
                       : opd2515_touch::kModeTrackpad;
    [self pushConfigToKernelWithMode:nxt];
}

- (void)commitConfigChange {
    _cfg.enableThreeFinger = (_cfg.enableThreeFingerVert || _cfg.enableThreeFingerHoriz);
    [self pushConfigToKernelWithMode:0];
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)setTrackingScaleValue:(double)scaling {
    _cfg.gainNum = opd2515_touch::macosTrackingScaleToGainQ4(scaling);
    _cfg.gainDen = 16;
    [self commitConfigChange];
}

- (void)setScrollScaleValue:(double)scrolling {
    _cfg.scrollStepPx = opd2515_touch::macosScrollScaleToStepPx(scrolling);
    [self commitConfigChange];
}

- (void)setNaturalScrollValue:(BOOL)v        { _cfg.naturalScroll = v; [self commitConfigChange]; }
- (void)setTapToClickValue:(BOOL)v           { _cfg.enableTapToClick = v; [self commitConfigChange]; }
- (void)setTwoFingerRightClickValue:(BOOL)v  { _cfg.enableTwoFingerRightClick = v; [self commitConfigChange]; }
- (void)setTapDragValue:(BOOL)v              { _cfg.enableTapDrag = v; [self commitConfigChange]; }
- (void)setInertiaScrollValue:(BOOL)v        { _cfg.enableInertiaScroll = v; [self commitConfigChange]; }
- (void)setThreeFingerVertValue:(BOOL)v      { _cfg.enableThreeFingerVert = v; [self commitConfigChange]; }
- (void)setThreeFingerHorizValue:(BOOL)v     { _cfg.enableThreeFingerHoriz = v; [self commitConfigChange]; }
- (void)setFourFingerToggleValue:(BOOL)v          { _cfg.enableFourFingerToggle = v; [self commitConfigChange]; }
- (void)setEdgeFilterValue:(BOOL)v                { _cfg.enableEdgeFilter = v; [self commitConfigChange]; }
- (void)setThreeFingerDragValue:(BOOL)v           { _cfg.enableThreeFingerDrag = v; [self commitConfigChange]; }
- (void)setThreeFingerLookupValue:(BOOL)v         { _cfg.enableThreeFingerLookup = v; [self commitConfigChange]; }
- (void)setTwoFingerPinchValue:(BOOL)v            { _cfg.enableTwoFingerPinch = v; [self commitConfigChange]; }
- (void)setDragLockValue:(BOOL)v                  { _cfg.enableDragLock = v; [self commitConfigChange]; }
- (void)setCornerSecondaryClickValue:(uint8_t)v   { _cfg.cornerSecondaryClick = (v <= 2u ? v : 0u); [self commitConfigChange]; }
- (void)setSwipeNavValue:(BOOL)v                  { _cfg.enableSwipeNav = v; [self commitConfigChange]; }
- (void)setFourFingerVertValue:(BOOL)v            { _cfg.enableFourFingerVert = v; [self commitConfigChange]; }
- (void)setFourFingerHorizValue:(BOOL)v           { _cfg.enableFourFingerHoriz = v; [self commitConfigChange]; }
- (void)setRightEdgeNotifValue:(BOOL)v            { _cfg.enableRightEdgeNotif = v; [self commitConfigChange]; }
- (void)setShowDesktopPinchValue:(BOOL)v          { _cfg.enableShowDesktopPinch = v; [self commitConfigChange]; }
- (void)setSmartZoomValue:(BOOL)v                 { _cfg.enableSmartZoom = v; [self commitConfigChange]; }
- (void)setFourFingerSingleTapToggleValue:(BOOL)v { _cfg.fourFingerSingleTapToggle = v; [self commitConfigChange]; }

- (void)resetDefaults {
    uint8_t keepRot = _cfg.displayRotation;
    _cfg = opd2515_touch::defaultGestureConfig();
    _cfg.displayRotation = keepRot;
    _rotationAnimation = YES;
    [self commitConfigChange];
}

- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser {
    [self setDisplayRotationDeg:deg fromUser:fromUser animated:_rotationAnimation];
}

- (void)setDisplayRotationDeg:(int32_t)deg fromUser:(BOOL)fromUser animated:(BOOL)animated {
    if (!isSessionOnConsole()) return;
    int32_t norm = (int32_t)opd2515_kbd::normalizeRotationDeg((int)deg);
    if (_rotationInFlight) return;
    int32_t cur = readCurrentDisplayRotationDeg();
    if (norm == cur && norm == _displayRotDeg) {
        _cfg.displayRotation = (uint8_t)((norm / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        return;
    }

    _rotationInFlight = YES;
    double savedScale = currentEffectiveScale(CGMainDisplayID());
    if (self.onBeforeDisplayRotation) {
        self.onBeforeDisplayRotation(norm);
    }

    __weak __typeof__(self) weakSelf = self;
    void (^commit)(void) = ^{
        OPDTouchBridge *s = weakSelf;
        if (!s) return;
        if (!isSessionOnConsole()) {
            s->_rotationInFlight = NO;
            return;
        }
        CGDirectDisplayID d = CGMainDisplayID();
        CGError err = callSLSSetDisplayRotation(d, (uint32_t)norm);
        if (err == kCGErrorSuccess) {
            if (savedScale > 0.5) {
                preserveHiDPIScale(d, savedScale);
            }
            s->_displayRotDeg = readCurrentDisplayRotationDeg();
            s->_displayScaleMilli = readCurrentEffectiveScaleMilli(d);
            s->_cfg.displayRotation = (uint8_t)((s->_displayRotDeg / 90) & 3);
            [s pushConfigToKernelWithMode:0];
            [s writeSharedRotationState];
            [s syncDisplayStateToUnlockDaemon];
            [s postOrientationDidChange];
            [s notifyStateChanged];
            if (s.onOrientationHUD) {
                s.onOrientationHUD(s->_displayRotDeg, s->_cfg.rotationLocked, NO);
            }
        }
        s->_rotationInFlight = NO;
    };

    if (animated && self.onRotationWillChange) {
        self.onRotationWillChange(norm, commit);
    } else {
        commit();
    }
    (void)fromUser;
}

- (void)setAutoRotateEnableValue:(BOOL)v {
    _cfg.autoRotateEnable = v;
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
    if (v && !_cfg.rotationLocked && _imuOrient >= 0 && _imuOrient <= 3) {
        int32_t targetDeg = _imuOrient * 90;
        if (targetDeg != _displayRotDeg) {
            [self setDisplayRotationDeg:targetDeg fromUser:NO];
        }
    }
}

- (void)setRotationLockedValue:(BOOL)v {
    if (_cfg.rotationLocked == v) return;
    _cfg.rotationLocked = v;
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
    if (self.onOrientationHUD) {
        self.onOrientationHUD(_displayRotDeg, v, YES);
    }
    if (!v && _cfg.autoRotateEnable && _imuOrient >= 0 && _imuOrient <= 3) {
        int32_t targetDeg = _imuOrient * 90;
        if (targetDeg != _displayRotDeg) {
            [self setDisplayRotationDeg:targetDeg fromUser:NO];
        }
    }
}

- (void)toggleRotationLock {
    [self setRotationLockedValue:!_cfg.rotationLocked];
}

- (void)setDynamicVolumeKeysValue:(BOOL)v {
    _cfg.dynamicVolumeKeys = v;
    [self commitConfigChange];
    [self syncDisplayStateToUnlockDaemon];
}

- (void)setRotationAnimationValue:(BOOL)v {
    _rotationAnimation = v;
    [self saveCfgToMacOSTrackpadPreferences];
    [self notifyStateChanged];
}

- (void)onSessionDidBecomeActive:(NSNotification *)note {
    (void)note;
    _rotationInFlight = NO;
    __weak __typeof__(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(160 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        OPDTouchBridge *s = weakSelf;
        if (!s || !isSessionOnConsole()) return;
        int32_t nowDeg = readCurrentDisplayRotationDeg();
        if (nowDeg != s->_displayRotDeg) {
            s->_displayRotDeg = nowDeg;
            s->_cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
            [s pushConfigToKernelWithMode:0];
            [s writeSharedRotationState];
            [s postOrientationDidChange];
            [s notifyStateChanged];
        }
        // Reconcile locked/fixed desktop orientation first, then live IMU without a blur curtain
        [s reconcileDisplayStateFromUnlockDaemon];
        [s checkKernelOrientPropertyAnimated:NO];
        s->_displayScaleMilli = readCurrentEffectiveScaleMilli(CGMainDisplayID());
        [s syncDisplayStateToUnlockDaemon];
    });
}

- (void)onScreenParametersChanged:(NSNotification *)note {
    (void)note;
    if (!isSessionOnConsole()) return;
    int32_t nowDeg = readCurrentDisplayRotationDeg();
    uint32_t nowScale = readCurrentEffectiveScaleMilli(CGMainDisplayID());
    BOOL changed = (nowDeg != _displayRotDeg) || (nowScale != 0u && nowScale != _displayScaleMilli);
    if (nowDeg != _displayRotDeg) {
        _displayRotDeg = nowDeg;
        _cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        [self postOrientationDidChange];
        [self notifyStateChanged];
    }
    if (nowScale != 0u) _displayScaleMilli = nowScale;
    if (changed) {
        [self syncDisplayStateToUnlockDaemon];
    }
}

- (void)syncDisplayStateToUnlockDaemon {
    if (!isSessionOnConsole() || !_displaySyncQueue) return;
    int32_t liveDeg = readCurrentDisplayRotationDeg();
    uint32_t rotDeg = opd_unlock::normalizeDisplayRotationDeg((int)liveDeg);
    uint32_t scaleMilli = readCurrentEffectiveScaleMilli(CGMainDisplayID());
    if (scaleMilli == 0u) scaleMilli = _displayScaleMilli;
    BOOL autoRot = _cfg.autoRotateEnable;
    BOOL locked  = _cfg.rotationLocked;
    BOOL dynVol  = _cfg.dynamicVolumeKeys;

    dispatch_async(_displaySyncQueue, ^{
        std::string req = "{\"cmd\":\"sync_display_state\",\"rotationDeg\":" + std::to_string(rotDeg) +
                          ",\"scaleMilli\":" + std::to_string(scaleMilli) +
                          ",\"autoRotateEnable\":" + (autoRot ? "true" : "false") +
                          ",\"rotationLocked\":" + (locked ? "true" : "false") +
                          ",\"dynamicVolumeKeys\":" + (dynVol ? "true" : "false") + "}";
        std::string resp;
        (void)unlockDaemonRpc(req, resp);
    });
}

- (void)reconcileDisplayStateFromUnlockDaemon {
    if (!isSessionOnConsole()) return;
    std::string resp;
    if (!unlockDaemonRpc("{\"cmd\":\"get_display_state\"}", resp)) return;
    bool present = false;
    if (!opd_unlock::json_detail::findJsonBool(resp, "present", present) || !present) return;
    opd_unlock::DisplayAlignState saved;
    if (!opd_unlock::parseDisplayStateJson(resp, saved)) return;

    // Respect desktop's authoritative user defaults for lock/autoRotate while honoring saved rotationDeg
    saved.autoRotateEnable  = _cfg.autoRotateEnable ? true : false;
    saved.rotationLocked    = _cfg.rotationLocked ? true : false;
    saved.dynamicVolumeKeys = _cfg.dynamicVolumeKeys ? true : false;

    CGDirectDisplayID d = CGMainDisplayID();
    int32_t curDeg = readCurrentDisplayRotationDeg();
    if (opd_unlock::shouldReconcileDesktopOnResume(saved, curDeg)) {
        [self setDisplayRotationDeg:(int32_t)saved.rotationDeg fromUser:NO animated:NO];
    }
    if (saved.scaleMilli >= 1000u) {
        uint32_t curScale = readCurrentEffectiveScaleMilli(d);
        int32_t diff = (int32_t)curScale - (int32_t)saved.scaleMilli;
        if (curScale > 0u && (diff > 25 || diff < -25)) {
            preserveHiDPIScale(d, (double)saved.scaleMilli / 1000.0);
        }
    }
}

- (void)postOrientationDidChange {
    NSString *degStr = [NSString stringWithFormat:@"%d", _displayRotDeg];
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:kNotifOrientDidChg
                      object:degStr
                    userInfo:@{ @"rotation": @(_displayRotDeg), @"locked": @(_cfg.rotationLocked) }
          deliverImmediately:YES];
}

- (void)writeSharedRotationState {
    NSString *txt = [NSString stringWithFormat:@"%d %d %d %d %d\n",
                     _displayRotDeg,
                     _cfg.autoRotateEnable ? 1 : 0,
                     _cfg.rotationLocked ? 1 : 0,
                     _cfg.dynamicVolumeKeys ? 1 : 0,
                     _imuOrient];
    [txt writeToFile:kRotStateFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

+ (void)postRemoteCommand:(NSString *)notificationName object:(nullable NSString *)obj {
    [[NSDistributedNotificationCenter defaultCenter]
        postNotificationName:notificationName object:obj userInfo:nil deliverImmediately:YES];
}

static void onTouchScreenReport(void *ctx, IOReturn result, void *sender,
                                IOHIDReportType type, uint32_t reportID,
                                uint8_t *report, CFIndex length) {
    (void)result; (void)sender; (void)type;
    if (reportID != 1u || !report || length < (CFIndex)opd2515_touch::kTouchReportLen) return;
    OPDTouchBridge *self = (__bridge OPDTouchBridge *)ctx;
    [self handleRawTouchReport:report length:(size_t)length];
}

// -----------------------------------------------------------------------------
// IOKit HID Feature Report (0x27c6:0x9969 Vendor 0xFF00) & Interest Notification
// -----------------------------------------------------------------------------
- (void)handleRawTouchReport:(const uint8_t *)report length:(size_t)length {
    (void)length;
    uint32_t mask = 0u;
    int32_t firstX = 0, firstY = 0;
    BOOL haveFirst = NO;
    for (uint32_t i = 0u; i < opd2515_touch::kMaxContacts; ++i) {
        const uint8_t *slot = report + 1u + i * opd2515_touch::kTouchSlotBytes;
        const uint8_t flags = slot[0];
        if ((flags & opd2515_touch::kFlagTip) != 0u) {
            mask |= (1u << i);
            if (!haveFirst) {
                firstX = (int32_t)((uint16_t)slot[2] | ((uint16_t)slot[3] << 8));
                firstY = (int32_t)((uint16_t)slot[4] | ((uint16_t)slot[5] << 8));
                haveFirst = YES;
            }
        }
    }
    const uint32_t prev = _prevTouchMask;
    _prevTouchMask = mask;
    if (prev == 0u && mask != 0u && (mask & (mask - 1u)) == 0u && haveFirst) {
        int rotDeg = (int)llround(CGDisplayRotation(CGMainDisplayID()));
        uint8_t rot = (uint8_t)(((rotDeg / 90) % 4 + 4) % 4);
        int32_t lx = 0, ly = 0, maxX = opd2515_touch::kPanelMaxX, maxY = opd2515_touch::kPanelMaxY;
        opd2515_touch::physToLogicalPx(firstX, firstY, rot, lx, ly);
        opd2515_touch::logicalBoundsForRotation(rot, maxX, maxY);
        _lastTouchNormX = (maxX > 0) ? ((double)lx / (double)maxX) : 0.0;
        _lastTouchNormY = (maxY > 0) ? ((double)ly / (double)maxY) : 0.0;
        void (^cb)(BOOL, double, double) = self.onTouchScreenEdge;
        if (cb) cb(YES, _lastTouchNormX, _lastTouchNormY);
    } else if (prev != 0u && mask == 0u) {
        void (^cb)(BOOL, double, double) = self.onTouchScreenEdge;
        if (cb) cb(NO, _lastTouchNormX, _lastTouchNormY);
    }
}

- (void)setupIOKitBridge {
    _touchMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (_touchMgr) {
        NSDictionary *tMatch = @{
            @(kIOHIDVendorIDKey):  @(0x27c6),
            @(kIOHIDProductIDKey): @(0x9966),
        };
        IOHIDManagerSetDeviceMatching(_touchMgr, (__bridge CFDictionaryRef)tMatch);
        IOHIDManagerRegisterInputReportCallback(_touchMgr, onTouchScreenReport, (__bridge void *)self);
        IOHIDManagerScheduleWithRunLoop(_touchMgr, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        IOHIDManagerOpen(_touchMgr, kIOHIDOptionsTypeNone);
    }
    _hidMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (_hidMgr) {
        NSDictionary *match = @{
            @(kIOHIDVendorIDKey):  @(0x27c6),
            @(kIOHIDProductIDKey): @(0x9969),
        };
        IOHIDManagerSetDeviceMatching(_hidMgr, (__bridge CFDictionaryRef)match);
        IOHIDManagerRegisterDeviceMatchingCallback(_hidMgr, onHidDeviceMatched, (__bridge void *)self);
        IOHIDManagerRegisterDeviceRemovalCallback(_hidMgr, onHidDeviceRemoved, (__bridge void *)self);
        IOHIDManagerScheduleWithRunLoop(_hidMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
        IOHIDManagerOpen(_hidMgr, kIOHIDOptionsTypeNone);

        CFSetRef devs = IOHIDManagerCopyDevices(_hidMgr);
        if (devs) {
            if (CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4];
                CFSetGetValues(devs, (const void **)arr);
                [self attachControlDevice:arr[0]];
            }
            CFRelease(devs);
        }
    }
    [self attachIORegistryInterest];
}

- (void)attachControlDevice:(IOHIDDeviceRef)dev {
    if (!dev) return;
    _ctrlDev = dev;
    IOReturn rc = IOHIDDeviceOpen(_ctrlDev, kIOHIDOptionsTypeNone);
    _hidConnected = (rc == kIOReturnSuccess || rc == kIOReturnExclusiveAccess);
    if (_hidConnected) {
        [self pullFromKernelNotify:NO];
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)attachIORegistryInterest {
    if (_interestNotif) return;
    CFMutableDictionaryRef matching = IOServiceMatching("Opd2515TouchHid");
    if (!matching) return;
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != KERN_SUCCESS) return;

    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFNumberRef pid = (CFNumberRef)IORegistryEntryCreateCFProperty(svc, CFSTR("ProductID"), kCFAllocatorDefault, 0);
        int pidVal = 0;
        if (pid && CFGetTypeID(pid) == CFNumberGetTypeID()) {
            CFNumberGetValue(pid, kCFNumberIntType, &pidVal);
        }
        if (pid) CFRelease(pid);
        if (pidVal == 0x9969) {
            _ctrlService = svc;
            break;
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);

    if (_ctrlService) {
        _notifyPort = IONotificationPortCreate(kIOMainPortDefault);
        if (_notifyPort) {
            CFRunLoopAddSource(CFRunLoopGetMain(), IONotificationPortGetRunLoopSource(_notifyPort), kCFRunLoopDefaultMode);
            IOServiceAddInterestNotification(_notifyPort, _ctrlService, kIOGeneralInterest,
                                             onServiceInterest, (__bridge void *)self, &_interestNotif);
        }
    }
}

- (void)reconnectIOKitIfNeeded {
    if (!_ctrlService) [self attachIORegistryInterest];
    if (_hidMgr && !_ctrlDev) {
        CFSetRef devs = IOHIDManagerCopyDevices(_hidMgr);
        if (devs) {
            if (CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4];
                CFSetGetValues(devs, (const void **)arr);
                [self attachControlDevice:arr[0]];
            }
            CFRelease(devs);
        }
    }
}

- (BOOL)readKernelModeFromIORegistry:(uint32_t *)outMode seq:(uint32_t *)outSeq {
    if (!_ctrlService) return NO;
    CFNumberRef mRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515TouchMode"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515TouchModeSeq"), kCFAllocatorDefault, 0);
    BOOL ok = NO;
    if (mRef && CFGetTypeID(mRef) == CFNumberGetTypeID()) {
        uint32_t m = 0, s = 0;
        CFNumberGetValue(mRef, kCFNumberSInt32Type, &m);
        if (sRef && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
            CFNumberGetValue(sRef, kCFNumberSInt32Type, &s);
        }
        if (outMode) *outMode = m;
        if (outSeq)  *outSeq = s;
        ok = (m >= 1 && m <= 4);
    }
    if (mRef) CFRelease(mRef);
    if (sRef) CFRelease(sRef);
    return ok;
}

- (void)checkKernelGestureAction {
    if (!_ctrlService) return;
    CFNumberRef aRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureAction"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515GestureActionSeq"), kCFAllocatorDefault, 0);
    if (aRef && sRef && CFGetTypeID(aRef) == CFNumberGetTypeID() && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
        uint32_t act = 0, seq = 0;
        CFNumberGetValue(aRef, kCFNumberSInt32Type, &act);
        CFNumberGetValue(sRef, kCFNumberSInt32Type, &seq);
        if (seq != 0u && seq != _lastActionSeq) {
            BOOL hadPrev = (_lastActionSeq != 0u);
            _lastActionSeq = seq;
            if (hadPrev || seq >= 1u) {
                if (act == opd2515_touch::kGestKeyShowDesktop) {
                    sendCoreDockNotification(CFSTR("com.apple.showdesktop.awake"));
                } else if (act == opd2515_touch::kGestKeyLaunchpad) {
                    sendCoreDockNotification(CFSTR("com.apple.launchpad.toggle"));
                } else if (act == opd2515_touch::kGestKeyToggleKeyboard) {
                    if (self.onToggleKeyboardRequested) self.onToggleKeyboardRequested();
                } else if (act == opd2515_touch::kGestKeyControlCenter) {
                    if (self.onTogglePanelRequested) self.onTogglePanelRequested();
                } else if (act == opd2515_touch::kGestKeyLockScreen) {
                    if (self.onLockScreenRequested) self.onLockScreenRequested();
                }
            }
        }
    }
    if (aRef) CFRelease(aRef);
    if (sRef) CFRelease(sRef);
}

- (void)checkKernelOrientProperty {
    [self checkKernelOrientPropertyAnimated:_rotationAnimation];
}

- (void)checkKernelOrientPropertyAnimated:(BOOL)animated {
    if (!_ctrlService) return;
    // Never trigger SLSSetDisplayRotation / transition windows while off-console (lockscreen/loginwindow)
    if (!isSessionOnConsole()) return;
    CFNumberRef oRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515Orient"), kCFAllocatorDefault, 0);
    CFNumberRef sRef = (CFNumberRef)IORegistryEntryCreateCFProperty(_ctrlService, CFSTR("Opd2515OrientSeq"), kCFAllocatorDefault, 0);
    if (oRef && sRef && CFGetTypeID(oRef) == CFNumberGetTypeID() && CFGetTypeID(sRef) == CFNumberGetTypeID()) {
        int32_t o = -1;
        uint32_t seq = 0u;
        CFNumberGetValue(oRef, kCFNumberSInt32Type, &o);
        CFNumberGetValue(sRef, kCFNumberSInt32Type, &seq);
        BOOL valid = (o >= 0 && o <= 3);
        BOOL seqChanged = (seq != 0u && seq != _imuOrientSeq);
        BOOL needsReconcile = (valid && _cfg.autoRotateEnable && !_cfg.rotationLocked &&
                               !animated && (o * 90) != _displayRotDeg);
        if (seqChanged || needsReconcile) {
            _imuOrient = o;
            if (seq != 0u) _imuOrientSeq = seq;
            _cfg.imuValid = valid;
            _cfg.imuOrient = valid ? (uint8_t)o : 0u;
            [self writeSharedRotationState];
            [self notifyStateChanged];
            if (_cfg.imuValid && _cfg.autoRotateEnable && !_cfg.rotationLocked) {
                int32_t targetDeg = o * 90;
                if (targetDeg != _displayRotDeg) {
                    [self setDisplayRotationDeg:targetDeg fromUser:NO animated:animated];
                }
            }
        }
    }
    if (oRef) CFRelease(oRef);
    if (sRef) CFRelease(sRef);
}

- (void)handleKernelModePropertyChange {
    [self checkKernelGestureAction];
    [self checkKernelOrientProperty];
    uint32_t newMode = _mode, newSeq = _modeSeq;
    if ([self readKernelModeFromIORegistry:&newMode seq:&newSeq]) {
        BOOL changed = (newMode != _mode) || (newSeq != _modeSeq && _modeSeq != 0);
        _mode = newMode;
        _modeSeq = newSeq;
        if (changed) {
            [self writeSharedModeState];
            [self notifyStateChanged];
            [self notifyModeSwitched:_mode];
        }
    }
}

- (BOOL)pullFromKernelNotify:(BOOL)shouldNotify {
    if (_ctrlDev) {
        uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {0};
        CFIndex len = sizeof(buf);
        IOReturn rc = IOHIDDeviceGetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                           opd2515_touch::kTouchCtrlReportId, buf, &len);
        if (rc == kIOReturnSuccess) {
            uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
            if (len >= (CFIndex)sizeof(pkt)) {
                memcpy(pkt, buf, sizeof(pkt));
            } else if (len == (CFIndex)(sizeof(pkt) - 1)) {
                pkt[0] = opd2515_touch::kTouchCtrlReportId;
                memcpy(pkt + 1, buf, sizeof(pkt) - 1);
            }
            opd2515_touch::TouchControlDecoded dec = {};
            if (opd2515_touch::decodeTouchControlReport(pkt, _cfg, dec)) {
                BOOL modeChanged = (dec.mode != _mode) && (_modeSeq != 0);
                _mode = dec.mode;
                _modeSeq = dec.modeSeq;
                [self writeSharedModeState];
                if (modeChanged && shouldNotify) [self notifyModeSwitched:_mode];
                return YES;
            }
        }
    }
    uint32_t m = _mode, s = _modeSeq;
    if ([self readKernelModeFromIORegistry:&m seq:&s]) {
        BOOL modeChanged = (m != _mode) && (_modeSeq != 0);
        _mode = m;
        _modeSeq = s;
        [self writeSharedModeState];
        if (modeChanged && shouldNotify) [self notifyModeSwitched:_mode];
        return YES;
    }
    return NO;
}

- (BOOL)pushConfigToKernelWithMode:(uint32_t)newMode {
    if (!_ctrlDev) return NO;
    uint8_t mask = opd2515_touch::kCtrlApplyConfig | opd2515_touch::kCtrlApplyRotation;
    uint32_t targetMode = _mode;
    if (newMode >= 1u && newMode <= 4u) {
        mask |= opd2515_touch::kCtrlApplyMode;
        targetMode = newMode;
    }
    uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {0};
    opd2515_touch::encodeTouchControlReport(targetMode, _modeSeq, _cfg, mask, pkt);
    IOReturn rc = IOHIDDeviceSetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                       opd2515_touch::kTouchCtrlReportId, pkt, sizeof(pkt));
    if (rc != kIOReturnSuccess) {
        rc = IOHIDDeviceSetReport(_ctrlDev, kIOHIDReportTypeFeature,
                                  opd2515_touch::kTouchCtrlReportId, pkt + 1, sizeof(pkt) - 1);
    }
    if (rc == kIOReturnSuccess && newMode >= 1u && newMode <= 4u) {
        BOOL changed = (newMode != _mode);
        _mode = newMode;
        [self writeSharedModeState];
        [self notifyStateChanged];
        if (changed) [self notifyModeSwitched:_mode];
    }
    return (rc == kIOReturnSuccess);
}

// -----------------------------------------------------------------------------
// Virtual Keyboard Feature Report ID 7 (Zero-TCC 6KRO + Consumer + 2D DirectRect)
// Stage 1 (P0): Offloaded to dedicated QOS_CLASS_USER_INTERACTIVE serial queue so
// IOHIDDeviceSetReport Mach traps NEVER stall @MainActor / 120 Hz UI rendering!
// -----------------------------------------------------------------------------
- (BOOL)sendKbdInjectPacket:(const uint8_t[opd2515_kbd::kKbdInjectReportLen])pkt {
    if (!_ctrlDev) {
        [self reconnectIOKitIfNeeded];
        if (!_ctrlDev) return NO;
    }
    IOHIDDeviceRef dev = _ctrlDev;
    CFRetain(dev);
    NSData *payload = [NSData dataWithBytes:pkt length:opd2515_kbd::kKbdInjectReportLen];
    dispatch_async(_hidIoQueue, ^{
        const uint8_t *bytes = (const uint8_t *)payload.bytes;
        IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                           opd2515_kbd::kKbdInjectReportId,
                                           bytes, opd2515_kbd::kKbdInjectReportLen);
        if (rc != kIOReturnSuccess) {
            (void)IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature,
                                       opd2515_kbd::kKbdInjectReportId,
                                       bytes + 1, opd2515_kbd::kKbdInjectReportLen - 1);
        }
        CFRelease(dev);
    });
    return YES;
}

- (BOOL)sendKeyStateMods:(uint8_t)mods keys:(nullable const uint8_t *)keys count:(uint32_t)count {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdSetKeyState(mods, keys, count, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)sendConsumerTap:(uint16_t)usage {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdConsumerTap(usage, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)clearAllKeys {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::encodeKbdClearAll(pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)setDirectTouchRectX0:(uint16_t)x0 y0:(uint16_t)y0 x1:(uint16_t)x1 y1:(uint16_t)y1 flags:(uint8_t)flags {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {0};
    opd2515_kbd::KbdDirectRect r = { x0, y0, x1, y1 };
    opd2515_kbd::encodeKbdSetDirectRect(r, flags, pkt);
    return [self sendKbdInjectPacket:pkt];
}

- (BOOL)syncLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    if (NSIsEmptyRect(panelFrame) || screenFrame.size.width <= 1.0 || screenFrame.size.height <= 1.0) {
        return [self clearDirectTouchRect];
    }
    // Convert AppKit bottom-left origin coordinates to Quartz/GT9966 top-down normalized [0..1]
    opd2515_kbd::NormRect nr;
    nr.x0 = (panelFrame.origin.x - screenFrame.origin.x) / screenFrame.size.width;
    nr.x1 = (NSMaxX(panelFrame) - screenFrame.origin.x) / screenFrame.size.width;
    nr.y0 = (NSMaxY(screenFrame) - NSMaxY(panelFrame)) / screenFrame.size.height;
    nr.y1 = (NSMaxY(screenFrame) - panelFrame.origin.y) / screenFrame.size.height;

    opd2515_kbd::KbdDirectRect sr = opd2515_kbd::logicalRectToSensorRect(nr, (int)rotationDeg);
    uint8_t rotCode = (uint8_t)(opd2515_kbd::normalizeRotationDeg((int)rotationDeg) / 90);
    return [self setDirectTouchRectX0:sr.x0 y0:sr.y0 x1:sr.x1 y1:sr.y1 flags:rotCode];
}

- (BOOL)syncSecondaryLogicalPanelFrame:(NSRect)panelFrame inScreenFrame:(NSRect)screenFrame rotationDeg:(int32_t)rotationDeg {
    if (NSIsEmptyRect(panelFrame) || screenFrame.size.width <= 1.0 || screenFrame.size.height <= 1.0) {
        return [self setDirectTouchRectX0:0 y0:0 x1:0 y1:0 flags:opd2515_kbd::kKbdRectFlagSecondary];
    }
    opd2515_kbd::NormRect nr;
    nr.x0 = (panelFrame.origin.x - screenFrame.origin.x) / screenFrame.size.width;
    nr.x1 = (NSMaxX(panelFrame) - screenFrame.origin.x) / screenFrame.size.width;
    nr.y0 = (NSMaxY(screenFrame) - NSMaxY(panelFrame)) / screenFrame.size.height;
    nr.y1 = (NSMaxY(screenFrame) - panelFrame.origin.y) / screenFrame.size.height;
    opd2515_kbd::KbdDirectRect sr = opd2515_kbd::logicalRectToSensorRect(nr, (int)rotationDeg);
    uint8_t rotCode = (uint8_t)(opd2515_kbd::normalizeRotationDeg((int)rotationDeg) / 90) | opd2515_kbd::kKbdRectFlagSecondary;
    return [self setDirectTouchRectX0:sr.x0 y0:sr.y0 x1:sr.x1 y1:sr.y1 flags:rotCode];
}

- (BOOL)clearDirectTouchRect {
    return [self setDirectTouchRectX0:0 y0:0 x1:0 y1:0 flags:0];
}

// -----------------------------------------------------------------------------
// External Physical Keyboard Monitor (excludes self 0x0627:0x0001, zero polling)
// -----------------------------------------------------------------------------
- (void)setupExternalKeyboardMonitor {
    _extKbdMgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!_extKbdMgr) return;
    NSDictionary *match = @{
        @(kIOHIDDeviceUsagePageKey): @(0x01), // Generic Desktop
        @(kIOHIDDeviceUsageKey):     @(0x06), // Keyboard
    };
    IOHIDManagerSetDeviceMatching(_extKbdMgr, (__bridge CFDictionaryRef)match);
    IOHIDManagerRegisterDeviceMatchingCallback(_extKbdMgr, onExtKbdMatched, (__bridge void *)self);
    IOHIDManagerRegisterDeviceRemovalCallback(_extKbdMgr, onExtKbdRemoved, (__bridge void *)self);
    IOHIDManagerScheduleWithRunLoop(_extKbdMgr, CFRunLoopGetMain(), kCFRunLoopDefaultMode);
    IOHIDManagerOpen(_extKbdMgr, kIOHIDOptionsTypeNone);

    CFSetRef devs = IOHIDManagerCopyDevices(_extKbdMgr);
    if (devs) {
        CFIndex cnt = CFSetGetCount(devs);
        if (cnt > 0) {
            std::vector<IOHIDDeviceRef> arr((size_t)cnt, NULL);
            CFSetGetValues(devs, (const void **)arr.data());
            for (IOHIDDeviceRef d : arr) {
                if (d && !isSelfVirtualKeyboard(d)) {
                    [_extKbdSet addObject:[NSValue valueWithPointer:d]];
                }
            }
        }
        CFRelease(devs);
    }
    _hasExternalHardwareKeyboard = (_extKbdSet.count > 0);
}

- (void)handleExternalKeyboardDevice:(IOHIDDeviceRef)dev added:(BOOL)added {
    NSValue *key = [NSValue valueWithPointer:dev];
    if (added) [_extKbdSet addObject:key];
    else       [_extKbdSet removeObject:key];
    BOOL nowHas = (_extKbdSet.count > 0);
    if (nowHas != _hasExternalHardwareKeyboard) {
        _hasExternalHardwareKeyboard = nowHas;
        if (self.onExternalKeyboardChanged) self.onExternalKeyboardChanged(nowHas);
        [self notifyStateChanged];
    }
}

// -----------------------------------------------------------------------------
// Bidirectional Sync with macOS System Settings -> Trackpad Preferences
// -----------------------------------------------------------------------------
static BOOL readCFBoolPref(CFStringRef key, CFStringRef domain, BOOL fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return fallback;
    BOOL res = fallback;
    if (CFGetTypeID(v) == CFBooleanGetTypeID()) res = CFBooleanGetValue((CFBooleanRef)v) ? YES : NO;
    else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        int iv = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &iv)) res = (iv != 0);
    }
    CFRelease(v);
    return res;
}

static int readCFIntPref(CFStringRef key, CFStringRef domain, int fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return fallback;
    int res = fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &res);
    else if (CFGetTypeID(v) == CFBooleanGetTypeID()) res = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
    CFRelease(v);
    return res;
}

static double readCFDoublePref(CFStringRef key, CFStringRef domain, double fallback) {
    CFPropertyListRef v = CFPreferencesCopyValue(key, domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!v) return fallback;
    double res = fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberDoubleType, &res);
    CFRelease(v);
    return res;
}

- (BOOL)loadMacOSTrackpadPreferencesIntoCfg {
    CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize((__bridge CFStringRef)kDomainMultitouch, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize((__bridge CFStringRef)kDomainApp, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    opd2515_touch::GestureConfig next = _cfg;
    next.naturalScroll = readCFBoolPref(CFSTR("com.apple.swipescrolldirection"), kCFPreferencesAnyApplication, YES);

    double scaling = readCFDoublePref(CFSTR("com.apple.trackpad.scaling"), kCFPreferencesAnyApplication, 0.875);
    next.gainNum = opd2515_touch::macosTrackingScaleToGainQ4(scaling);
    next.gainDen = 16;

    double scrollSpd = readCFDoublePref(CFSTR("com.apple.trackpad.scrolling"), kCFPreferencesAnyApplication, 0.45);
    next.scrollStepPx = opd2515_touch::macosScrollScaleToStepPx(scrollSpd);

    CFStringRef mt = (__bridge CFStringRef)kDomainMultitouch;
    next.enableTapToClick          = readCFBoolPref(CFSTR("Clicking"), mt, YES);
    next.enableTwoFingerRightClick = readCFBoolPref(CFSTR("TrackpadRightClick"), mt, YES);
    next.enableTapDrag             = readCFBoolPref(CFSTR("Dragging"), mt, YES);
    next.enableDragLock            = readCFBoolPref(CFSTR("DragLock"), mt, NO);
    next.enableInertiaScroll       = readCFBoolPref(CFSTR("TrackpadMomentumScroll"), mt, YES);
    next.enableThreeFingerVert     = (readCFIntPref(CFSTR("TrackpadThreeFingerVertSwipeGesture"), mt, 2) != 0);
    next.enableThreeFingerHoriz    = (readCFIntPref(CFSTR("TrackpadThreeFingerHorizSwipeGesture"), mt, 2) != 0);
    next.enableThreeFingerDrag     = readCFBoolPref(CFSTR("TrackpadThreeFingerDrag"), mt, NO);
    next.enableThreeFingerLookup   = (readCFIntPref(CFSTR("TrackpadThreeFingerTapGesture"), mt, 2) != 0);
    next.enableTwoFingerPinch      = readCFBoolPref(CFSTR("TrackpadPinch"), mt, YES);
    int corner                     = readCFIntPref(CFSTR("TrackpadCornerSecondaryClick"), mt, 0);
    next.cornerSecondaryClick      = (corner >= 0 && corner <= 2) ? (uint8_t)corner : 0u;
    next.enableSwipeNav            = readCFBoolPref(CFSTR("AppleEnableSwipeNavigateWithScrolls"), kCFPreferencesAnyApplication, YES);
    next.enableFourFingerVert      = (readCFIntPref(CFSTR("TrackpadFourFingerVertSwipeGesture"), mt, 2) != 0);
    next.enableFourFingerHoriz     = (readCFIntPref(CFSTR("TrackpadFourFingerHorizSwipeGesture"), mt, 2) != 0);
    next.enableRightEdgeNotif      = (readCFIntPref(CFSTR("TrackpadTwoFingerFromRightEdgeSwipeGesture"), mt, 3) != 0);
    next.enableShowDesktopPinch    = (readCFIntPref(CFSTR("TrackpadFiveFingerPinchGesture"), mt, 2) != 0) ||
                                     (readCFIntPref(CFSTR("TrackpadFourFingerPinchGesture"), mt, 2) != 0);
    next.enableSmartZoom           = (readCFIntPref(CFSTR("TrackpadTwoFingerDoubleTapGesture"), mt, 1) != 0);

    CFStringRef app = (__bridge CFStringRef)kDomainApp;
    next.enableFourFingerToggle    = readCFBoolPref(CFSTR("FourFingerDoubleTapToggle"), app, YES);
    next.fourFingerSingleTapToggle = readCFBoolPref(CFSTR("FourFingerToggleSingleTap"), app, NO);
    next.enableEdgeFilter          = readCFBoolPref(CFSTR("EdgePalmRejection"), app, YES);
    next.autoRotateEnable          = readCFBoolPref(CFSTR("AutoRotateEnable"), app, YES);
    next.rotationLocked            = readCFBoolPref(CFSTR("RotationLocked"), app, NO);
    next.dynamicVolumeKeys         = readCFBoolPref(CFSTR("DynamicVolumeKeys"), app, YES);
    _rotationAnimation             = readCFBoolPref(CFSTR("RotationAnimation"), app, YES);
    next.enableThreeFinger         = (next.enableThreeFingerVert || next.enableThreeFingerHoriz);

    BOOL changed = (memcmp(&next, &_cfg, sizeof(next)) != 0);
    _cfg = next;
    return changed;
}

- (void)saveCfgToMacOSTrackpadPreferences {
    _suppressPrefLoop = YES;
    CFStringRef mt  = (__bridge CFStringRef)kDomainMultitouch;
    CFStringRef app = (__bridge CFStringRef)kDomainApp;

    double scaling   = opd2515_touch::gainQ4ToMacosTrackingScale(opd2515_touch::encodeGainQ4(_cfg));
    double scrollSpd = opd2515_touch::scrollStepPxToMacosScrollScale((uint8_t)_cfg.scrollStepPx);

    CFPreferencesSetValue(CFSTR("com.apple.swipescrolldirection"),
                          _cfg.naturalScroll ? kCFBooleanTrue : kCFBooleanFalse,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFNumberRef scNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &scaling);
    CFPreferencesSetValue(CFSTR("com.apple.trackpad.scaling"), scNum,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(scNum);
    CFNumberRef scrNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberDoubleType, &scrollSpd);
    CFPreferencesSetValue(CFSTR("com.apple.trackpad.scrolling"), scrNum,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(scrNum);
    CFPreferencesSetValue(CFSTR("AppleEnableSwipeNavigateWithScrolls"),
                          _cfg.enableSwipeNav ? kCFBooleanTrue : kCFBooleanFalse,
                          kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize(kCFPreferencesAnyApplication, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    auto setMTInt = [&](CFStringRef key, int val) {
        CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &val);
        CFPreferencesSetValue(key, n, mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
        CFRelease(n);
    };
    CFPreferencesSetValue(CFSTR("Clicking"), _cfg.enableTapToClick ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadRightClick"), _cfg.enableTwoFingerRightClick ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("Dragging"), _cfg.enableTapDrag ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("DragLock"), _cfg.enableDragLock ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadMomentumScroll"), _cfg.enableInertiaScroll ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadThreeFingerDrag"), _cfg.enableThreeFingerDrag ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("TrackpadPinch"), _cfg.enableTwoFingerPinch ? kCFBooleanTrue : kCFBooleanFalse,
                          mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    setMTInt(CFSTR("TrackpadThreeFingerTapGesture"), _cfg.enableThreeFingerLookup ? 2 : 0);
    setMTInt(CFSTR("TrackpadCornerSecondaryClick"), (int)_cfg.cornerSecondaryClick);
    setMTInt(CFSTR("TrackpadThreeFingerVertSwipeGesture"), _cfg.enableThreeFingerVert ? 2 : 0);
    setMTInt(CFSTR("TrackpadThreeFingerHorizSwipeGesture"), _cfg.enableThreeFingerHoriz ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerVertSwipeGesture"), _cfg.enableFourFingerVert ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerHorizSwipeGesture"), _cfg.enableFourFingerHoriz ? 2 : 0);
    setMTInt(CFSTR("TrackpadTwoFingerFromRightEdgeSwipeGesture"), _cfg.enableRightEdgeNotif ? 3 : 0);
    setMTInt(CFSTR("TrackpadFiveFingerPinchGesture"), _cfg.enableShowDesktopPinch ? 2 : 0);
    setMTInt(CFSTR("TrackpadFourFingerPinchGesture"), _cfg.enableShowDesktopPinch ? 2 : 0);
    setMTInt(CFSTR("TrackpadTwoFingerDoubleTapGesture"), _cfg.enableSmartZoom ? 1 : 0);
    CFPreferencesSynchronize(mt, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    CFPreferencesSetValue(CFSTR("FourFingerDoubleTapToggle"), _cfg.enableFourFingerToggle ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("FourFingerToggleSingleTap"), _cfg.fourFingerSingleTapToggle ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("EdgePalmRejection"), _cfg.enableEdgeFilter ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("AutoRotateEnable"), _cfg.autoRotateEnable ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("RotationLocked"), _cfg.rotationLocked ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("DynamicVolumeKeys"), _cfg.dynamicVolumeKeys ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSetValue(CFSTR("RotationAnimation"), _rotationAnimation ? kCFBooleanTrue : kCFBooleanFalse,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);

    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    [dnc postNotificationName:@"SwipeScrollDirectionDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"TrackingDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"TapBehaviorDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"com.apple.AppleMultitouchTrackpadDomainDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"3FVertSwipeDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"3FHorizSwipeDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"4FVertSwipeDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"4FHorizSwipeDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];
    [dnc postNotificationName:@"AppleEnableSwipeNavigateWithScrollsDidChangeNotification" object:nil userInfo:nil deliverImmediately:YES];

    __weak __typeof__(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(220 * NSEC_PER_MSEC)), dispatch_get_main_queue(), ^{
        OPDTouchBridge *s = weakSelf;
        if (s) s->_suppressPrefLoop = NO;
    });
}

- (void)setupDistributedNotifications {
    NSDistributedNotificationCenter *dnc = [NSDistributedNotificationCenter defaultCenter];
    NSArray<NSString *> *sysNotifs = @[
        @"TrackingDidChangeNotification",
        @"SwipeScrollDirectionDidChangeNotification",
        @"TapBehaviorDidChangeNotification",
        @"com.apple.AppleMultitouchTrackpadDomainDidChangeNotification",
        @"3FVertSwipeDidChangeNotification",
        @"3FHorizSwipeDidChangeNotification",
        @"4FVertSwipeDidChangeNotification",
        @"4FHorizSwipeDidChangeNotification",
        @"AppleEnableSwipeNavigateWithScrollsDidChangeNotification",
        @"MomentumScrollAvailabilityDidChangeNotification",
        @"UniversalAccessDomainMouseSettingsDidChangeNotification",
    ];
    for (NSString *name in sysNotifs) {
        [dnc addObserver:self selector:@selector(onMacOSTrackpadPrefChanged:) name:name object:nil];
    }
    [dnc addObserver:self selector:@selector(onExternalSetMode:) name:kNotifSetMode object:nil];
    [dnc addObserver:self selector:@selector(onExternalTogglePanel:) name:kNotifTogglePanel object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotation:) name:kNotifSetRotation object:nil];
    [dnc addObserver:self selector:@selector(onExternalToggleRotLock:) name:kNotifToggleRotLock object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetAutoRotate:) name:kNotifSetAutoRotate object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetDynVol:) name:kNotifSetDynVol object:nil];
    [dnc addObserver:self selector:@selector(onExternalSetRotAnim:) name:kNotifSetRotAnim object:nil];
    [dnc addObserver:self selector:@selector(onExternalControlAction:) name:kNotifControlAction object:nil];
}

- (void)onMacOSTrackpadPrefChanged:(NSNotification *)note {
    (void)note;
    if (_suppressPrefLoop) return;
    if ([self loadMacOSTrackpadPreferencesIntoCfg]) {
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)onExternalSetMode:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    uint32_t target = 0;
    if ([obj isEqualToString:@"trackpad"] || [obj isEqualToString:@"4"]) target = opd2515_touch::kModeTrackpad;
    else if ([obj isEqualToString:@"touch"] || [obj isEqualToString:@"1"]) target = opd2515_touch::kModeTouch;
    else if ([obj isEqualToString:@"mouse"] || [obj isEqualToString:@"2"]) target = opd2515_touch::kModeMouse;
    else if ([obj isEqualToString:@"toggle"]) {
        target = (_mode == opd2515_touch::kModeTrackpad)
                     ? opd2515_touch::kModeTouch
                     : opd2515_touch::kModeTrackpad;
    }
    if (target >= 1u && target <= 4u) [self pushConfigToKernelWithMode:target];
}

- (void)onExternalTogglePanel:(NSNotification *)note {
    (void)note;
    if (self.onTogglePanelRequested) self.onTogglePanelRequested();
}

- (void)onExternalSetRotation:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    int32_t deg = (int32_t)[obj intValue];
    [self setDisplayRotationDeg:deg fromUser:YES];
}

- (void)onExternalToggleRotLock:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if ([obj isEqualToString:@"1"]) [self setRotationLockedValue:YES];
    else if ([obj isEqualToString:@"0"]) [self setRotationLockedValue:NO];
    else [self toggleRotationLock];
}

- (void)onExternalSetAutoRotate:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setAutoRotateEnableValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetDynVol:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setDynamicVolumeKeysValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalSetRotAnim:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    [self setRotationAnimationValue:[obj isEqualToString:@"1"]];
}

- (void)onExternalControlAction:(NSNotification *)note {
    NSString *obj = [note.object isKindOfClass:[NSString class]] ? (NSString *)note.object : nil;
    if (!obj) return;
    NSRange eq = [obj rangeOfString:@"="];
    if (eq.location == NSNotFound) return;
    NSString *action = [obj substringToIndex:eq.location];
    NSString *val = [obj substringFromIndex:eq.location + 1];
    if ([action isEqualToString:@"touch_mode"]) {
        if ([val isEqualToString:@"trackpad"]) [self setTouchMode:opd2515_touch::kModeTrackpad];
        else if ([val isEqualToString:@"mouse"]) [self setTouchMode:opd2515_touch::kModeMouse];
        else [self setTouchMode:opd2515_touch::kModeTouch];
    } else if ([action isEqualToString:@"rotation_lock"]) {
        [self setRotationLockedValue:[val isEqualToString:@"1"]];
    } else if ([action isEqualToString:@"auto_rotate"]) {
        [self setAutoRotateEnableValue:[val isEqualToString:@"1"]];
    }
    if (self.onControlAction) {
        self.onControlAction(action, val);
    }
}

- (void)syncControlWidgetStateWithKeyboardVisible:(BOOL)kbdVis
                                        alsEnable:(BOOL)als
                                    chargeLimitOn:(BOOL)chgOn
                                   chargeLimitPct:(int32_t)chgPct {
    static NSString *sLastJson = nil;
    NSString *modeName = (_mode == opd2515_touch::kModeTrackpad) ? @"trackpad"
                       : (_mode == opd2515_touch::kModeMouse ? @"mouse" : @"touch");
    NSDictionary *dict = @{
        @"touchMode": modeName,
        @"keyboardVisible": @(kbdVis),
        @"rotationLocked": @(_cfg.rotationLocked),
        @"rotationDeg": @(_displayRotDeg),
        @"autoRotate": @(_cfg.autoRotateEnable),
        @"alsEnable": @(als),
        @"chargeLimitOn": @(chgOn),
        @"chargeLimitPct": @(chgPct > 0 ? chgPct : 80),
    };
    NSData *data = [NSJSONSerialization dataWithJSONObject:dict options:NSJSONWritingSortedKeys error:nil];
    if (!data) return;
    NSString *json = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    if (sLastJson && [sLastJson isEqualToString:json]) return;
    sLastJson = json;
    [data writeToFile:kControlStatePath options:NSDataWritingAtomic error:nil];
    opd_reload_control_center();
}

- (void)pollKernelModeAndPrefsLight {
    if (!isSessionOnConsole()) return;
    [self checkKernelOrientProperty];
    int32_t nowDeg = readCurrentDisplayRotationDeg();
    uint32_t nowScale = readCurrentEffectiveScaleMilli(CGMainDisplayID());
    BOOL dispChanged = (nowDeg != _displayRotDeg) || (nowScale != 0u && nowScale != _displayScaleMilli);
    if (nowDeg != _displayRotDeg) {
        _displayRotDeg = nowDeg;
        _cfg.displayRotation = (uint8_t)((nowDeg / 90) & 3);
        [self pushConfigToKernelWithMode:0];
        [self writeSharedRotationState];
        [self postOrientationDidChange];
        [self notifyStateChanged];
    }
    if (nowScale != 0u) _displayScaleMilli = nowScale;
    if (dispChanged) {
        [self syncDisplayStateToUnlockDaemon];
    }
    uint32_t m = _mode, s = _modeSeq;
    if ([self readKernelModeFromIORegistry:&m seq:&s]) {
        if (m != _mode || (s != _modeSeq && _modeSeq != 0)) {
            _mode = m;
            _modeSeq = s;
            [self writeSharedModeState];
            [self notifyStateChanged];
            [self notifyModeSwitched:_mode];
        }
    }
    if (!_suppressPrefLoop && [self loadMacOSTrackpadPreferencesIntoCfg]) {
        [self pushConfigToKernelWithMode:0];
        [self notifyStateChanged];
    }
}

- (void)writeSharedModeState {
    NSString *name = (_mode == opd2515_touch::kModeTrackpad) ? @"trackpad"
                   : (_mode == opd2515_touch::kModeMouse ? @"mouse" : @"touch");
    [name writeToFile:kStateFilePath atomically:YES encoding:NSUTF8StringEncoding error:nil];

    CFStringRef app = (__bridge CFStringRef)kDomainApp;
    CFPreferencesSetValue(CFSTR("CurrentMode"), (__bridge CFStringRef)name,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    int isTp = (_mode == opd2515_touch::kModeTrackpad) ? 1 : 0;
    CFNumberRef isTpNum = CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &isTp);
    CFPreferencesSetValue(CFSTR("IsTrackpadMode"), isTpNum,
                          app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    CFRelease(isTpNum);
    CFPreferencesSynchronize(app, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
}

@end
