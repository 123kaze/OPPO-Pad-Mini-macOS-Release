// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-unlock-ctl — Command-line management tool for OPPO Pad Mini (OPD2515) PIN & Pattern Unlock.
// Supports:
//   setup-pin <user> <pin> [--password <pw> | --password-stdin]
//   setup-pattern <user> <pattern> [--password <pw> | --password-stdin]
//   verify-pin <pin>
//   verify-pattern <pattern>
//   set-prefs [--default-mode pin|pattern] [--handedness center|left|right] [--hide-pattern 0|1]
//   status
//   reset-lockout
//   enable-authdb
//   disable-authdb [--enable-autologin]
//   autologin <on|off> [user]
//   lock | switch

#import <Foundation/Foundation.h>
#import <ApplicationServices/ApplicationServices.h>
#include <dlfcn.h>
#include <termios.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <string>
#include <vector>

#include "OPDUnlockCore.h"
#include "OPDUnlockSystem.h"

using namespace opd_unlock;
using namespace opd_unlock_sys;

namespace {

void usage() {
    fprintf(stderr,
        "opd-unlock-ctl — OPPO Pad Mini (OPD2515) PIN & Pattern Unlock CLI\n"
        "Usage:\n"
        "  opd-unlock-ctl status\n"
        "  opd-unlock-ctl setup-pin <user> <pin> [--password <pw> | --password-stdin]\n"
        "  opd-unlock-ctl setup-pattern <user> <pattern> [--password <pw> | --password-stdin]\n"
        "  opd-unlock-ctl verify-pin <pin>\n"
        "  opd-unlock-ctl verify-pattern <pattern>\n"
        "  opd-unlock-ctl set-prefs [--default-mode pin|pattern] [--handedness center|left|right] [--hide-pattern 0|1]\n"
        "  opd-unlock-ctl reset-lockout\n"
        "  opd-unlock-ctl enable-authdb\n"
        "  opd-unlock-ctl disable-authdb [--enable-autologin]\n"
        "  opd-unlock-ctl autologin <on|off> [user]\n"
        "  opd-unlock-ctl switch\n");
}

bool readPasswordArg(int argc, char **argv, int startIdx, std::string &outPass) {
    for (int i = startIdx; i < argc; ++i) {
        if (strcmp(argv[i], "--password") == 0 && i + 1 < argc) {
            outPass = argv[i + 1];
            return true;
        }
        if (strcmp(argv[i], "--password-stdin") == 0) {
            if (std::getline(std::cin, outPass)) {
                while (!outPass.empty() && (outPass.back() == '\r' || outPass.back() == '\n')) outPass.pop_back();
                return !outPass.empty();
            }
            return false;
        }
    }
    if (isatty(STDIN_FILENO)) {
        fprintf(stderr, "Enter macOS login password: ");
        fflush(stderr);
        struct termios oldt = {}, newt = {};
        tcgetattr(STDIN_FILENO, &oldt);
        newt = oldt;
        newt.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &newt);
        bool ok = static_cast<bool>(std::getline(std::cin, outPass));
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        fprintf(stderr, "\n");
        return ok && !outPass.empty();
    }
    return false;
}

