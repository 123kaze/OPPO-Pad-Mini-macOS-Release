// SPDX-License-Identifier: BSD-2-Clause-Patent
// opd-unlockd — Root LaunchDaemon for OPPO Pad Mini (OPD2515) PIN & Pattern Unlock.
// Owns 0600 root:wheel vault.json + lockout.json, root HID kDevControl (0x27c6:0x9969)
// trackpad<->touch lockscreen guard, and Unix domain socket IPC (/var/run/org.unixnu.opdunlock.sock)
// with strict LOCAL_PEERPID / proc_pidpath / LOCAL_PEERCRED peer verification.

#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <os/log.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <pwd.h>
#include <signal.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "OPDAudioSpinGuard.h"
#include "OPDUnlockCore.h"
#include "OPDUnlockSystem.h"

using namespace opd_unlock;
using namespace opd_unlock_sys;

namespace {

std::mutex gStateMutex;
HidTouchModeGuard gHidGuard;
volatile sig_atomic_t gRunning = 1;

void onSignal(int) {
    gRunning = 0;
}

class AudioSpinGuardRuntime {
public:
    void start() {
        mach_timebase_info(&tb_);
        if (tb_.numer == 0 || tb_.denom == 0) {
            tb_.numer = 1;
            tb_.denom = 1;
        }
        queue_ = dispatch_queue_create("org.unixnu.opdunlock.audioguard", DISPATCH_QUEUE_SERIAL);

        SCDynamicStoreContext ctx = {0, this, nullptr, nullptr, nullptr};
        store_ = SCDynamicStoreCreate(kCFAllocatorDefault, CFSTR("org.unixnu.opd-unlockd.audioguard"),
                                      &AudioSpinGuardRuntime::onStoreCallback, &ctx);
        if (store_) {
            CFStringRef consoleKey = SCDynamicStoreKeyCreateConsoleUser(kCFAllocatorDefault);
            if (consoleKey) {
                CFArrayRef keys = CFArrayCreate(kCFAllocatorDefault,
                                                reinterpret_cast<const void **>(&consoleKey),
                                                1, &kCFTypeArrayCallBacks);
                if (keys) {
                    SCDynamicStoreSetNotificationKeys(store_, keys, nullptr);
                    CFRelease(keys);
                }
                CFRelease(consoleKey);
            }
            SCDynamicStoreSetDispatchQueue(store_, queue_);
        }

        timer_ = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue_);
        dispatch_source_set_timer(timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
        dispatch_source_set_event_handler(timer_, ^{
            this->onTimerTickLocked();
        });
        dispatch_resume(timer_);

        dispatch_sync(queue_, ^{
            started_ = true;
            consoleIsUid0_ = queryConsoleIsUid0Locked(/*fallbackValue=*/false);
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onDaemonStartup(consoleIsUid0_, p.pid, p.isStopped);
            applyDecisionLocked(d, "startup");
            reconcileTimerLocked();
        });
    }

    void notifyTouchAcquire() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            touchAcquired_ = true;
            consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
            reconcileTimerLocked();
        });
    }

    void notifyTouchRelease() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            touchAcquired_ = false;
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onTouchRelease(p.pid, p.isStopped);
            applyDecisionLocked(d, "touch_release");
            consoleIsUid0_ = queryConsoleIsUid0Locked(/*fallbackValue=*/false);
            reconcileTimerLocked();
        });
    }

    void shutdown() {
        if (!queue_) return;
        dispatch_sync(queue_, ^{
            if (!started_) return;
            started_ = false;
            touchAcquired_ = false;
            if (timer_) {
                dispatch_source_cancel(timer_);
                timer_ = nullptr;
                timerArmed_ = false;
            }
            if (store_) {
                SCDynamicStoreSetDispatchQueue(store_, nullptr);
                CFRelease(store_);
                store_ = nullptr;
            }
            AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
            AudioSpinDecision d = guard_.onDaemonShutdown(p.pid, p.isStopped);
            applyDecisionLocked(d, "shutdown");
        });
    }

