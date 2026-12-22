// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDUnlockMechanism.mm — Production macOS 27.3 AuthorizationPlugin for OPPO Pad Mini (OPD2515).
//
// Runs inside SecurityAgentHelper-arm64 (mechanism: OPDUnlockPlugin:pin, replacing loginwindow:login).
// Architecture empirically verified in Phase U1 on 26C5035r:
//   - Communicates with root LaunchDaemon opd-unlockd over /var/run/org.unixnu.opdunlock.sock
//   - Acquires direct touch mode via opd-unlockd (root kDevControl 0x27c6:0x9969) on Invoke,
//     and seamlessly restores trackpad mode on unlock/deactivate
//   - Renders fullscreen Liquid Glass NSWindow (canBecomeVisibleWithoutLogin=YES) supporting
//     4/6-digit PIN, 3x3 Pattern, and built-in Native Password + Touch QWERTY fallback
//   - Injects kAuthorizationEnvironmentUsername + kAuthorizationEnvironmentPassword into
//     AuthorizationContext and immediately wipes buffers with secureZero()
//   - Exposes OPDUnlockProvider callback abstraction for future Apple Watch BLE IRK proximity unlock

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#import <os/log.h>

#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <string>

#include "OPDUnlockCore.h"
#include "OPDUnlockBridge.h"

using namespace opd_unlock;

namespace {

static constexpr const char *kDaemonSockPath = "/var/run/org.unixnu.opdunlock.sock";

void pluginLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void pluginLog(const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "[OPDUnlockPlugin] %{public}s", msg);
}

bool daemonRpc(const std::string &reqJson, std::string &respJson) {
    respJson.clear();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 4, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kDaemonSockPath, sizeof(addr.sun_path));
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    std::string line = reqJson + "\n";
    size_t off = 0;
    while (off < line.size()) {
        ssize_t w = write(fd, line.data() + off, line.size() - off);
        if (w <= 0) {
            secureZeroString(line);
            close(fd);
            return false;
        }
        off += static_cast<size_t>(w);
    }
    secureZeroString(line);

    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        respJson.append(buf, static_cast<size_t>(n));
        if (respJson.find('\n') != std::string::npos || respJson.size() > 16384) break;
    }
    secureZero(buf, sizeof(buf));
    close(fd);
    return !respJson.empty();
}

typedef CGError (*SLSSetDisplayRotationFn)(CGDirectDisplayID display, uint32_t rotation);

CGError callSLSSetDisplayRotation(CGDirectDisplayID d, uint32_t deg) {
    static SLSSetDisplayRotationFn fn = nullptr;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *h = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
        if (h) fn = reinterpret_cast<SLSSetDisplayRotationFn>(dlsym(h, "SLSSetDisplayRotation"));
    });
    if (!fn) return kCGErrorNotImplemented;
    return fn(d, deg);
}

uint32_t readLiveDisplayRotationDeg(CGDirectDisplayID d) {
    return normalizeDisplayRotationDeg(static_cast<int>(llround(CGDisplayRotation(d))));
}

uint32_t readLiveEffectiveScaleMilli(CGDirectDisplayID d) {
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return 0u;
    size_t w = CGDisplayModeGetWidth(cur), h = CGDisplayModeGetHeight(cur);
    CGDisplayModeRelease(cur);
    size_t shortSide = (w < h) ? w : h;
    if (shortSide == 0u) return 0u;
    double eff = 1680.0 / static_cast<double>(shortSide);
    return clampDisplayScaleMilli(static_cast<uint32_t>(llround(eff * 1000.0)));
}

