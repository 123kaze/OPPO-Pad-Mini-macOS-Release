// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared macOS system utilities for opd-unlock-ctl and opd-unlockd:
//   - OpenDirectory ODRecordVerifyPassword (real macOS password verification)
//   - IOPlatformUUID hardware binding AAD
//   - CSPRNG salt/IV generation (SecRandomCopyBytes)
//   - Atomic 0600 root:wheel Vault & Lockout persistence
//   - AuthorizationDB backup/enable/disable with SHA-256 verification
//   - Zero-TCC root IOKit HID kDevControl (0x27c6:0x9969) touch mode save/restore

#pragma once

#import <Foundation/Foundation.h>
#import <OpenDirectory/OpenDirectory.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/hid/IOHIDManager.h>
#import <Security/Security.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <map>
#include <string>
#include <vector>

#include "OPDUnlockCore.h"
#include "Opd2515TouchGesture.h"

namespace opd_unlock_sys {

static constexpr const char *kBaseDir         = "/Library/Application Support/org.unixnu.OPDUnlock";
static constexpr const char *kBackupDir       = "/Library/Application Support/org.unixnu.OPDUnlock/backup";
static constexpr const char *kVaultPath       = "/Library/Application Support/org.unixnu.OPDUnlock/vault.json";
static constexpr const char *kLockoutPath     = "/Library/Application Support/org.unixnu.OPDUnlock/lockout.json";
static constexpr const char *kDisplayStatePath = "/Library/Application Support/org.unixnu.OPDUnlock/display_state.json";
static constexpr const char *kSockPath            = "/var/run/org.unixnu.opdunlock.sock";
static constexpr const char *kBootAutoLoginMarker = "/var/run/org.unixnu.opdunlock.boot_autologin_done";
static constexpr const char *kKcPasswordPath      = "/etc/kcpassword";
static constexpr const char *kPluginBundle        = "/Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle";
static constexpr const char *kPluginMechanism     = "OPDUnlockPlugin:pin";

inline std::string getHardwareUuid() {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("IOPlatformExpertDevice"));
    if (!svc) return "";
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return "";
    std::string out;
    if (CFGetTypeID(prop) == CFStringGetTypeID()) {
        const char *cstr = [(__bridge NSString *)prop UTF8String];
        if (cstr) out = cstr;
    }
    CFRelease(prop);
    return out;
}

inline bool randomBytes(uint8_t *buf, size_t len) {
    return SecRandomCopyBytes(kSecRandomDefault, len, buf) == errSecSuccess;
}

inline bool verifyMacOSPassword(const std::string &username, const std::string &password) {
    if (username.empty() || password.empty()) return false;
    @autoreleasepool {
        NSError *err = nil;
        ODSession *session = [ODSession defaultSession];
        ODNode *node = [ODNode nodeWithSession:session type:kODNodeTypeLocalNodes error:&err];
        if (!node) return false;
        NSString *u = [NSString stringWithUTF8String:username.c_str()];
        NSString *p = [NSString stringWithUTF8String:password.c_str()];
        if (!u || !p) return false;
        ODRecord *rec = [node recordWithRecordType:kODRecordTypeUsers name:u attributes:nil error:&err];
        if (!rec) return false;
        BOOL ok = [rec verifyPassword:p error:&err];
        return ok == YES;
    }
}

inline bool ensureBaseDir() {
    struct stat st = {};
    if (stat(kBaseDir, &st) != 0) {
        if (mkdir(kBaseDir, 0700) != 0) return false;
    }
    chmod(kBaseDir, 0700);
    chown(kBaseDir, 0, 0);
    return true;
}

inline bool readTextFile(const char *path, std::string &out) {
    out.clear();
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char buf[4096];
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 1024 * 1024) { close(fd); out.clear(); return false; }
    }
    close(fd);
    return n == 0;
}

inline bool writeTextFileAtomic(const char *path, const std::string &content, mode_t mode) {
    if (!ensureBaseDir()) return false;
    std::string tmpPath = std::string(path) + ".tmp." + std::to_string(getpid());
    int fd = open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return false;
    fchmod(fd, mode);
    fchown(fd, 0, 0);
    size_t off = 0;
    while (off < content.size()) {
        ssize_t w = write(fd, content.data() + off, content.size() - off);
        if (w <= 0) { close(fd); unlink(tmpPath.c_str()); return false; }
        off += static_cast<size_t>(w);
    }
    fsync(fd);
    close(fd);
    if (rename(tmpPath.c_str(), path) != 0) {
        unlink(tmpPath.c_str());
        return false;
    }
    chmod(path, mode);
    chown(path, 0, 0);
    return true;
}