private:
    struct AudioMxdProbe {
        int32_t  pid        = -1;
        uint64_t cpuTimeNs  = 0;
        bool     hasCpuTime = false;
        bool     isStopped  = false;
    };

    static void onStoreCallback(SCDynamicStoreRef, CFArrayRef, void *info) {
        auto *self = static_cast<AudioSpinGuardRuntime *>(info);
        if (self) self->onConsoleStoreChangedLocked();
    }

    bool queryConsoleIsUid0Locked(bool fallbackValue) const {
        uid_t uid = 0;
        gid_t gid = 0;
        CFStringRef cfUser = SCDynamicStoreCopyConsoleUser(store_, &uid, &gid);
        if (!cfUser) {
            const int scErr = SCError();
            if (scErr == kSCStatusOK || scErr == kSCStatusNoKey) {
                return isConsoleAtLoginWindow(false, 0u, "");
            }
            return fallbackValue;
        }
        char buf[256] = {};
        std::string user;
        if (CFStringGetCString(cfUser, buf, sizeof(buf), kCFStringEncodingUTF8)) {
            user = buf;
        }
        CFRelease(cfUser);
        return isConsoleAtLoginWindow(true, static_cast<uint32_t>(uid), user);
    }

    bool verifyAudioMxdPid(int32_t pid, bool *outStopped = nullptr) const {
        if (pid <= 1) return false;
        struct proc_bsdshortinfo si = {};
        if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &si, sizeof(si)) != static_cast<int>(sizeof(si))) {
            return false;
        }
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        const int pathLen = proc_pidpath(pid, pathBuf, sizeof(pathBuf));
        const std::string path = (pathLen > 0) ? std::string(pathBuf) : std::string();
        if (!isExpectedAudioMxdProcess(si.pbsi_comm, path)) {
            return false;
        }
        if (outStopped) {
            *outStopped = (si.pbsi_status == SSTOP);
        }
        return true;
    }

    AudioMxdProbe probeAudioMxdLocked(bool needCpuTime) {
        AudioMxdProbe out;
        bool stopped = false;
        if (cachedPid_ > 1 && verifyAudioMxdPid(cachedPid_, &stopped)) {
            out.pid = cachedPid_;
            out.isStopped = stopped;
        } else {
            cachedPid_ = -1;
            const int count = proc_listallpids(nullptr, 0);
            if (count > 0) {
                std::vector<pid_t> pids(static_cast<size_t>(count) + 64u, 0);
                const int n = proc_listallpids(pids.data(), static_cast<int>(pids.size() * sizeof(pid_t)));
                for (int i = 0; i < n; ++i) {
                    const pid_t pid = pids[static_cast<size_t>(i)];
                    if (pid <= 1) continue;
                    struct proc_bsdshortinfo si = {};
                    if (proc_pidinfo(pid, PROC_PIDT_SHORTBSDINFO, 0, &si, sizeof(si)) != static_cast<int>(sizeof(si))) {
                        continue;
                    }
                    if (std::strcmp(si.pbsi_comm, "audiomxd") != 0) continue;
                    char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
                    const int pathLen = proc_pidpath(pid, pathBuf, sizeof(pathBuf));
                    const std::string path = (pathLen > 0) ? std::string(pathBuf) : std::string();
                    if (!isExpectedAudioMxdProcess(si.pbsi_comm, path)) continue;
                    cachedPid_ = static_cast<int32_t>(pid);
                    out.pid = cachedPid_;
                    out.isStopped = (si.pbsi_status == SSTOP);
                    break;
                }
            }
        }
        if (needCpuTime && out.pid > 1) {
            struct proc_taskinfo ti = {};
            if (proc_pidinfo(out.pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti)) == static_cast<int>(sizeof(ti))) {
                out.cpuTimeNs = machTicksToNs(ti.pti_total_user + ti.pti_total_system, tb_.numer, tb_.denom);
                out.hasCpuTime = true;
            }
        }
        return out;
    }

    void onConsoleStoreChangedLocked() {
        if (!started_) return;
        consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
        if (!consoleIsUid0_) {
            touchAcquired_ = false;
        }
        AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/false);
        AudioSpinDecision d = guard_.onConsoleUserChanged(consoleIsUid0_, p.pid, p.isStopped);
        applyDecisionLocked(d, "console_user_changed");
        reconcileTimerLocked();
    }

    void onTimerTickLocked() {
        if (!started_) return;
        consoleIsUid0_ = queryConsoleIsUid0Locked(consoleIsUid0_);
        if (!consoleIsUid0_) {
            touchAcquired_ = false;
        }
        AudioMxdProbe p = probeAudioMxdLocked(/*needCpuTime=*/consoleIsUid0_);
        AudioSpinSample s;
        s.nowNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        s.consoleIsUid0 = consoleIsUid0_;
        s.touchAcquired = touchAcquired_;
        s.targetPid = p.pid;
        s.targetCpuTimeNs = p.cpuTimeNs;
        s.targetCpuTimeValid = p.hasCpuTime;
        s.targetIsStopped = p.isStopped;
        AudioSpinDecision d = guard_.evaluateSample(s);
        applyDecisionLocked(d, "tick");
        reconcileTimerLocked();
    }

    void applyDecisionLocked(const AudioSpinDecision &d, const char *reason) {
        if (d.action == AudioSpinAction::StopTarget && d.actionPid > 1) {
            if (!verifyAudioMxdPid(d.actionPid) || kill(d.actionPid, SIGSTOP) != 0) {
                guard_.onStopSignalFailed();
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] audio_spin_guard SIGSTOP skipped/failed pid=%d reason=%{public}s",
                       d.actionPid, reason);
            } else {
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] audio_spin_guard SIGSTOP audiomxd pid=%d cpu=%.1f%% reason=%{public}s",
                       d.actionPid, static_cast<double>(d.cpuPermille) / 10.0, reason);
            }
        } else if (d.action == AudioSpinAction::ResumeTarget && d.actionPid > 1) {
            if (verifyAudioMxdPid(d.actionPid)) {
                const int rc = kill(d.actionPid, SIGCONT);
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] audio_spin_guard SIGCONT audiomxd pid=%d rc=%d reason=%{public}s",
                       d.actionPid, rc, reason);
            }
        }
    }

    void reconcileTimerLocked() {
        if (!timer_) return;
        const bool wantPoll = guard_.shouldPoll(consoleIsUid0_, touchAcquired_);
        if (wantPoll && !timerArmed_) {
            dispatch_source_set_timer(timer_,
                                      dispatch_time(DISPATCH_TIME_NOW, 100LL * NSEC_PER_MSEC),
                                      1ULL * NSEC_PER_SEC,
                                      100ULL * NSEC_PER_MSEC);
            timerArmed_ = true;
        } else if (!wantPoll && timerArmed_) {
            dispatch_source_set_timer(timer_, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
            timerArmed_ = false;
        }
    }

    dispatch_queue_t          queue_         = nullptr;
    dispatch_source_t         timer_         = nullptr;
    SCDynamicStoreRef         store_         = nullptr;
    mach_timebase_info_data_t tb_            = {1, 1};
    AudioSpinGuard            guard_;
    bool                      touchAcquired_ = false;
    bool                      consoleIsUid0_ = false;
    bool                      timerArmed_    = false;
    bool                      started_       = false;
    int32_t                   cachedPid_     = -1;
};