void applyHiDPIScaleForSession(CGDirectDisplayID d, uint32_t targetScaleMilli) {
    if (targetScaleMilli < 1000u) return;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(d);
    if (!cur) return;
    size_t cw = CGDisplayModeGetWidth(cur), ch = CGDisplayModeGetHeight(cur);
    bool landscape = (cw > ch);
    CGDisplayModeRelease(cur);

    double targetEff = static_cast<double>(targetScaleMilli) / 1000.0;
    size_t shortTarget = static_cast<size_t>(llround(1680.0 / targetEff));
    size_t longTarget  = static_cast<size_t>(llround(2520.0 / targetEff));
    size_t tw = landscape ? longTarget : shortTarget;
    size_t th = landscape ? shortTarget : longTarget;
    if (cw == tw && ch == th) return;

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)opts);
    if (!modes) return;

    CGDisplayModeRef best = nullptr;
    double bestDiff = 1e9;
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef m = reinterpret_cast<CGDisplayModeRef>(
            const_cast<void *>(CFArrayGetValueAtIndex(modes, i)));
        size_t w = CGDisplayModeGetWidth(m), h = CGDisplayModeGetHeight(m);
        size_t pw = CGDisplayModeGetPixelWidth(m);
        if (pw != w * 2u) continue;
        if ((landscape && w <= h) || (!landscape && h <= w)) continue;
        double diff = fabs(static_cast<double>(w) - static_cast<double>(tw)) +
                      fabs(static_cast<double>(h) - static_cast<double>(th));
        if (diff < bestDiff) {
            bestDiff = diff;
            best = m;
        }
    }
    if (best && bestDiff <= 4.0) {
        CGDisplayConfigRef cfg = nullptr;
        if (CGBeginDisplayConfiguration(&cfg) == kCGErrorSuccess && cfg) {
            CGConfigureDisplayWithDisplayMode(cfg, d, best, nullptr);
            CGError err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
            pluginLog("Align HiDPI mode %zux%zu (target=%u/1000) -> err=%d",
                      CGDisplayModeGetWidth(best), CGDisplayModeGetHeight(best),
                      targetScaleMilli, static_cast<int>(err));
        }
    }
    CFRelease(modes);
}

NSRect currentMainDisplayFrame(void) {
    CGDirectDisplayID d = CGMainDisplayID();
    CGRect b = CGDisplayBounds(d);
    if (b.size.width > 1.0 && b.size.height > 1.0) {
        return NSMakeRect(b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];
    return scr ? scr.frame : NSMakeRect(0, 0, 672, 1008);
}

} // namespace

// Window subclass that accepts key/touch focus cleanly on the pre-login console
@interface OPDUnlockWindow : NSWindow
@end
@implementation OPDUnlockWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

// Future-proof unlock provider protocol (PIN / Pattern / Native / Apple Watch BLE IRK)
@protocol OPDUnlockProvider <NSObject>
@property (nonatomic, readonly) NSString *providerName;
- (void)startWithUnlockHandler:(void (^)(NSString *username, NSString *password))handler;
- (void)stop;
@end

struct OPDUnlockPluginCtx {
    const AuthorizationCallbacks *callbacks;
};

struct OPDUnlockMechCtx {
    OPDUnlockPluginCtx *plugin;
    AuthorizationEngineRef engine;
    char mechId[64];
    OPDUnlockWindow * __strong window;
    id __strong screenObserver;
    bool completed;
    bool touchAcquired;
    DisplayAlignState targetDisplayState;
    uint32_t realignRetries;
    uint32_t scaleRealignRetries;
    std::vector<id<OPDUnlockProvider>> extraProviders;
};

static void releaseTouchAsync(OPDUnlockMechCtx *m) {
    if (!m || !m->touchAcquired) return;
    m->touchAcquired = false;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        std::string resp;
        daemonRpc("{\"cmd\":\"touch_release\"}", resp);
    });
}

static void teardownUnlockWindow(OPDUnlockMechCtx *m) {
    if (!m) return;
    OPDUnlockWindow *win = m->window;
    id obs = m->screenObserver;
    m->window = nil;
    m->screenObserver = nil;
    if (!win && !obs) return;

    void (^closeBlock)(void) = ^{
        if (obs) {
            [[NSNotificationCenter defaultCenter] removeObserver:obs];
        }
        if (win) {
            [win orderOut:nil];
            [win close];
        }
    };
    if ([NSThread isMainThread]) {
        closeBlock();
    } else {
        dispatch_async(dispatch_get_main_queue(), closeBlock);
    }
}