inline bool loadVault(opd_unlock::VaultEnvelope &out) {
    std::string json;
    if (!readTextFile(kVaultPath, json)) return false;
    return opd_unlock::parseVaultJson(json, out);
}

inline bool saveVault(const opd_unlock::VaultEnvelope &v) {
    return writeTextFileAtomic(kVaultPath, opd_unlock::serializeVaultJson(v), 0600);
}

inline opd_unlock::LockoutState loadLockout() {
    opd_unlock::LockoutState st;
    std::string json;
    if (readTextFile(kLockoutPath, json)) {
        opd_unlock::LockoutState parsed;
        if (opd_unlock::parseLockoutJson(json, parsed)) st = parsed;
    }
    return st;
}

inline bool saveLockout(const opd_unlock::LockoutState &st) {
    return writeTextFileAtomic(kLockoutPath, opd_unlock::serializeLockoutJson(st), 0600);
}

inline bool loadDisplayState(opd_unlock::DisplayAlignState &out) {
    out = opd_unlock::DisplayAlignState{};
    std::string json;
    if (!readTextFile(kDisplayStatePath, json)) return false;
    return opd_unlock::parseDisplayStateJson(json, out);
}

inline bool saveDisplayState(const opd_unlock::DisplayAlignState &st) {
    return writeTextFileAtomic(kDisplayStatePath, opd_unlock::serializeDisplayStateJson(st), 0600);
}