AudioSpinGuardRuntime gAudioSpinGuard;

struct PeerInfo {
    pid_t pid = -1;
    uid_t uid = 65534;
    std::string path;
    bool isRoot = false;
    bool isSecurityAgentHelper = false;
    bool isTrustedUi = false;
};

PeerInfo inspectPeer(int fd) {
    PeerInfo p;
    pid_t pid = -1;
    socklen_t plen = sizeof(pid);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) == 0) {
        p.pid = pid;
        char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath(pid, pathBuf, sizeof(pathBuf)) > 0) {
            p.path = pathBuf;
        }
    }
    struct xucred cred = {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 &&
        cred.cr_version == XUCRED_VERSION) {
        p.uid = cred.cr_uid;
    }
    p.isRoot = (p.uid == 0);
    if (p.path.find("/SecurityAgent.bundle/") != std::string::npos &&
        p.path.find("SecurityAgentHelper") != std::string::npos) {
        p.isSecurityAgentHelper = true;
    }
    if (p.isRoot || p.isSecurityAgentHelper ||
        p.path.find("/OPDTouchControl.app/") != std::string::npos ||
        p.path.find("/opd-unlock-ctl") != std::string::npos) {
        p.isTrustedUi = true;
    }
    return p;
}

std::string jsonBool(bool b) { return b ? "true" : "false"; }