static void completeUnlock(OPDUnlockMechCtx *m,
                           const std::string &username,
                           std::string &password,
                           const char *providerTag) {
    if (!m || m->completed) {
        secureZeroString(password);
        return;
    }
    m->completed = true;

    for (auto &prov : m->extraProviders) {
        [prov stop];
    }
    m->extraProviders.clear();

    // Release touch mode asynchronously so main-thread SetResult(Allow) never blocks on daemon mutex.
    releaseTouchAsync(m);

    // Keep the fullscreen frosted-wallpaper window visible showing the "已解锁，正在进入桌面..."
    // state during the ~0.5s authd handoff; opdMechDestroy/opdMechDeactivate immediately orderOut+close it.

    AuthorizationValue uv = { username.size() + 1, const_cast<char *>(username.c_str()) };
    AuthorizationValue pv = { password.size() + 1, const_cast<char *>(password.c_str()) };
    OSStatus rcU = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uv);
    OSStatus rcP = m->plugin->callbacks->SetContextValue(
        m->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pv);

    // Immediately erase decrypted password from heap before returning to authd
    secureZeroString(password);

    pluginLog("Unlock completed via provider=%s user=%s setUserRc=%d setPassRc=%d",
              providerTag, username.c_str(), (int)rcU, (int)rcP);
    m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
}

