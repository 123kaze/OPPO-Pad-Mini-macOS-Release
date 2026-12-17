// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase U1.3 S1 Minimal AuthorizationPlugin Probe v2 for OPPO Pad Mini (OPD2515).
// Tests:
//   1) Custom borderless Liquid Glass NSWindow (canBecomeVisibleWithoutLogin=YES) inside SecurityAgentHelper-arm64
//   2) Direct GT9966 touch input onto SwiftUI button inside SecurityAgentHelper-arm64
//   3) Unix domain socket connect check (/var/run/opd_unlock_probe.sock) inside _securityagent sandbox
//   4) Credential injection (kAuthorizationEnvironmentUsername + Password) -> builtin:authenticate -> desktop!

#import <Cocoa/Cocoa.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#import <IOKit/hid/IOHIDManager.h>
#import <os/log.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

extern "C" NSView *OPDCreateProbeSwiftUIView(void (^onAllow)(void));

static void probeLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void probeLog(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "[OPDUnlockProbe] %{public}s", msg);
}

static void probeUnixSocket(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        probeLog("IPC socket() failed errno=%d (%s)", errno, strerror(errno));
        return;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
    int rc = connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr));
    if (rc == 0) {
        char buf[64] = {};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        probeLog("IPC unix connect(%s) OK! read=%zd '%s'", path, n, buf);
    } else {
        probeLog("IPC unix connect(%s) failed errno=%d (%s)", path, errno, strerror(errno));
    }
    close(fd);
}

@interface OPDProbePanel : NSWindow
@end
@implementation OPDProbePanel
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
- (void)sendEvent:(NSEvent *)event {
    if (event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeLeftMouseUp ||
        event.type == NSEventTypeDirectTouch) {
        NSPoint p = event.locationInWindow;
        probeLog("WIN sendEvent type=%ld loc=(%.1f,%.1f)", (long)event.type, p.x, p.y);
    }
    [super sendEvent:event];
}
@end

struct OPDProbePlugin {
    const AuthorizationCallbacks *callbacks;
};

struct OPDProbeMech {
    OPDProbePlugin *plugin;
    AuthorizationEngineRef engine;
    char mechId[64];
    NSWindow * __strong window;
    NSTimer * __strong timer;
    bool completed;
};

static void completeProbe(OPDProbeMech *m, bool injectCreds, const char *reason) {
    if (m->completed) return;
    m->completed = true;
    if (m->timer) {
        [m->timer invalidate];
        m->timer = nil;
    }
    if (m->window) {
        [m->window orderOut:nil];
        m->window = nil;
    }
    probeLog("COMPLETE reason=%s injectCreds=%d", reason, (int)injectCreds);
    if (injectCreds) {
        const char *user = "macos";
        const char *pass = "macos";
        AuthorizationValue uv = { strlen(user) + 1, (void *)user };
        AuthorizationValue pv = { strlen(pass) + 1, (void *)pass };
        OSStatus r1 = m->plugin->callbacks->SetContextValue(m->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uv);
        OSStatus r2 = m->plugin->callbacks->SetContextValue(m->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pv);
        probeLog("SetContextValue userRc=%d passRc=%d", (int)r1, (int)r2);
    }
    m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
}

