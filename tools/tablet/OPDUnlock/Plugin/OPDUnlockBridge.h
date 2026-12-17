// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bridge between OPDUnlockMechanism.mm (AuthorizationPlugin) and SwiftUI Liquid Glass views.

#pragma once

#import <Cocoa/Cocoa.h>

NS_ASSUME_NONNULL_BEGIN

#ifdef __cplusplus
extern "C" {
#endif

typedef void (^OPDUnlockVerifyCallback)(BOOL ok,
                                        NSString * _Nullable errorCode,
                                        uint32_t failCount,
                                        uint32_t cooldownRemaining,
                                        uint32_t triesUntilNextLock,
                                        BOOL forceNativePassword);

typedef void (^OPDUnlockStatusCallback)(NSString *jsonStatus);

// Create the fullscreen Liquid Glass unlock root view for SecurityAgentHelper-arm64.
NSView *OPDCreateUnlockRootView(
    NSString *initialStatusJson,
    void (^onVerifyPin)(NSString *pin, OPDUnlockVerifyCallback done),
    void (^onVerifyPattern)(NSString *pattern, OPDUnlockVerifyCallback done),
    void (^onVerifyNative)(NSString *username, NSString *password, OPDUnlockVerifyCallback done),
    void (^onUpdatePrefs)(NSString *defaultMode, NSString *handedness, BOOL hidePattern),
    void (^onFetchStatus)(OPDUnlockStatusCallback done)
);

#ifdef __cplusplus
}
#endif

NS_ASSUME_NONNULL_END