std::string buildStatusJson() {
    VaultEnvelope env;
    bool vaultExists = (access(kVaultPath, F_OK) == 0);
    bool vaultOk = vaultExists && loadVault(env);
    bool vaultCorrupt = vaultExists && !vaultOk;
    LockoutState lst = loadLockout();
    LockoutDecision dec = evaluateLockout(lst, static_cast<int64_t>(std::time(nullptr)));
    DisplayAlignState dst;
    bool dstPresent = loadDisplayState(dst);

    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"authdbEnabled\":" + jsonBool(isAuthDbEnabled());
    resp += ",\"autoLoginEnabled\":" + jsonBool(isAutoLoginEnabled());
    resp += ",\"devAutoLoginBootArg\":" + jsonBool(isDevAutoLoginBootArgEnabled());
    resp += ",\"bootAutoLoginDone\":" + jsonBool(hasBootAutoLoginMarker());
    resp += ",\"vaultPresent\":" + jsonBool(vaultOk);
    resp += ",\"vaultCorrupt\":" + jsonBool(vaultCorrupt);
    resp += ",\"username\":\"" + json_detail::escape(vaultOk ? env.username : "macos") + "\"";
    resp += ",\"pinEnabled\":" + jsonBool(vaultOk && env.pinSlot.enabled);
    resp += ",\"pinLength\":" + std::to_string(vaultOk && env.pinSlot.enabled ? env.pinSlot.pinLength : 4u);
    resp += ",\"patternEnabled\":" + jsonBool(vaultOk && env.patternSlot.enabled);
    resp += ",\"defaultMode\":\"" + json_detail::escape(vaultOk ? env.defaultMode : "pin") + "\"";
    resp += ",\"handedness\":\"" + json_detail::escape(vaultOk ? env.handedness : "center") + "\"";
    resp += ",\"hidePattern\":" + jsonBool(vaultOk && env.hidePattern);
    resp += ",\"failCount\":" + std::to_string(dec.failCount);
    resp += ",\"cooldownRemaining\":" + std::to_string(dec.cooldownRemaining);
    resp += ",\"triesUntilNextLock\":" + std::to_string(dec.triesUntilNextLock);
    resp += ",\"forceNativePassword\":" + jsonBool(dec.forceNativePassword);
    resp += ",\"displayStatePresent\":" + jsonBool(dstPresent);
    resp += ",\"displayRotationDeg\":" + std::to_string(dstPresent ? dst.rotationDeg : 0u);
    resp += ",\"displayScaleMilli\":" + std::to_string(dstPresent ? dst.scaleMilli : 2500u);
    resp += ",\"autoRotateEnable\":" + jsonBool(dstPresent ? dst.autoRotateEnable : true);
    resp += ",\"rotationLocked\":" + jsonBool(dstPresent ? dst.rotationLocked : false);
    resp += ",\"dynamicVolumeKeys\":" + jsonBool(dstPresent ? dst.dynamicVolumeKeys : true);
    resp += "}";
    return resp;
}

std::string buildDisplayStateJson() {
    DisplayAlignState dst;
    bool present = loadDisplayState(dst);
    std::string resp = "{";
    resp += "\"ok\":true";
    resp += ",\"present\":" + jsonBool(present);
    resp += ",\"rotationDeg\":" + std::to_string(present ? dst.rotationDeg : 0u);
    resp += ",\"scaleMilli\":" + std::to_string(present ? dst.scaleMilli : 2500u);
    resp += ",\"autoRotateEnable\":" + jsonBool(present ? dst.autoRotateEnable : true);
    resp += ",\"rotationLocked\":" + jsonBool(present ? dst.rotationLocked : false);
    resp += ",\"dynamicVolumeKeys\":" + jsonBool(present ? dst.dynamicVolumeKeys : true);
    resp += "}";
    return resp;
}

std::string errJson(const std::string &code, const std::string &detail = "") {
    std::string r = "{\"ok\":false,\"error\":\"" + json_detail::escape(code) + "\"";
    if (!detail.empty()) r += ",\"detail\":\"" + json_detail::escape(detail) + "\"";
    r += "}";
    return r;
}

