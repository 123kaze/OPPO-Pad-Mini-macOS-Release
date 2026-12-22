// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-dependency C++17 state machine & policy for guarding `audiomxd` against
// the macOS UID 0 lock-screen 0ms-backoff spin bug (GitHub Issue #48).
//
// Compiled identically by both production `opd-unlockd.mm` and Gate C host unit
// tests (`tests/unlock_host_test.cpp`).
//
// Root cause summary:
//   When OPDUnlock Path 2B switches the console to `loginwindow` (UID 0) via
//   `SACSwitchToLoginWindow()`, `audioaccessoryd` (LimitLoadToSessionType=Aqua)
//   exits. If an audio session updates state across the switch, `audiomxd`'s
//   `-[MXSessionManager audioAccessoryServerDiedCallback:]` enters a 0ms-backoff
//   infinite loop calling `UpdateAudioState -> SCDynamicStoreCopyConsoleUser`,
//   pinning `audiomxd` (~76% CPU) and `configd` (~41% CPU) until unlock.
//
// Defense-in-depth policy (Layer 2 in `opd-unlockd`):
//   - Engage ONLY while console user is UID 0 (`loginwindow` / no Aqua user).
//   - Zero polling overhead when unlocked and not paused (`shouldPoll == false`).
//   - Trigger `SIGSTOP` only after `audiomxd` sustains >= 30% CPU (300 permille)
//     across >= 2 consecutive valid sample intervals while at UID 0.
//   - Fail-safe `SIGCONT` guarantees:
//       1) Immediate resume on `touch_release`
//       2) Immediate resume on console user transition to UID != 0
//       3) Startup self-heal if `audiomxd` is found stopped (`SSTOP`)
//       4) Unconditional resume on daemon shutdown (`SIGTERM` / `SIGINT` / exit)
//       5) PID verification before every signal to prevent PID reuse races.

#pragma once

#include <cstdint>
#include <limits>
#include <string>