static OSStatus probeMechInvoke(AuthorizationMechanismRef inMechanism) {
    OPDProbeMech *m = static_cast<OPDProbeMech *>(inMechanism);
    probeLog("INVOKE v2 mech=%s pid=%d uid=%u euid=%u", m->mechId, getpid(), getuid(), geteuid());

    probeUnixSocket("/var/run/opd_unlock_probe.sock");

    bool wantUI = (strcmp(m->mechId, "probe") == 0);
    if (!wantUI) {
        return m->plugin->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
    }

    dispatch_async(dispatch_get_main_queue(), ^{
        NSScreen *scr = [NSScreen mainScreen] ?: [[NSScreen screens] firstObject];
        NSRect scrFrame = scr ? scr.frame : NSMakeRect(0, 0, 672, 1008);
        NSRect winFrame = NSMakeRect(
            scrFrame.origin.x + (scrFrame.size.width - 340.0) * 0.5,
            scrFrame.origin.y + (scrFrame.size.height - 240.0) * 0.5,
            340.0, 240.0);

        OPDProbePanel *win = [[OPDProbePanel alloc]
            initWithContentRect:winFrame
                      styleMask:NSWindowStyleMaskBorderless
                        backing:NSBackingStoreBuffered
                          defer:NO];
        win.backgroundColor = [NSColor clearColor];
        win.opaque = NO;
        win.hasShadow = NO;
        win.level = NSScreenSaverWindowLevel + 10;
        win.canBecomeVisibleWithoutLogin = YES;
        win.hidesOnDeactivate = NO;
        win.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                 NSWindowCollectionBehaviorStationary |
                                 NSWindowCollectionBehaviorFullScreenAuxiliary;

        NSView *sv = OPDCreateProbeSwiftUIView(^{
            completeProbe(m, true, "user_tap_probe_button");
        });
        sv.frame = NSMakeRect(0, 0, winFrame.size.width, winFrame.size.height);
        win.contentView = sv;
        m->window = win;

        [NSApp activateIgnoringOtherApps:YES];
        [win makeKeyAndOrderFront:nil];
        [win orderFrontRegardless];

        probeLog("Q2 Window SHOWN! scr=%s win=%s level=%ld visible=%d onActiveSpace=%d",
                 [NSStringFromRect(scrFrame) UTF8String],
                 [NSStringFromRect(win.frame) UTF8String],
                 (long)win.level, (int)win.isVisible, (int)win.isOnActiveSpace);

        // Safety timer: auto-allow (without creds, falling back to loginwindow:login) after 15s
        m->timer = [NSTimer scheduledTimerWithTimeInterval:15.0 repeats:NO block:^(NSTimer * _Nonnull t) {
            (void)t;
            completeProbe(m, false, "safety_timeout_15s");
        }];
    });
    return errAuthorizationSuccess;
}

static OSStatus probeMechDeactivate(AuthorizationMechanismRef inMechanism) {
    OPDProbeMech *m = static_cast<OPDProbeMech *>(inMechanism);
    probeLog("DEACTIVATE mech=%s", m->mechId);
    dispatch_async(dispatch_get_main_queue(), ^{
        if (m->timer) { [m->timer invalidate]; m->timer = nil; }
        if (m->window) { [m->window orderOut:nil]; m->window = nil; }
        m->plugin->callbacks->DidDeactivate(m->engine);
    });
    return errAuthorizationSuccess;
}

static OSStatus probeMechDestroy(AuthorizationMechanismRef inMechanism) {
    OPDProbeMech *m = static_cast<OPDProbeMech *>(inMechanism);
    probeLog("DESTROY mech=%s", m->mechId);
    m->window = nil;
    m->timer = nil;
    delete m;
    return errAuthorizationSuccess;
}

static OSStatus probeMechCreate(AuthorizationPluginRef inPlugin,
                                AuthorizationEngineRef inEngine,
                                AuthorizationMechanismId mechanismId,
                                AuthorizationMechanismRef *outMechanism) {
    OPDProbeMech *m = new OPDProbeMech();
    m->plugin = static_cast<OPDProbePlugin *>(inPlugin);
    m->engine = inEngine;
    m->completed = false;
    strlcpy(m->mechId, mechanismId ? mechanismId : "", sizeof(m->mechId));
    *outMechanism = m;
    probeLog("CREATE v2 mech=%s", m->mechId);
    return errAuthorizationSuccess;
}

static OSStatus probePluginDestroy(AuthorizationPluginRef inPlugin) {
    OPDProbePlugin *p = static_cast<OPDProbePlugin *>(inPlugin);
    probeLog("PLUGIN DESTROY");
    delete p;
    return errAuthorizationSuccess;
}

static AuthorizationPluginInterface gProbePluginInterface = {
    kAuthorizationPluginInterfaceVersion,
    probePluginDestroy,
    probeMechCreate,
    probeMechInvoke,
    probeMechDeactivate,
    probeMechDestroy,
};

extern "C" OSStatus AuthorizationPluginCreate(
    const AuthorizationCallbacks *callbacks,
    AuthorizationPluginRef *outPlugin,
    const AuthorizationPluginInterface **outPluginInterface)
{
    OPDProbePlugin *p = new OPDProbePlugin();
    p->callbacks = callbacks;
    *outPlugin = p;
    *outPluginInterface = &gProbePluginInterface;
    probeLog("AuthorizationPluginCreate v2 OK callbacksVer=%u", (unsigned)callbacks->version);
    return errAuthorizationSuccess;
}