static OSStatus opdMechInvoke(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("INVOKE mech=%s pid=%d uid=%u", m->mechId, getpid(), getuid());

    // 0. Dev cold-boot auto-login fast path: active ONLY when boot-arg autologin=1 AND
    //    macOS native autoLoginUser + /etc/kcpassword are enabled, and strictly once per cold boot.
    //    Subsequent power-button locks (SACSwitchToLoginWindow) / logouts still show PIN/Pattern UI.
    {
        // Fast UFS 4.0 QD=16 cold boots can launch SecurityAgentHelper ~0.5-1.5s before launchd finishes
        // starting opd-unlockd; retry RPC briefly (up to 4s) until the daemon answers, with 0ms wait when ready.
        std::string autoResp;
        bool rpcOk = false;
        for (int attempt = 0; attempt < 40; ++attempt) {
            if (access(kDaemonSockPath, F_OK) == 0 &&
                daemonRpc("{\"cmd\":\"try_boot_autologin\"}", autoResp)) {
                rpcOk = true;
                break;
            }
            usleep(100000);
        }
        if (rpcOk) {
            bool ok = false;
            std::string user, pass;
            (void)json_detail::findJsonBool(autoResp, "ok", ok);
            (void)json_detail::findJsonString(autoResp, "username", user);
            (void)json_detail::findJsonString(autoResp, "password", pass);
            secureZeroString(autoResp);
            if (ok && !user.empty() && !pass.empty()) {
                completeUnlock(m, user, pass, "boot_autologin");
                return noErr;
            }
            secureZeroString(pass);
        }
    }

    // 1. Acquire direct touch mode (switches trackpad -> touch inside root opd-unlockd)
    std::string acqResp;
    if (daemonRpc("{\"cmd\":\"touch_acquire\"}", acqResp)) {
        m->touchAcquired = true;
        pluginLog("touch_acquire OK: %s", acqResp.c_str());
    } else {
        pluginLog("touch_acquire skipped (daemon unreachable)");
    }

    // 2. Fetch initial status JSON (fallback to safe native password JSON if daemon unreachable)
    std::string statusResp;
    if (!daemonRpc("{\"cmd\":\"status\"}", statusResp)) {
        statusResp = "{\"ok\":false,\"vaultPresent\":false,\"vaultCorrupt\":true,\"username\":\"macos\",\"pinEnabled\":false,\"pinLength\":4,\"patternEnabled\":false,\"defaultMode\":\"pin\",\"handedness\":\"center\",\"hidePattern\":false,\"failCount\":0,\"cooldownRemaining\":0,\"triesUntilNextLock\":0,\"forceNativePassword\":true}";
        pluginLog("daemon status unreachable -> forcing native password fallback");
    }

    // Parse persisted desktop display alignment state (strictly aligns lockscreen to last desktop orientation)
    DisplayAlignState savedDisplay;
    {
        bool hasDisp = false;
        uint64_t rot = 0, sc = 2500;
        bool autoRot = true, locked = false, dynVol = true;
        if (json_detail::findJsonBool(statusResp, "displayStatePresent", hasDisp) && hasDisp) {
            (void)json_detail::findJsonU64(statusResp, "displayRotationDeg", rot);
            (void)json_detail::findJsonU64(statusResp, "displayScaleMilli", sc);
            (void)json_detail::findJsonBool(statusResp, "autoRotateEnable", autoRot);
            (void)json_detail::findJsonBool(statusResp, "rotationLocked", locked);
            (void)json_detail::findJsonBool(statusResp, "dynamicVolumeKeys", dynVol);
            savedDisplay.hasSaved          = true;
            savedDisplay.rotationDeg       = normalizeDisplayRotationDeg(static_cast<int>(rot));
            savedDisplay.scaleMilli        = clampDisplayScaleMilli(static_cast<uint32_t>(sc));
            savedDisplay.autoRotateEnable  = autoRot;
            savedDisplay.rotationLocked    = locked;
            savedDisplay.dynamicVolumeKeys = dynVol;
        }
    }
    m->targetDisplayState = savedDisplay;
    m->realignRetries = 0u;
    m->scaleRealignRetries = 0u;

    NSString *initialJson = [NSString stringWithUTF8String:statusResp.c_str()] ?: @"{}";

    dispatch_async(dispatch_get_main_queue(), ^{
        // 3. Strictly align loginwindow display rotation & HiDPI scale to the pre-shutdown/pre-lock
        //    desktop orientation BEFORE creating OPDUnlockWindow so the very first frame is aligned.
        CGDirectDisplayID mainDisp = CGMainDisplayID();
        uint32_t liveDeg = readLiveDisplayRotationDeg(mainDisp);
        uint32_t liveScaleMilli = readLiveEffectiveScaleMilli(mainDisp);
        uint32_t targetDeg = computeLockscreenTargetRotation(savedDisplay, static_cast<int>(liveDeg));
        uint32_t targetScaleMilli = computeLockscreenTargetScaleMilli(savedDisplay, liveScaleMilli);

        if (savedDisplay.hasSaved) {
            if (targetDeg != liveDeg) {
                CGError rotErr = callSLSSetDisplayRotation(mainDisp, targetDeg);
                uint32_t afterDeg = readLiveDisplayRotationDeg(mainDisp);
                pluginLog("Align display rotation: %u -> %u deg (err=%d after=%u)",
                          liveDeg, targetDeg, static_cast<int>(rotErr), afterDeg);
                if (rotErr == 1014) {
                    // WindowServer blocks SLSSetDisplayRotation on loginwindow sessions;
                    // pre-login alignment is driven by system DisplaySets synced by opd-unlockd.
                    m->realignRetries = 2u;
                }
                liveDeg = afterDeg;
            }
            uint32_t curScaleMilli = readLiveEffectiveScaleMilli(mainDisp);
            int32_t scaleDiff = static_cast<int32_t>(curScaleMilli) - static_cast<int32_t>(targetScaleMilli);
            if (targetScaleMilli >= 1000u && (scaleDiff > 25 || scaleDiff < -25)) {
                applyHiDPIScaleForSession(mainDisp, targetScaleMilli);
            }
            // Keep kernel Opd2515DisplayRotation + dynamic volume keys aligned during lockscreen
            uint32_t kernelRot = liveDeg;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                daemonRpc("{\"cmd\":\"apply_kernel_rot\",\"rotationDeg\":" +
                          std::to_string(kernelRot) + "}", resp);
            });
        }

        NSRect scrFrame = currentMainDisplayFrame();
        NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];

        OPDUnlockWindow *win = [[OPDUnlockWindow alloc]
            initWithContentRect:scrFrame
                      styleMask:NSWindowStyleMaskBorderless
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor blackColor];
        win.opaque = YES;
        win.hasShadow = NO;
        win.releasedWhenClosed = NO;
        win.level = NSScreenSaverWindowLevel + 10;
        win.canBecomeVisibleWithoutLogin = YES;
        win.hidesOnDeactivate = NO;
        win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorStationary |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary;

        auto makeVerifyBlock = ^(const char *rpcCmd, const char *providerTag) {
            return ^(NSString *secret, OPDUnlockVerifyCallback done) {
                std::string secStr = secret ? [secret UTF8String] : "";
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    std::string req = std::string("{\"cmd\":\"") + rpcCmd +
                                      "\",\"secret\":\"" + json_detail::escape(secStr) + "\"}";
                    std::string sCopy = secStr;
                    secureZeroString(sCopy);

                    std::string resp;
                    bool rpcOk = daemonRpc(req, resp);
                    secureZeroString(req);

                    bool ok = false;
                    std::string errCode = "daemon_unreachable";
                    std::string user = "macos";
                    std::string pass;
                    uint64_t failCnt = 0, cdRem = 0, triesLeft = 0;
                    bool forceNative = !rpcOk;

                    if (rpcOk) {
                        (void)json_detail::findJsonBool(resp, "ok", ok);
                        (void)json_detail::findJsonString(resp, "error", errCode);
                        (void)json_detail::findJsonString(resp, "username", user);
                        (void)json_detail::findJsonString(resp, "password", pass);
                        (void)json_detail::findJsonU64(resp, "failCount", failCnt);
                        (void)json_detail::findJsonU64(resp, "cooldownRemaining", cdRem);
                        (void)json_detail::findJsonU64(resp, "triesUntilNextLock", triesLeft);
                        (void)json_detail::findJsonBool(resp, "forceNativePassword", forceNative);
                    }
                    secureZeroString(resp);

                    if (ok && !pass.empty()) {
                        std::string passMove = std::move(pass);
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (done) done(YES, nil, 0, 0, 5, NO);
                            std::string pLocal = passMove;
                            completeUnlock(m, user, pLocal, providerTag);
                        });
                        secureZeroString(passMove);
                    } else {
                        secureZeroString(pass);
                        NSString *nsErr = [NSString stringWithUTF8String:errCode.c_str()];
                        dispatch_async(dispatch_get_main_queue(), ^{
                            if (done) {
                                done(NO, nsErr,
                                     static_cast<uint32_t>(failCnt),
                                     static_cast<uint32_t>(cdRem),
                                     static_cast<uint32_t>(triesLeft),
                                     forceNative ? YES : NO);
                            }
                        });
                    }
                });
            };
        };

        auto onVerifyPin = makeVerifyBlock("verify_pin", "pin");
        auto onVerifyPattern = makeVerifyBlock("verify_pattern", "pattern");

        auto onVerifyNative = ^(NSString *username, NSString *password, OPDUnlockVerifyCallback done) {
            std::string uStr = (username && username.length > 0) ? [username UTF8String] : "macos";
            std::string pStr = password ? [password UTF8String] : "";
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                std::string req = "{\"cmd\":\"verify_native\",\"username\":\"" +
                                  json_detail::escape(uStr) + "\",\"password\":\"" +
                                  json_detail::escape(pStr) + "\"}";
                std::string resp;
                bool rpcOk = daemonRpc(req, resp);
                secureZeroString(req);

                bool ok = false;
                if (rpcOk) {
                    (void)json_detail::findJsonBool(resp, "ok", ok);
                }
                secureZeroString(resp);

                // Even if opd-unlockd is dead, allow direct credential handoff to builtin:authenticate
                // so a crashed daemon can NEVER lock the user out!
                if (ok || !rpcOk) {
                    std::string pLocal = pStr;
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(YES, nil, 0, 0, 5, NO);
                        std::string pPass = pLocal;
                        completeUnlock(m, uStr, pPass, rpcOk ? "native_password" : "native_direct_fallback");
                    });
                    secureZeroString(pLocal);
                } else {
                    dispatch_async(dispatch_get_main_queue(), ^{
                        if (done) done(NO, @"wrong_password", 0, 0, 0, YES);
                    });
                }
            });
        };

        auto onUpdatePrefs = ^(NSString *defaultMode, NSString *handedness, BOOL hidePattern) {
            std::string dm = defaultMode ? [defaultMode UTF8String] : "pin";
            std::string hd = handedness ? [handedness UTF8String] : "center";
            bool hp = hidePattern ? true : false;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string req = "{\"cmd\":\"set_prefs\",\"defaultMode\":\"" +
                                  json_detail::escape(dm) + "\",\"handedness\":\"" +
                                  json_detail::escape(hd) + "\",\"hidePattern\":" +
                                  (hp ? "true" : "false") + "}";
                std::string resp;
                daemonRpc(req, resp);
            });
        };

        auto onFetchStatus = ^(OPDUnlockStatusCallback done) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                if (!daemonRpc("{\"cmd\":\"status\"}", resp)) resp = "{}";
                NSString *ns = [NSString stringWithUTF8String:resp.c_str()] ?: @"{}";
                dispatch_async(dispatch_get_main_queue(), ^{
                    if (done) done(ns);
                });
            });
        };

        NSView *rootView = OPDCreateUnlockRootView(
            initialJson, onVerifyPin, onVerifyPattern, onVerifyNative, onUpdatePrefs, onFetchStatus);
        rootView.frame = NSMakeRect(0, 0, scrFrame.size.width, scrFrame.size.height);
        rootView.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
        win.contentView = rootView;
        m->window = win;

        // Track display scale & rotation parameter updates (and guard against late loginwindow reset)
        __weak OPDUnlockWindow *weakWin = win;
        m->screenObserver = [[NSNotificationCenter defaultCenter]
            addObserverForName:NSApplicationDidChangeScreenParametersNotification
                        object:nil
                         queue:[NSOperationQueue mainQueue]
                    usingBlock:^(NSNotification * _Nonnull note) {
            (void)note;
            OPDUnlockWindow *w = weakWin;
            if (!w || m->completed) return;
            CGDirectDisplayID d = CGMainDisplayID();
            uint32_t curDeg = readLiveDisplayRotationDeg(d);
            if (m->targetDisplayState.hasSaved && m->realignRetries < 2u) {
                uint32_t wantDeg = normalizeDisplayRotationDeg(static_cast<int>(m->targetDisplayState.rotationDeg));
                if (curDeg != wantDeg) {
                    m->realignRetries++;
                    CGError err = callSLSSetDisplayRotation(d, wantDeg);
                    pluginLog("Re-aligned display after screen-param drift: %u -> %u deg (err=%d try=%u)",
                              curDeg, wantDeg, static_cast<int>(err), m->realignRetries);
                    if (err == 1014) {
                        m->realignRetries = 2u;
                    }
                    curDeg = readLiveDisplayRotationDeg(d);
                }
            }
            if (m->targetDisplayState.hasSaved &&
                m->targetDisplayState.scaleMilli >= 1000u &&
                m->scaleRealignRetries < 2u) {
                uint32_t curScaleMilli = readLiveEffectiveScaleMilli(d);
                int32_t scaleDiff = static_cast<int32_t>(curScaleMilli) -
                                    static_cast<int32_t>(m->targetDisplayState.scaleMilli);
                if (scaleDiff > 25 || scaleDiff < -25) {
                    m->scaleRealignRetries++;
                    applyHiDPIScaleForSession(d, m->targetDisplayState.scaleMilli);
                }
            }
            NSRect f = currentMainDisplayFrame();
            [w setFrame:f display:YES];
            w.contentView.frame = NSMakeRect(0, 0, f.size.width, f.size.height);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                std::string resp;
                daemonRpc("{\"cmd\":\"apply_kernel_rot\",\"rotationDeg\":" +
                          std::to_string(curDeg) + "}", resp);
            });
        }];

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];

        pluginLog("UI SHOWN scr=%s rot=%u effScale=%u backing=%.2f saved=%d",
                  [NSStringFromRect(scrFrame) UTF8String],
                  readLiveDisplayRotationDeg(mainDisp),
                  readLiveEffectiveScaleMilli(mainDisp),
                  scr ? (double)scr.backingScaleFactor : 2.0,
                  savedDisplay.hasSaved ? 1 : 0);
    });

    return errAuthorizationSuccess;
}