// Sync macOS system-wide /Library/Preferences/com.apple.windowserver.displays.plist
// ("DisplaySets" & "DisplayAnyUserSets") via native CFPreferences so WindowServer's
// pre-login / cold-boot & SACSwitchToLoginWindow display configuration strictly matches
// the desktop orientation AND HiDPI resolution/scale (preventing tiny 1x loginwindow UI
// and forced mode 0 <-> 4 display reconfigures on lock/unlock).
inline bool syncSystemWindowServerDisplayRotation(uint32_t rotDeg,
                                                  uint32_t scaleMilli = 0u,
                                                  bool *outChanged = nullptr) {
    if (outChanged) *outChanged = false;
    const int targetRot = static_cast<int>(opd_unlock::normalizeDisplayRotationDeg(static_cast<int>(rotDeg)));
    const uint32_t targetScale = opd_unlock::clampDisplayScaleMilli(scaleMilli);
    @autoreleasepool {
        CFStringRef domain = CFSTR("com.apple.windowserver.displays");
        CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);

        auto copyMutableDict = [&](CFStringRef key) -> NSMutableDictionary * {
            CFPropertyListRef raw = CFPreferencesCopyValue(key, domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
            if (!raw) return nil;
            NSMutableDictionary *mut = nil;
            if (CFGetTypeID(raw) == CFDictionaryGetTypeID()) {
                mut = CFBridgingRelease(CFPropertyListCreateDeepCopy(
                    kCFAllocatorDefault, raw, kCFPropertyListMutableContainersAndLeaves));
            }
            CFRelease(raw);
            return [mut isKindOfClass:[NSMutableDictionary class]] ? mut : nil;
        };

        NSMutableDictionary *anyUserSets = copyMutableDict(CFSTR("DisplayAnyUserSets"));
        NSMutableDictionary *displaySets = copyMutableDict(CFSTR("DisplaySets"));
        if (!displaySets && anyUserSets) {
            displaySets = CFBridgingRelease(CFPropertyListCreateDeepCopy(
                kCFAllocatorDefault, (__bridge CFPropertyListRef)anyUserSets,
                kCFPropertyListMutableContainersAndLeaves));
        }
        if (!displaySets && !anyUserSets) {
            return false;
        }

        // Collect all valid CurrentInfo candidates per display UUID from DisplayAnyUserSets
        // and pick the preferred desktop HiDPI config via opd_unlock::selectPreferredDisplayCandidateIndex
        // (MRU-first, single-display, matching desktop scaleMilli — never letting trailing stale 1x entries win).
        NSMutableDictionary<NSString *, NSDictionary *> *bestInfoByUuid = [NSMutableDictionary dictionary];
        if (anyUserSets) {
            NSArray *configs = anyUserSets[@"Configs"];
            if ([configs isKindOfClass:[NSArray class]]) {
                struct UuidPool {
                    std::vector<opd_unlock::DisplayConfigCandidate> metas;
                    std::vector<NSDictionary *> dicts;
                };
                std::map<std::string, UuidPool> pools;
                uint32_t cfgIdx = 0u;
                for (id cfgObj in configs) {
                    const uint32_t thisIdx = cfgIdx++;
                    if (![cfgObj isKindOfClass:[NSDictionary class]]) continue;
                    NSArray *dcs = cfgObj[@"DisplayConfig"];
                    if (![dcs isKindOfClass:[NSArray class]]) continue;
                    const uint32_t dispCount = static_cast<uint32_t>(dcs.count);
                    for (id dcObj in dcs) {
                        if (![dcObj isKindOfClass:[NSDictionary class]]) continue;
                        NSString *uuid = dcObj[@"UUID"];
                        NSDictionary *ci = dcObj[@"CurrentInfo"];
                        if (![uuid isKindOfClass:[NSString class]] || ![ci isKindOfClass:[NSDictionary class]]) continue;
                        NSNumber *w = ci[@"Wide"];
                        NSNumber *h = ci[@"High"];
                        NSNumber *sc = ci[@"Scale"];
                        if (![w isKindOfClass:[NSNumber class]] || ![h isKindOfClass:[NSNumber class]]) continue;
                        if (w.intValue <= 100 || h.intValue <= 100) continue;
                        opd_unlock::DisplayConfigCandidate cand;
                        cand.wide         = static_cast<uint32_t>(w.intValue);
                        cand.high         = static_cast<uint32_t>(h.intValue);
                        cand.scale        = ([sc isKindOfClass:[NSNumber class]] && sc.intValue > 0)
                                                ? static_cast<uint32_t>(sc.intValue)
                                                : 1u;
                        cand.displayCount = dispCount;
                        cand.configIndex  = thisIdx;
                        auto &pool = pools[std::string([uuid UTF8String])];
                        pool.metas.push_back(cand);
                        pool.dicts.push_back(ci);
                    }
                }
                for (const auto &kv : pools) {
                    const int pick = opd_unlock::selectPreferredDisplayCandidateIndex(kv.second.metas, targetScale);
                    if (pick >= 0 && static_cast<size_t>(pick) < kv.second.dicts.size()) {
                        NSString *nsUuid = [NSString stringWithUTF8String:kv.first.c_str()];
                        if (nsUuid) {
                            bestInfoByUuid[nsUuid] = kv.second.dicts[static_cast<size_t>(pick)];
                        }
                    }
                }
            }
        }

        auto patchSet = [&](NSMutableDictionary *root, BOOL syncCurrentInfo) -> BOOL {
            if (!root) return NO;
            BOOL mutated = NO;
            NSMutableArray *configs = root[@"Configs"];
            if (![configs isKindOfClass:[NSMutableArray class]]) return NO;
            for (id cfgObj in configs) {
                if (![cfgObj isKindOfClass:[NSMutableDictionary class]]) continue;
                NSMutableArray *dcs = cfgObj[@"DisplayConfig"];
                if (![dcs isKindOfClass:[NSMutableArray class]]) continue;
                for (id dcObj in dcs) {
                    if (![dcObj isKindOfClass:[NSMutableDictionary class]]) continue;
                    NSMutableDictionary *dc = (NSMutableDictionary *)dcObj;
                    NSNumber *curRot = dc[@"Rotation"];
                    if (![curRot isKindOfClass:[NSNumber class]] || curRot.intValue != targetRot) {
                        dc[@"Rotation"] = @(targetRot);
                        mutated = YES;
                    }
                    if (syncCurrentInfo) {
                        NSString *uuid = dc[@"UUID"];
                        NSDictionary *wantCi = ([uuid isKindOfClass:[NSString class]]) ? bestInfoByUuid[uuid] : nil;
                        if (wantCi) {
                            NSDictionary *curCi = dc[@"CurrentInfo"];
                            if (![curCi isEqual:wantCi]) {
                                dc[@"CurrentInfo"] = [wantCi mutableCopy];
                                mutated = YES;
                            }
                            NSDictionary *curUm = dc[@"UnmirrorInfo"];
                            if ([curUm isKindOfClass:[NSDictionary class]]) {
                                NSNumber *uw = curUm[@"Wide"];
                                if ([uw isKindOfClass:[NSNumber class]] && uw.intValue > 100 && ![curUm isEqual:wantCi]) {
                                    dc[@"UnmirrorInfo"] = [wantCi mutableCopy];
                                    mutated = YES;
                                }
                            }
                        }
                    }
                }
            }
            return mutated;
        };

        BOOL dsChanged = patchSet(displaySets, YES);
        BOOL auChanged = patchSet(anyUserSets, NO);
        if (!dsChanged && !auChanged) {
            return true;
        }
        if (displaySets && dsChanged) {
            CFPreferencesSetValue(CFSTR("DisplaySets"), (__bridge CFPropertyListRef)displaySets,
                                  domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        }
        if (anyUserSets && auChanged) {
            CFPreferencesSetValue(CFSTR("DisplayAnyUserSets"), (__bridge CFPropertyListRef)anyUserSets,
                                  domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        }
        bool syncOk = CFPreferencesSynchronize(domain, kCFPreferencesAnyUser, kCFPreferencesAnyHost) ? true : false;
        if (outChanged) *outChanged = (dsChanged || auChanged);
        return syncOk;
    }
}

inline bool runTask(NSString *launchPath, NSArray<NSString *> *args, NSData *stdinData, std::string *outStdout) {
    @autoreleasepool {
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:launchPath];
        task.arguments = args;
        NSPipe *outPipe = [NSPipe pipe];
        NSPipe *errPipe = [NSPipe pipe];
        task.standardOutput = outPipe;
        task.standardError = errPipe;
        NSPipe *inPipe = nil;
        if (stdinData) {
            inPipe = [NSPipe pipe];
            task.standardInput = inPipe;
        }
        NSError *err = nil;
        if (![task launchAndReturnError:&err]) return false;
        if (inPipe && stdinData) {
            [[inPipe fileHandleForWriting] writeData:stdinData];
            [[inPipe fileHandleForWriting] closeFile];
        }
        NSData *out = [[outPipe fileHandleForReading] readDataToEndOfFile];
        (void)[[errPipe fileHandleForReading] readDataToEndOfFile];
        [task waitUntilExit];
        if (outStdout) {
            if (out && out.length > 0) {
                outStdout->assign(static_cast<const char *>(out.bytes), out.length);
            } else {
                outStdout->clear();
            }
        }
        return task.terminationStatus == 0;
    }
}

inline bool isAuthDbEnabled() {
    @autoreleasepool {
        std::string xml;
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"read", @"system.login.console"], nil, &xml) || xml.empty()) {
            return false;
        }
        NSData *data = [NSData dataWithBytes:xml.data() length:xml.size()];
        NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:data options:0 format:nil error:nil];
        if (![plist isKindOfClass:[NSDictionary class]]) return false;
        NSArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSArray class]]) return false;
        return [mechs containsObject:@(kPluginMechanism)];
    }
}