std::string handleRequest(const std::string &req, const PeerInfo &peer) {
    std::string cmd;
    if (!json_detail::findJsonString(req, "cmd", cmd)) {
        return errJson("bad_request", "missing cmd");
    }

    std::lock_guard<std::mutex> lock(gStateMutex);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));

    if (cmd == "status") {
        return buildStatusJson();
    }

    if (cmd == "get_display_state") {
        return buildDisplayStateJson();
    }

    if (cmd == "sync_display_state") {
        if (!peer.isTrustedUi) {
            return errJson("unauthorized");
        }
        DisplayAlignState prev;
        bool hadPrev = loadDisplayState(prev);
        DisplayAlignState next = hadPrev ? prev : DisplayAlignState{};

        uint64_t u64 = 0;
        bool b = false;
        if (json_detail::findJsonU64(req, "rotationDeg", u64)) {
            next.rotationDeg = normalizeDisplayRotationDeg(static_cast<int>(u64));
        }
        if (json_detail::findJsonU64(req, "scaleMilli", u64)) {
            next.scaleMilli = clampDisplayScaleMilli(static_cast<uint32_t>(u64));
        }
        if (json_detail::findJsonBool(req, "autoRotateEnable", b)) {
            next.autoRotateEnable = b;
        }
        if (json_detail::findJsonBool(req, "rotationLocked", b)) {
            next.rotationLocked = b;
        }
        if (json_detail::findJsonBool(req, "dynamicVolumeKeys", b)) {
            next.dynamicVolumeKeys = b;
        }
        next.hasSaved = true;

        if (!hadPrev || !displayAlignStatesEqual(prev, next)) {
            if (!saveDisplayState(next)) {
                return errJson("display_state_save_failed");
            }
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] sync_display_state rot=%u scale=%u autoRot=%d locked=%d dynVol=%d (pid=%d)",
                   next.rotationDeg, next.scaleMilli, (int)next.autoRotateEnable,
                   (int)next.rotationLocked, (int)next.dynamicVolumeKeys, peer.pid);
        }
        bool wsChanged = false;
        bool wsOk = syncSystemWindowServerDisplayRotation(next.rotationDeg, next.scaleMilli, &wsChanged);
        if (wsChanged || !wsOk) {
            os_log(OS_LOG_DEFAULT,
                   "[opd-unlockd] sync_windowserver_displays rot=%u scale=%u ok=%d changed=%d",
                   next.rotationDeg, next.scaleMilli, wsOk ? 1 : 0, wsChanged ? 1 : 0);
        }
        return buildDisplayStateJson();
    }

    if (cmd == "apply_kernel_rot") {
        if (!peer.isSecurityAgentHelper && !peer.isRoot) {
            return errJson("unauthorized");
        }
        DisplayAlignState dst;
        bool hasSaved = loadDisplayState(dst);
        uint64_t u64 = 0;
        uint32_t rotDeg = hasSaved ? dst.rotationDeg : 0u;
        if (json_detail::findJsonU64(req, "rotationDeg", u64)) {
            rotDeg = normalizeDisplayRotationDeg(static_cast<int>(u64));
        }
        bool ok = gHidGuard.writeRotation(rotDeg,
                                          hasSaved ? dst.autoRotateEnable : true,
                                          hasSaved ? dst.rotationLocked : false,
                                          hasSaved ? dst.dynamicVolumeKeys : true);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] apply_kernel_rot rot=%u ok=%d (pid=%d)",
               rotDeg, ok ? 1 : 0, peer.pid);
        return std::string("{\"ok\":") + (ok ? "true" : "false") +
               ",\"rotationDeg\":" + std::to_string(rotDeg) + "}";
    }

    if (cmd == "try_boot_autologin") {
        if (!peer.isSecurityAgentHelper) {
            return errJson("unauthorized");
        }
        const bool bootArgOn = isDevAutoLoginBootArgEnabled();
        const bool autoLoginOn = isAutoLoginEnabled();
        const bool markerDone = hasBootAutoLoginMarker();
        if (!shouldAllowColdBootAutoLogin(bootArgOn, autoLoginOn, markerDone, peer.isSecurityAgentHelper)) {
            const char *why = !bootArgOn ? "boot_arg_disabled"
                            : !autoLoginOn ? "autologin_disabled"
                            : "already_used_this_boot";
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: %{public}s", why);
            return errJson(why);
        }
        std::string user;
        if (!getAutoLoginUser(user)) {
            return errJson("autologin_user_missing");
        }
        std::string plainPass;
        if (!readKcPasswordFile(plainPass)) {
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: /etc/kcpassword unreadable");
            return errJson("kcpassword_missing");
        }
        if (!verifyMacOSPassword(user, plainPass)) {
            secureZeroString(plainPass);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin skipped: /etc/kcpassword password mismatch");
            return errJson("kcpassword_mismatch");
        }
        // Mark BEFORE returning so subsequent power-button locks / logouts ALWAYS show lockscreen UI.
        (void)markBootAutoLoginDone();
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] try_boot_autologin OK for user=%{public}s (autologin=1 cold boot)",
               user.c_str());

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(user) +
                           "\",\"password\":\"" + json_detail::escape(plainPass) + "\"}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "touch_acquire") {
        if (!peer.isSecurityAgentHelper && !peer.isRoot) {
            return errJson("unauthorized");
        }
        uint32_t prev = gHidGuard.acquireDirectTouch();
        gAudioSpinGuard.notifyTouchAcquire();
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] touch_acquire prevMode=%u (pid=%d)", prev, peer.pid);
        return "{\"ok\":true,\"prevMode\":" + std::to_string(prev) + "}";
    }

    if (cmd == "touch_release") {
        if (!peer.isSecurityAgentHelper && !peer.isRoot) {
            return errJson("unauthorized");
        }
        gAudioSpinGuard.notifyTouchRelease();
        uint32_t restored = gHidGuard.releaseDirectTouch();
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] touch_release restoredMode=%u (pid=%d)", restored, peer.pid);
        return "{\"ok\":true,\"restoredMode\":" + std::to_string(restored) + "}";
    }

    if (cmd == "verify_pin" || cmd == "verify_pattern") {
        std::string rawSecret;
        if (!json_detail::findJsonString(req, "secret", rawSecret)) {
            return errJson("bad_request", "missing secret");
        }
        LockoutState lst = loadLockout();
        LockoutDecision pre = evaluateLockout(lst, now);
        if (!pre.allowed) {
            secureZeroString(rawSecret);
            std::string r = "{\"ok\":false,\"error\":\"locked_out\"";
            r += ",\"failCount\":" + std::to_string(pre.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(pre.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(pre.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(pre.forceNativePassword) + "}";
            return r;
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"vault_corrupt\",\"forceNativePassword\":true}";
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(rawSecret);
            return "{\"ok\":false,\"error\":\"hw_uuid_missing\",\"forceNativePassword\":true}";
        }

        std::string canonical;
        const VaultSlot *slot = nullptr;
        const char *slotName = nullptr;
        if (cmd == "verify_pin") {
            if (!normalizePin(rawSecret, canonical)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pin_format");
            }
            slot = &env.pinSlot;
            slotName = "pin";
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(rawSecret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(rawSecret);
                return errJson("invalid_pattern_format");
            }
            canonical = patternToCanonicalString(normNodes);
            slot = &env.patternSlot;
            slotName = "pattern";
        }
        secureZeroString(rawSecret);

        std::string plainPass;
        bool decOk = decryptSlot(*slot, canonical, env.username, hwUuid, env.version, slotName, plainPass);
        secureZeroString(canonical);

        if (!decOk) {
            LockoutDecision after = recordFailedAttempt(lst, now);
            saveLockout(lst);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s failed (failCount=%u cooldown=%us forceNative=%d)",
                   cmd.c_str(), after.failCount, after.cooldownRemaining, (int)after.forceNativePassword);
            std::string r = "{\"ok\":false,\"error\":\"wrong_secret\"";
            r += ",\"failCount\":" + std::to_string(after.failCount);
            r += ",\"cooldownRemaining\":" + std::to_string(after.cooldownRemaining);
            r += ",\"triesUntilNextLock\":" + std::to_string(after.triesUntilNextLock);
            r += ",\"forceNativePassword\":" + jsonBool(after.forceNativePassword) + "}";
            return r;
        }

        // Verify decrypted password still matches live macOS OpenDirectory password (self-healing!)
        if (!verifyMacOSPassword(env.username, plainPass)) {
            secureZeroString(plainPass);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] Vault decrypted OK but macOS password has changed!");
            return "{\"ok\":false,\"error\":\"system_password_changed\",\"forceNativePassword\":true}";
        }

        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s OK for user=%{public}s (peer=%{public}s)",
               cmd.c_str(), env.username.c_str(), peer.isSecurityAgentHelper ? "SecurityAgentHelper" : (peer.isRoot ? "root" : "user"));

        std::string resp = "{\"ok\":true,\"username\":\"" + json_detail::escape(env.username) + "\"";
        // ONLY release decrypted password to verified SecurityAgentHelper-arm64 (never to normal userland apps!)
        if (peer.isSecurityAgentHelper) {
            resp += ",\"password\":\"" + json_detail::escape(plainPass) + "\"";
        }
        resp += "}";
        secureZeroString(plainPass);
        return resp;
    }

    if (cmd == "verify_native") {
        std::string user, pass;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass)) {
            secureZeroString(pass);
            return errJson("bad_request");
        }
        bool ok = verifyMacOSPassword(user, pass);
        secureZeroString(pass);
        if (ok) {
            LockoutState lst = loadLockout();
            recordSuccessfulAuth(lst, now);
            saveLockout(lst);
            os_log(OS_LOG_DEFAULT, "[opd-unlockd] verify_native OK for user=%{public}s; lockout cleared", user.c_str());
            return "{\"ok\":true}";
        }
        return errJson("wrong_password");
    }

    // ---- Admin / Configuration Mutations ----
    if (cmd == "setup_pin" || cmd == "setup_pattern") {
        std::string user, pass, secret;
        if (!json_detail::findJsonString(req, "username", user) ||
            !json_detail::findJsonString(req, "password", pass) ||
            !json_detail::findJsonString(req, "secret", secret)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("bad_request");
        }
        if (!verifyMacOSPassword(user, pass)) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("invalid_macos_password");
        }
        std::string hwUuid = getHardwareUuid();
        if (hwUuid.empty()) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("hw_uuid_missing");
        }

        VaultEnvelope env;
        if (!loadVault(env)) {
            env = VaultEnvelope{};
            env.username = user;
        } else {
            env.username = user;
        }

        uint8_t salt[kSaltLen], iv[kIvLen];
        if (!randomBytes(salt, sizeof(salt)) || !randomBytes(iv, sizeof(iv))) {
            secureZeroString(pass);
            secureZeroString(secret);
            return errJson("rng_failed");
        }

        bool encOk = false;
        if (cmd == "setup_pin") {
            std::string normPin;
            if (!normalizePin(secret, normPin)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pin_format");
            }
            encOk = encryptSlot(normPin, pass, user, hwUuid, "pin", salt, iv, kDefaultPbkdf2Iters, env.pinSlot);
            env.pinSlot.pinLength = static_cast<uint32_t>(normPin.size());
            if (!env.patternSlot.enabled) env.defaultMode = "pin";
            secureZeroString(normPin);
        } else {
            std::vector<uint8_t> rawNodes, normNodes;
            if (!parsePatternString(secret, rawNodes) || !normalizePattern(rawNodes, normNodes)) {
                secureZeroString(pass);
                secureZeroString(secret);
                return errJson("invalid_pattern_format");
            }
            std::string canonical = patternToCanonicalString(normNodes);
            encOk = encryptSlot(canonical, pass, user, hwUuid, "pattern", salt, iv, kDefaultPbkdf2Iters, env.patternSlot);
            if (!env.pinSlot.enabled) env.defaultMode = "pattern";
            secureZeroString(canonical);
        }
        secureZeroString(pass);
        secureZeroString(secret);

        if (!encOk || !saveVault(env)) {
            return errJson("vault_save_failed");
        }
        LockoutState lst = loadLockout();
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] %{public}s saved for user=%{public}s", cmd.c_str(), user.c_str());
        return buildStatusJson();
    }

    if (cmd == "set_prefs") {
        VaultEnvelope env;
        if (!loadVault(env)) {
            return errJson("vault_missing");
        }
        std::string dm, hand;
        bool hp = false;
        if (json_detail::findJsonString(req, "defaultMode", dm)) {
            if ((dm == "pin" && env.pinSlot.enabled) || (dm == "pattern" && env.patternSlot.enabled)) {
                env.defaultMode = dm;
            }
        }
        if (json_detail::findJsonString(req, "handedness", hand)) {
            if (hand == "center" || hand == "left" || hand == "right") {
                env.handedness = hand;
            }
        }
        if (json_detail::findJsonBool(req, "hidePattern", hp)) {
            env.hidePattern = hp;
        }
        if (!saveVault(env)) return errJson("vault_save_failed");
        return buildStatusJson();
    }

    if (cmd == "enable_authdb") {
        if (!peer.isRoot) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        std::string err;
        if (!enableAuthDb(err)) return errJson("enable_authdb_failed", err);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] enable_authdb OK");
        return buildStatusJson();
    }

    if (cmd == "disable_authdb") {
        bool reAuto = false;
        (void)json_detail::findJsonBool(req, "reenableAutoLogin", reAuto);
        if (!peer.isRoot && !peer.isTrustedUi) {
            return errJson("unauthorized");
        }
        std::string err;
        if (!disableAuthDb(reAuto, err)) return errJson("disable_authdb_failed", err);
        os_log(OS_LOG_DEFAULT, "[opd-unlockd] disable_authdb OK (autoLogin=%d)", (int)reAuto);
        return buildStatusJson();
    }

    if (cmd == "reset_lockout") {
        if (!peer.isRoot) {
            std::string user, pass;
            if (!json_detail::findJsonString(req, "username", user) ||
                !json_detail::findJsonString(req, "password", pass) ||
                !verifyMacOSPassword(user, pass)) {
                secureZeroString(pass);
                return errJson("invalid_macos_password");
            }
            secureZeroString(pass);
        }
        LockoutState lst;
        recordSuccessfulAuth(lst, now);
        saveLockout(lst);
        return buildStatusJson();
    }

    return errJson("unknown_cmd", cmd);
}