static OSStatus opdMechDeactivate(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("DEACTIVATE mech=%s", m->mechId);
    dispatch_async(dispatch_get_main_queue(), ^{
        releaseTouchAsync(m);
        teardownUnlockWindow(m);
        m->plugin->callbacks->DidDeactivate(m->engine);
    });
    return errAuthorizationSuccess;
}

static OSStatus opdMechDestroy(AuthorizationMechanismRef inMechanism) {
    OPDUnlockMechCtx *m = static_cast<OPDUnlockMechCtx *>(inMechanism);
    pluginLog("DESTROY mech=%s", m->mechId);
    releaseTouchAsync(m);
    // Critical: on Allow, authd invokes Destroy directly without Deactivate.
    // Explicitly orderOut + close the window so AppKit/WindowServer do not keep
    // the NSScreenSaverWindowLevel+10 window covering the desktop until SecurityAgent exits (~11s).
    teardownUnlockWindow(m);
    delete m;
    return errAuthorizationSuccess;
}

static OSStatus opdMechCreate(AuthorizationPluginRef inPlugin,
                              AuthorizationEngineRef inEngine,
                              AuthorizationMechanismId mechanismId,
                              AuthorizationMechanismRef *outMechanism) {
    OPDUnlockMechCtx *m = new OPDUnlockMechCtx();
    m->plugin = static_cast<OPDUnlockPluginCtx *>(inPlugin);
    m->engine = inEngine;
    m->completed = false;
    m->touchAcquired = false;
    strlcpy(m->mechId, mechanismId ? mechanismId : "", sizeof(m->mechId));
    *outMechanism = m;
    return errAuthorizationSuccess;
}

static OSStatus opdPluginDestroy(AuthorizationPluginRef inPlugin) {
    delete static_cast<OPDUnlockPluginCtx *>(inPlugin);
    return errAuthorizationSuccess;
}

static AuthorizationPluginInterface gOpdPluginInterface = {
    kAuthorizationPluginInterfaceVersion,
    opdPluginDestroy,
    opdMechCreate,
    opdMechInvoke,
    opdMechDeactivate,
    opdMechDestroy,
};

extern "C" OSStatus AuthorizationPluginCreate(
    const AuthorizationCallbacks *callbacks,
    AuthorizationPluginRef *outPlugin,
    const AuthorizationPluginInterface **outPluginInterface)
{
    OPDUnlockPluginCtx *p = new OPDUnlockPluginCtx();
    p->callbacks = callbacks;
    *outPlugin = p;
    *outPluginInterface = &gOpdPluginInterface;
    pluginLog("AuthorizationPluginCreate OK callbacksVer=%u", (unsigned)callbacks->version);
    return errAuthorizationSuccess;
}