inline bool getAutoLoginUser(std::string &outUser) {
    outUser.clear();
    @autoreleasepool {
        NSDictionary *d = [NSDictionary dictionaryWithContentsOfFile:@"/Library/Preferences/com.apple.loginwindow.plist"];
        NSString *u = d[@"autoLoginUser"];
        if (![u isKindOfClass:[NSString class]] || u.length == 0) return false;
        const char *cs = [u UTF8String];
        if (!cs || !*cs) return false;
        outUser = cs;
        return true;
    }
}

inline bool isAutoLoginEnabled() {
    std::string u;
    return getAutoLoginUser(u);
}

inline std::string readBootArgs() {
    char buf[2048] = {};
    size_t len = sizeof(buf) - 1;
    if (sysctlbyname("kern.bootargs", buf, &len, nullptr, 0) != 0) {
        return "";
    }
    buf[len] = '\0';
    return std::string(buf);
}

inline bool isDevAutoLoginBootArgEnabled() {
    return opd_unlock::bootArgsHasFlag(readBootArgs(), "autologin", "1");
}

inline bool hasBootAutoLoginMarker() {
    return access(kBootAutoLoginMarker, F_OK) == 0;
}

inline bool markBootAutoLoginDone() {
    int fd = open(kBootAutoLoginMarker, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return false;
    fchmod(fd, 0600);
    fchown(fd, 0, 0);
    const char msg[] = "1\n";
    (void)write(fd, msg, sizeof(msg) - 1);
    close(fd);
    return true;
}

inline bool readKcPasswordFile(std::string &outPass) {
    outPass.clear();
    int fd = open(kKcPasswordPath, O_RDONLY);
    if (fd < 0) return false;
    uint8_t buf[512] = {};
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n <= 0) {
        opd_unlock::secureZero(buf, sizeof(buf));
        return false;
    }
    bool ok = opd_unlock::decodeKcPassword(buf, static_cast<size_t>(n), outPass);
    opd_unlock::secureZero(buf, sizeof(buf));
    return ok;
}