void handleClient(int cfd) {
    int one = 1;
    setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval tv = { 5, 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    PeerInfo peer = inspectPeer(cfd);
    std::string req;
    char buf[4096];
    ssize_t n;
    while ((n = read(cfd, buf, sizeof(buf))) > 0) {
        req.append(buf, static_cast<size_t>(n));
        if (req.find('\n') != std::string::npos || req.size() > 16384) break;
    }
    secureZero(buf, sizeof(buf));

    std::string resp = handleRequest(req, peer);
    secureZeroString(req);
    resp.push_back('\n');

    size_t off = 0;
    while (off < resp.size()) {
        ssize_t w = write(cfd, resp.data() + off, resp.size() - off);
        if (w <= 0) break;
        off += static_cast<size_t>(w);
    }
    secureZeroString(resp);
    close(cfd);
}

} // namespace

int main() {
    if (getuid() != 0) {
        fprintf(stderr, "opd-unlockd must run as root\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; // No SA_RESTART so SIGTERM/SIGINT wakes accept() for clean SIGCONT shutdown
    sigaction(SIGTERM, &sa, nullptr);
    sigaction(SIGINT, &sa, nullptr);

    ensureBaseDir();
    {
        DisplayAlignState bootDst;
        if (loadDisplayState(bootDst)) {
            bool wsChanged = false;
            bool wsOk = syncSystemWindowServerDisplayRotation(bootDst.rotationDeg, bootDst.scaleMilli, &wsChanged);
            if (wsChanged || !wsOk) {
                os_log(OS_LOG_DEFAULT,
                       "[opd-unlockd] startup sync_windowserver_displays rot=%u scale=%u ok=%d changed=%d",
                       bootDst.rotationDeg, bootDst.scaleMilli, wsOk ? 1 : 0, wsChanged ? 1 : 0);
            }
        }
    }
    gAudioSpinGuard.start();

    unlink(kSockPath);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) {
        perror("socket");
        return 1;
    }
    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, kSockPath, sizeof(addr.sun_path));
    if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        close(sfd);
        return 1;
    }
    chmod(kSockPath, 0666);
    if (listen(sfd, 16) != 0) {
        perror("listen");
        close(sfd);
        return 1;
    }

    os_log(OS_LOG_DEFAULT, "[opd-unlockd] Listening on %{public}s (pid=%d)", kSockPath, getpid());

    while (gRunning) {
        int cfd = accept(sfd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::thread(handleClient, cfd).detach();
    }

    gAudioSpinGuard.shutdown();
    close(sfd);
    unlink(kSockPath);
    return 0;
}