bool requireRoot(const char *cmd) {
    if (getuid() != 0) {
        fprintf(stderr, "FAIL: '%s' requires root (run with sudo)\n", cmd);
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    std::string cmd = argv[1];

    if (cmd == "switch") {
        // Guard: NEVER call SACSwitchToLoginWindow() when already off-console (prevents stacked loginwindows!)
        @autoreleasepool {
            NSDictionary *sess = CFBridgingRelease(CGSessionCopyCurrentDictionary());
            NSNumber *onConsole = sess ? sess[(__bridge NSString *)kCGSessionOnConsoleKey] : nil;
            if (onConsole && !onConsole.boolValue) {
                printf("SKIP: already off-console (lock/login screen active)\n");
                return 0;
            }
        }
        void *h = dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY);
        typedef void (*VoidFn)(void);
        VoidFn fn = h ? reinterpret_cast<VoidFn>(dlsym(h, "SACSwitchToLoginWindow")) : nullptr;
        if (!fn) {
            fprintf(stderr, "FAIL: SACSwitchToLoginWindow unavailable\n");
            return 1;
        }
        fn();
        printf("OK: SACSwitchToLoginWindow invoked\n");
        return 0;
    }

    if (cmd == "status") {
        if (!requireRoot("status")) return 1;
        VaultEnvelope env;
        bool vaultExists = (access(kVaultPath, F_OK) == 0);
        bool vaultOk = vaultExists && loadVault(env);
        LockoutState lst = loadLockout();
        LockoutDecision dec = evaluateLockout(lst, static_cast<int64_t>(std::time(nullptr)));
        DisplayAlignState dst;
        bool dstPresent = loadDisplayState(dst);
        printf("{\n"
               "  \"authdbEnabled\": %s,\n"
               "  \"autoLoginEnabled\": %s,\n"
               "  \"devAutoLoginBootArg\": %s,\n"
               "  \"bootAutoLoginDone\": %s,\n"
               "  \"vaultPresent\": %s,\n"
               "  \"vaultCorrupt\": %s,\n"
               "  \"username\": \"%s\",\n"
               "  \"pinEnabled\": %s,\n"
               "  \"pinLength\": %u,\n"
               "  \"patternEnabled\": %s,\n"
               "  \"defaultMode\": \"%s\",\n"
               "  \"handedness\": \"%s\",\n"
               "  \"hidePattern\": %s,\n"
               "  \"failCount\": %u,\n"
               "  \"cooldownRemaining\": %u,\n"
               "  \"triesUntilNextLock\": %u,\n"
               "  \"forceNativePassword\": %s,\n"
               "  \"displayStatePresent\": %s,\n"
               "  \"displayRotationDeg\": %u,\n"
               "  \"displayScaleMilli\": %u,\n"
               "  \"autoRotateEnable\": %s,\n"
               "  \"rotationLocked\": %s,\n"
               "  \"dynamicVolumeKeys\": %s\n"
               "}\n",
               isAuthDbEnabled() ? "true" : "false",
               isAutoLoginEnabled() ? "true" : "false",
               isDevAutoLoginBootArgEnabled() ? "true" : "false",
               hasBootAutoLoginMarker() ? "true" : "false",
               vaultOk ? "true" : "false",
               (vaultExists && !vaultOk) ? "true" : "false",
               vaultOk ? env.username.c_str() : "macos",
               (vaultOk && env.pinSlot.enabled) ? "true" : "false",
               (vaultOk && env.pinSlot.enabled) ? env.pinSlot.pinLength : 4u,
               (vaultOk && env.patternSlot.enabled) ? "true" : "false",
               vaultOk ? env.defaultMode.c_str() : "pin",
               vaultOk ? env.handedness.c_str() : "center",
               (vaultOk && env.hidePattern) ? "true" : "false",
               dec.failCount, dec.cooldownRemaining, dec.triesUntilNextLock,
               dec.forceNativePassword ? "true" : "false",
               dstPresent ? "true" : "false",
               dstPresent ? dst.rotationDeg : 0u,
               dstPresent ? dst.scaleMilli : 2500u,
               (dstPresent ? dst.autoRotateEnable : true) ? "true" : "false",
               (dstPresent ? dst.rotationLocked : false) ? "true" : "false",
               (dstPresent ? dst.dynamicVolumeKeys : true) ? "true" : "false");
        return 0;
    }

    if (cmd == "setup-pin" || cmd == "setup-pattern") {
        if (!requireRoot(cmd.c_str())) return 1;
        if (argc < 4) { usage(); return 2; }
        std::string user = argv[2];
        std::string rawSecret = argv[3];
        std::string pass;
        if (!readPasswordArg(argc, argv, 4, pass)) {
            fprintf(stderr, "FAIL: macOS login password required\n");
            return 1;
        }
        if (!verifyMacOSPassword(user, pass)) {
            secureZeroString(pass);
            secureZeroString(rawSecret);
            fprintf(stderr, "FAIL: OpenDirectory rejected password for user '%s'\n", user.c_str());
            return 1;
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(pass);
            secureZeroString(rawSecret);
            fprintf(stderr, "FAIL: could not read IOPlatformUUID\n");
            return 1;
        }
        VaultEnvelope env;
        if (!loadVault(env)) {
            env = VaultEnvelope{};
        }
        env.username = user;

        uint8_t salt[kSaltLen], iv[kIvLen];
        if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) {
            secureZeroString(pass);
            secureZeroString(rawSecret);
            fprintf(stderr, "FAIL: CSPRNG failed\n");
            return 1;
        }

        bool ok = false;
        if (cmd == "setup-pin") {
            std::string norm;
            if (!normalizePin(rawSecret, norm)) {
                secureZeroString(pass);
                secureZeroString(rawSecret);
                fprintf(stderr, "FAIL: PIN must be 4-8 digits\n");
                return 1;
            }
            ok = encryptSlot(norm, pass, user, hwUuid, "pin", salt, iv, kDefaultPbkdf2Iters, env.pinSlot);
            env.pinSlot.pinLength = static_cast<uint32_t>(norm.size());
            if (!env.patternSlot.enabled) env.defaultMode = "pin";
            secureZeroString(norm);
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(rawSecret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(pass);
                secureZeroString(rawSecret);
                fprintf(stderr, "FAIL: pattern must contain >=4 unique 3x3 nodes (0..8)\n");
                return 1;
            }
            std::string canonical = patternToCanonicalString(normNodes);
            ok = encryptSlot(canonical, pass, user, hwUuid, "pattern", salt, iv, kDefaultPbkdf2Iters, env.patternSlot);
            if (!env.pinSlot.enabled) env.defaultMode = "pattern";
            secureZeroString(canonical);
        }
        secureZeroString(pass);
        secureZeroString(rawSecret);

        if (!ok || !saveVault(env)) {
            fprintf(stderr, "FAIL: failed to save encrypted vault\n");
            return 1;
        }
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, static_cast<int64_t>(std::time(nullptr)));
        saveLockout(lst);
        printf("PASS: %s configured for user '%s' (0600 root:wheel, PBKDF2=%u iters, AES-256-GCM)\n",
               cmd.c_str(), user.c_str(), kDefaultPbkdf2Iters);
        return 0;
    }

    if (cmd == "verify-pin" || cmd == "verify-pattern") {
        if (!requireRoot(cmd.c_str())) return 1;
        if (argc < 3) { usage(); return 2; }
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        LockoutState lst = loadLockout();
        LockoutDecision pre = evaluateLockout(lst, now);
        if (!pre.allowed) {
            printf("LOCKED_OUT: failCount=%u cooldownRemaining=%us forceNative=%d\n",
                   pre.failCount, pre.cooldownRemaining, (int)pre.forceNativePassword);
            return 3;
        }
        VaultEnvelope env;
        if (!loadVault(env)) {
            fprintf(stderr, "FAIL: vault missing or corrupt\n");
            return 1;
        }
        std::string hwUuid = getHardwareUuid();
        std::string canonical;
        const VaultSlot *slot = nullptr;
        const char *slotName = nullptr;
        if (cmd == "verify-pin") {
            if (!normalizePin(argv[2], canonical)) {
                fprintf(stderr, "FAIL: invalid PIN format\n");
                return 2;
            }
            slot = &env.pinSlot;
            slotName = "pin";
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(argv[2], rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                fprintf(stderr, "FAIL: invalid pattern format\n");
                return 2;
            }
            canonical = patternToCanonicalString(normNodes);
            slot = &env.patternSlot;
            slotName = "pattern";
        }
        std::string plainPass;
        bool ok = decryptSlot(*slot, canonical, env.username, hwUuid, env.version, slotName, plainPass);
        secureZeroString(canonical);
        if (!ok) {
            LockoutDecision after = recordFailedAttempt(lst, now);
            saveLockout(lst);
            printf("DENIED: failCount=%u cooldownRemaining=%us triesUntilNextLock=%u forceNative=%d\n",
                   after.failCount, after.cooldownRemaining, after.triesUntilNextLock, (int)after.forceNativePassword);
            return 1;
        }
        bool odOk = verifyMacOSPassword(env.username, plainPass);
        secureZeroString(plainPass);
        if (!odOk) {
            printf("PASSWORD_CHANGED: vault decrypted OK but macOS login password changed\n");
            return 4;
        }
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        printf("PASS: %s verified + OpenDirectory match for user '%s'\n", cmd.c_str(), env.username.c_str());
        return 0;
    }

    if (cmd == "set-prefs") {
        if (!requireRoot("set-prefs")) return 1;
        VaultEnvelope env;
        if (!loadVault(env)) {
            fprintf(stderr, "FAIL: vault missing\n");
            return 1;
        }
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--default-mode") == 0 && i + 1 < argc) {
                std::string m = argv[++i];
                if (m == "pin" || m == "pattern") env.defaultMode = m;
            } else if (strcmp(argv[i], "--handedness") == 0 && i + 1 < argc) {
                std::string h = argv[++i];
                if (h == "center" || h == "left" || h == "right") env.handedness = h;
            } else if (strcmp(argv[i], "--hide-pattern") == 0 && i + 1 < argc) {
                env.hidePattern = (strcmp(argv[++i], "1") == 0);
            }
        }
        if (!saveVault(env)) {
            fprintf(stderr, "FAIL: saveVault failed\n");
            return 1;
        }
        printf("PASS: prefs updated (defaultMode=%s handedness=%s hidePattern=%d)\n",
               env.defaultMode.c_str(), env.handedness.c_str(), (int)env.hidePattern);
        return 0;
    }

    if (cmd == "reset-lockout") {
        if (!requireRoot("reset-lockout")) return 1;
        LockoutState lst;
        recordSuccessfulAuth(lst, static_cast<int64_t>(std::time(nullptr)));
        if (!saveLockout(lst)) { fprintf(stderr, "FAIL: saveLockout failed\n"); return 1; }
        printf("PASS: lockout state reset\n");
        return 0;
    }

    if (cmd == "enable-authdb") {
        if (!requireRoot("enable-authdb")) return 1;
        bool keepAuto = false;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--keep-autologin") == 0) keepAuto = true;
        }
        std::string err;
        if (!enableAuthDb(err)) {
            fprintf(stderr, "FAIL: enable-authdb: %s\n", err.c_str());
            return 1;
        }
        if (keepAuto) {
            (void)setAutoLogin(true, "macos");
        }
        printf("PASS: system.login.console updated to OPDUnlockPlugin:pin (autoLogin %s)\n",
               keepAuto ? "kept ON" : "disabled");
        return 0;
    }

    if (cmd == "disable-authdb") {
        if (!requireRoot("disable-authdb")) return 1;
        bool reAuto = false;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--enable-autologin") == 0) reAuto = true;
        }
        std::string err;
        if (!disableAuthDb(reAuto, err)) {
            fprintf(stderr, "FAIL: disable-authdb: %s\n", err.c_str());
            return 1;
        }
        printf("PASS: AuthorizationDB restored to stock (autoLogin=%d)\n", (int)reAuto);
        return 0;
    }

    if (cmd == "autologin") {
        if (!requireRoot("autologin")) return 1;
        if (argc < 3) { usage(); return 2; }
        bool on = (strcmp(argv[2], "on") == 0);
        std::string user = (argc >= 4) ? argv[3] : "macos";
        if (!setAutoLogin(on, user)) {
            fprintf(stderr, "FAIL: autologin toggle failed\n");
            return 1;
        }
        printf("PASS: autoLogin=%s\n", on ? "on" : "off");
        return 0;
    }

    usage();
    return 2;
}