inline bool setAutoLogin(bool enable, const std::string &username = "macos") {
    @autoreleasepool {
        if (enable) {
            return runTask(@"/usr/bin/defaults",
                           @[@"write", @"/Library/Preferences/com.apple.loginwindow",
                             @"autoLoginUser", @"-string", @(username.c_str())],
                           nil, nil);
        } else {
            // Delete key; returns non-zero if already absent, so check after
            (void)runTask(@"/usr/bin/defaults",
                          @[@"delete", @"/Library/Preferences/com.apple.loginwindow", @"autoLoginUser"],
                          nil, nil);
            return !isAutoLoginEnabled();
        }
    }
}

inline bool enableAuthDb(std::string &errMsg) {
    @autoreleasepool {
        // Safety check: refuse to enable if plugin bundle or backup is missing or no vault slot is enabled
        if (access(kPluginBundle, R_OK) != 0) {
            errMsg = "OPDUnlockPlugin.bundle is not installed in /Library/Security/SecurityAgentPlugins/";
            return false;
        }
        NSString *bakPath = [NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir];
        NSData *bakData = [NSData dataWithContentsOfFile:bakPath];
        if (!bakData) {
            errMsg = "Missing backup system.login.console.plist";
            return false;
        }
        opd_unlock::VaultEnvelope env;
        if (!loadVault(env) || (!env.pinSlot.enabled && !env.patternSlot.enabled)) {
            errMsg = "No PIN or pattern configured in vault";
            return false;
        }

        NSError *err = nil;
        NSMutableDictionary *plist = [NSPropertyListSerialization
            propertyListWithData:bakData
                         options:NSPropertyListMutableContainersAndLeaves
                          format:nil
                           error:&err];
        if (![plist isKindOfClass:[NSMutableDictionary class]]) {
            errMsg = "Failed to parse backup system.login.console.plist";
            return false;
        }
        NSMutableArray *mechs = plist[@"mechanisms"];
        if (![mechs isKindOfClass:[NSMutableArray class]]) {
            errMsg = "Invalid mechanisms array in backup";
            return false;
        }

        // Replace loginwindow:login with OPDUnlockPlugin:pin
        NSUInteger idx = [mechs indexOfObject:@"loginwindow:login"];
        if (idx == NSNotFound) {
            errMsg = "loginwindow:login not found in backup mechanisms";
            return false;
        }
        [mechs replaceObjectAtIndex:idx withObject:@(kPluginMechanism)];

        NSData *xml = [NSPropertyListSerialization dataWithPropertyList:plist
                                                                 format:NSPropertyListXMLFormat_v1_0
                                                                options:0
                                                                  error:&err];
        if (!xml) {
            errMsg = "Failed to serialize modified system.login.console plist";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], xml, nil)) {
            errMsg = "security authorizationdb write system.login.console failed";
            return false;
        }
        // Disable AutoLogin so cold boot lands on our PIN/Pattern screen
        setAutoLogin(false);
        return isAuthDbEnabled();
    }
}

inline bool disableAuthDb(bool reenableAutoLogin, std::string &errMsg) {
    @autoreleasepool {
        NSString *bakConsole = [NSString stringWithFormat:@"%s/system.login.console.plist", kBackupDir];
        NSString *bakSS = [NSString stringWithFormat:@"%s/system.login.screensaver.plist", kBackupDir];
        NSData *cData = [NSData dataWithContentsOfFile:bakConsole];
        NSData *sData = [NSData dataWithContentsOfFile:bakSS];
        if (!cData || !sData) {
            errMsg = "Missing AuthDB backup plists";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.console"], cData, nil)) {
            errMsg = "Failed to restore system.login.console";
            return false;
        }
        if (!runTask(@"/usr/bin/security", @[@"authorizationdb", @"write", @"system.login.screensaver"], sData, nil)) {
            errMsg = "Failed to restore system.login.screensaver";
            return false;
        }
        if (reenableAutoLogin) {
            setAutoLogin(true, "macos");
        }
        return !isAuthDbEnabled();
    }
}