namespace opd_unlock {

struct AudioSpinGuardConfig {
    uint32_t spinThresholdPermille    = 300u;               // >= 30.0% of 1 CPU core
    uint32_t consecutiveSamplesToStop = 2u;                 // >= 2 consecutive intervals above threshold
    uint64_t minSampleIntervalNs      = 250000000ULL;       // 250 ms minimum delta window
    uint64_t maxSampleIntervalNs      = 30000000000ULL;     // 30 s max delta window (sleep/stall reset)
};

enum class AudioSpinAction : uint8_t {
    None = 0,
    StopTarget,     // Verify PID is still audiomxd, then send SIGSTOP
    ResumeTarget,   // Verify PID is still audiomxd, then send SIGCONT
};

struct AudioSpinSample {
    uint64_t nowNs              = 0;      // Monotonic clock in ns
    bool     consoleIsUid0      = false;  // True ONLY when console user is UID 0 / loginwindow / no Aqua user
    bool     touchAcquired      = false;  // True between touch_acquire and touch_release
    int32_t  targetPid          = -1;     // Live verified PID of audiomxd (-1 if absent)
    uint64_t targetCpuTimeNs    = 0;      // Cumulative user+system CPU time in ns
    bool     targetCpuTimeValid = true;   // False if PROC_PIDTASKINFO failed for this tick
    bool     targetIsStopped    = false;  // True if proc bsdinfo reports pbi_status == SSTOP
};

struct AudioSpinDecision {
    AudioSpinAction action          = AudioSpinAction::None;
    int32_t         actionPid       = -1;
    uint32_t        cpuPermille     = 0;
    uint32_t        consecutiveHigh = 0;
    bool            pausedByGuard   = false;
};

// Classify SCDynamicStoreCopyConsoleUser() result into UID-0 lockscreen vs Aqua user.
inline bool isConsoleAtLoginWindow(bool hasConsoleUser, uint32_t consoleUid, const std::string &consoleUser) {
    if (!hasConsoleUser || consoleUser.empty()) return true;
    if (consoleUser == "loginwindow") return true;
    return consoleUid == 0u;
}

// Strict process identity verification before signaling a PID (prevents PID reuse races).
// Requires comm == "audiomxd" AND executable path basename == "audiomxd".
inline bool isExpectedAudioMxdProcess(const std::string &comm, const std::string &execPath) {
    if (comm != "audiomxd") return false;
    if (execPath.empty()) return false;
    const size_t slash = execPath.find_last_of('/');
    const std::string base = (slash == std::string::npos) ? execPath : execPath.substr(slash + 1);
    return base == "audiomxd";
}

// Overflow-safe conversion of Mach absolute time ticks (from PROC_PIDTASKINFO) to nanoseconds.
inline uint64_t machTicksToNs(uint64_t ticks, uint32_t numer, uint32_t denom) {
    if (ticks == 0 || numer == 0 || denom == 0) return 0;
    const unsigned __int128 prod = static_cast<unsigned __int128>(ticks) * static_cast<unsigned __int128>(numer);
    const unsigned __int128 ns = prod / static_cast<unsigned __int128>(denom);
    if (ns > static_cast<unsigned __int128>(std::numeric_limits<uint64_t>::max())) {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(ns);
}

class AudioSpinGuard {
public:
    explicit AudioSpinGuard(const AudioSpinGuardConfig &cfg = AudioSpinGuardConfig{}) : cfg_(cfg) {
        if (cfg_.consecutiveSamplesToStop == 0u) {
            cfg_.consecutiveSamplesToStop = 1u;
        }
    }

    const AudioSpinGuardConfig &config() const { return cfg_; }
    bool isPausedByGuard() const { return pausedByGuard_; }
    int32_t pausedPid() const { return pausedPid_; }
    uint32_t consecutiveHighSamples() const { return consecutiveHigh_; }
    uint32_t lastCpuPermille() const { return lastCpuPermille_; }

    // Zero polling overhead when unlocked, touch is not acquired, and guard has nothing paused.
    bool shouldPoll(bool consoleIsUid0, bool touchAcquired) const {
        return consoleIsUid0 || touchAcquired || pausedByGuard_;
    }

    // Called once on `opd-unlockd` startup to self-heal after any daemon crash/restart.
    // Unconditionally resumes `audiomxd` if it is currently stopped (`SSTOP`).
    AudioSpinDecision onDaemonStartup(bool /*consoleIsUid0*/, int32_t liveTargetPid, bool liveTargetStopped) {
        resetSamplingState();
        pausedByGuard_ = false;
        pausedPid_ = -1;
        AudioSpinDecision d;
        if (liveTargetPid > 0 && liveTargetStopped) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    // Called immediately on `touch_release` IPC from OPDUnlockPlugin.
    // Always clears sampling baseline and immediately resumes any paused/stopped `audiomxd`.
    AudioSpinDecision onTouchRelease(int32_t liveTargetPid, bool liveTargetStopped = false) {
        resetSamplingState();
        AudioSpinDecision d;
        const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
        pausedByGuard_ = false;
        pausedPid_ = -1;
        if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    // Called immediately when SCDynamicStore notifies a console user transition.
    AudioSpinDecision onConsoleUserChanged(bool consoleIsUid0, int32_t liveTargetPid, bool liveTargetStopped = false) {
        AudioSpinDecision d;
        if (!consoleIsUid0) {
            resetSamplingState();
            const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
            pausedByGuard_ = false;
            pausedPid_ = -1;
            if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
                d.action = AudioSpinAction::ResumeTarget;
                d.actionPid = liveTargetPid;
            }
            return d;
        }
        d.pausedByGuard = pausedByGuard_;
        d.consecutiveHigh = consecutiveHigh_;
        d.cpuPermille = lastCpuPermille_;
        return d;
    }

    // Called on SIGTERM / SIGINT / daemon exit: unconditionally resume any paused/stopped `audiomxd`.
    AudioSpinDecision onDaemonShutdown(int32_t liveTargetPid, bool liveTargetStopped = false) {
        resetSamplingState();
        AudioSpinDecision d;
        const bool wasPausedSamePid = (pausedByGuard_ && liveTargetPid > 0 && liveTargetPid == pausedPid_);
        pausedByGuard_ = false;
        pausedPid_ = -1;
        if (wasPausedSamePid || (liveTargetPid > 0 && liveTargetStopped)) {
            d.action = AudioSpinAction::ResumeTarget;
            d.actionPid = liveTargetPid;
        }
        return d;
    }

    // Called if sending SIGSTOP failed (e.g. ESRCH/EPERM or pre-signal PID mismatch)
    // so internal state stays consistent with actual process state.
    void onStopSignalFailed() {
        pausedByGuard_ = false;
        pausedPid_ = -1;
        resetSamplingState();
    }

    // Periodic tick evaluation (invoked ~1s while `shouldPoll` is true).
    AudioSpinDecision evaluateSample(const AudioSpinSample &s) {
        AudioSpinDecision d;

        // 1. Unlocked (Aqua user on console): NEVER pause; immediately resume if paused or stopped.
        if (!s.consoleIsUid0) {
            resetSamplingState();
            const bool wasPausedSamePid = (pausedByGuard_ && s.targetPid > 0 && s.targetPid == pausedPid_);
            pausedByGuard_ = false;
            pausedPid_ = -1;
            if (wasPausedSamePid || (s.targetPid > 0 && s.targetIsStopped)) {
                d.action = AudioSpinAction::ResumeTarget;
                d.actionPid = s.targetPid;
            }
            return d;
        }

        // 2. Locked (consoleIsUid0 == true), but target process is absent.
        if (s.targetPid <= 0) {
            resetSamplingState();
            pausedByGuard_ = false;
            pausedPid_ = -1;
            return d;
        }

        // 3. Already paused by guard while locked.
        if (pausedByGuard_) {
            if (s.targetPid != pausedPid_) {
                // Old audiomxd exited and a new PID appeared; re-track cleanly from baseline.
                pausedByGuard_ = false;
                pausedPid_ = -1;
                if (s.targetCpuTimeValid) {
                    setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
                } else {
                    resetSamplingState();
                }
                return d;
            }
            // If target was externally resumed (CPU time advanced while we thought it was stopped),
            // drop paused state and resume normal spin detection.
            if (s.targetCpuTimeValid && hasBaseline_ && s.targetCpuTimeNs > lastCpuTimeNs_) {
                pausedByGuard_ = false;
                pausedPid_ = -1;
                setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
                return d;
            }
            d.pausedByGuard = true;
            d.cpuPermille = lastCpuPermille_;
            return d;
        }

        // 4. Not paused yet; need valid CPU time sample to compute delta.
        if (!s.targetCpuTimeValid) {
            return d;
        }

        // Establish fresh baseline on first sample, PID change, clock anomaly, or CPU counter reset.
        if (!hasBaseline_ || s.targetPid != trackedPid_ ||
            s.nowNs <= lastSampleNs_ || s.targetCpuTimeNs < lastCpuTimeNs_) {
            setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
            return d;
        }

        const uint64_t dtNs = s.nowNs - lastSampleNs_;
        if (dtNs < cfg_.minSampleIntervalNs) {
            d.consecutiveHigh = consecutiveHigh_;
            d.cpuPermille = lastCpuPermille_;
            return d;
        }
        if (dtNs > cfg_.maxSampleIntervalNs) {
            // Host sleep or long stall: re-baseline without triggering.
            setBaseline(s.targetPid, s.nowNs, s.targetCpuTimeNs);
            return d;
        }

        const uint64_t dCpuNs = s.targetCpuTimeNs - lastCpuTimeNs_;
        const unsigned __int128 permille128 =
            (static_cast<unsigned __int128>(dCpuNs) * 1000u) / static_cast<unsigned __int128>(dtNs);
        const uint32_t permille = (permille128 > static_cast<unsigned __int128>(std::numeric_limits<uint32_t>::max()))
            ? std::numeric_limits<uint32_t>::max()
            : static_cast<uint32_t>(permille128);

        lastSampleNs_ = s.nowNs;
        lastCpuTimeNs_ = s.targetCpuTimeNs;
        lastCpuPermille_ = permille;

        if (permille >= cfg_.spinThresholdPermille) {
            ++consecutiveHigh_;
            if (consecutiveHigh_ >= cfg_.consecutiveSamplesToStop) {
                pausedByGuard_ = true;
                pausedPid_ = s.targetPid;
                consecutiveHigh_ = 0u;
                d.action = AudioSpinAction::StopTarget;
                d.actionPid = s.targetPid;
                d.cpuPermille = permille;
                d.consecutiveHigh = 0u;
                d.pausedByGuard = true;
                return d;
            }
        } else {
            consecutiveHigh_ = 0u;
        }

        d.cpuPermille = permille;
        d.consecutiveHigh = consecutiveHigh_;
        d.pausedByGuard = false;
        return d;
    }

private:
    void setBaseline(int32_t pid, uint64_t nowNs, uint64_t cpuTimeNs) {
        trackedPid_ = pid;
        lastSampleNs_ = nowNs;
        lastCpuTimeNs_ = cpuTimeNs;
        hasBaseline_ = true;
        consecutiveHigh_ = 0u;
        lastCpuPermille_ = 0u;
    }

    void resetSamplingState() {
        trackedPid_ = -1;
        lastSampleNs_ = 0;
        lastCpuTimeNs_ = 0;
        hasBaseline_ = false;
        consecutiveHigh_ = 0u;
        lastCpuPermille_ = 0u;
    }

    AudioSpinGuardConfig cfg_;
    int32_t  trackedPid_      = -1;
    uint64_t lastSampleNs_    = 0;
    uint64_t lastCpuTimeNs_   = 0;
    bool     hasBaseline_     = false;
    uint32_t consecutiveHigh_ = 0u;
    uint32_t lastCpuPermille_ = 0u;
    bool     pausedByGuard_   = false;
    int32_t  pausedPid_       = -1;
};

} // namespace opd_unlock