// -----------------------------------------------------------------------------
// Root IOKit HID kDevControl (0x27c6:0x9969) Touch Mode Guard
// -----------------------------------------------------------------------------
class HidTouchModeGuard {
public:
    bool readMode(uint32_t &outMode, opd2515_touch::GestureConfig *outCfg = nullptr) {
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            if (devs && CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4] = {};
                CFSetGetValues(devs, (const void **)arr);
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    CFIndex len = sizeof(buf);
                    if (IOHIDDeviceGetReport(arr[0], kIOHIDReportTypeFeature,
                                             opd2515_touch::kTouchCtrlReportId, buf, &len) == kIOReturnSuccess &&
                        len == (CFIndex)sizeof(buf)) {
                        opd2515_touch::TouchControlDecoded dec = {};
                        if (opd2515_touch::decodeTouchControlReport(buf, opd2515_touch::defaultGestureConfig(), dec)) {
                            outMode = dec.mode;
                            if (outCfg) *outCfg = dec.cfg;
                            ok = true;
                        }
                    }
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    bool writeMode(uint32_t newMode) {
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            if (devs && CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4] = {};
                CFSetGetValues(devs, (const void **)arr);
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    opd2515_touch::encodeTouchControlReport(
                        newMode, 0u, opd2515_touch::defaultGestureConfig(),
                        opd2515_touch::kCtrlApplyMode, buf);
                    ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                               opd2515_touch::kTouchCtrlReportId,
                                               buf, sizeof(buf)) == kIOReturnSuccess);
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    // Sync rotation & dynamic-volume-key flags to kernel kDevControl (0x27c6:0x9969)
    // using ONLY kCtrlApplyRotation so existing trackpad gesture settings stay untouched.
    bool writeRotation(uint32_t rotDeg, bool autoRotate, bool rotLocked, bool dynVol) {
        IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
        if (!mgr) return false;
        NSDictionary *match = @{ @(kIOHIDVendorIDKey): @(0x27c6), @(kIOHIDProductIDKey): @(0x9969) };
        IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
        bool ok = false;
        if (IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
            CFSetRef devs = IOHIDManagerCopyDevices(mgr);
            if (devs && CFSetGetCount(devs) > 0) {
                IOHIDDeviceRef arr[4] = {};
                CFSetGetValues(devs, (const void **)arr);
                if (IOHIDDeviceOpen(arr[0], kIOHIDOptionsTypeNone) == kIOReturnSuccess) {
                    opd2515_touch::GestureConfig cfg = opd2515_touch::defaultGestureConfig();
                    uint32_t norm = opd_unlock::normalizeDisplayRotationDeg(static_cast<int>(rotDeg));
                    cfg.displayRotation   = static_cast<uint8_t>((norm / 90u) & 3u);
                    cfg.autoRotateEnable  = autoRotate;
                    cfg.rotationLocked    = rotLocked;
                    cfg.dynamicVolumeKeys = dynVol;
                    uint8_t buf[opd2515_touch::kTouchCtrlReportLen] = {};
                    opd2515_touch::encodeTouchControlReport(
                        opd2515_touch::kModeTouch, 0u, cfg,
                        opd2515_touch::kCtrlApplyRotation, buf);
                    ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                               opd2515_touch::kTouchCtrlReportId,
                                               buf, sizeof(buf)) == kIOReturnSuccess);
                    if (!ok) {
                        ok = (IOHIDDeviceSetReport(arr[0], kIOHIDReportTypeFeature,
                                                   opd2515_touch::kTouchCtrlReportId,
                                                   buf + 1, sizeof(buf) - 1) == kIOReturnSuccess);
                    }
                    IOHIDDeviceClose(arr[0], kIOHIDOptionsTypeNone);
                }
            }
            if (devs) CFRelease(devs);
            IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        }
        CFRelease(mgr);
        return ok;
    }

    // Acquire direct touch for lockscreen: if currently trackpad (4), save and switch to touch (1).
    uint32_t acquireDirectTouch() {
        uint32_t cur = opd2515_touch::kModeTouch;
        if (!readMode(cur)) return 0u;
        if (cur == opd2515_touch::kModeTrackpad) {
            savedMode_ = cur;
            hasSaved_ = true;
            writeMode(opd2515_touch::kModeTouch);
        }
        return cur;
    }

    // Restore previous mode (e.g., trackpad) when leaving unlock UI.
    uint32_t releaseDirectTouch() {
        if (!hasSaved_) return 0u;
        uint32_t target = savedMode_;
        hasSaved_ = false;
        savedMode_ = 0u;
        writeMode(target);
        return target;
    }

private:
    bool     hasSaved_  = false;
    uint32_t savedMode_ = 0u;
};

} // namespace opd_unlock_sys
