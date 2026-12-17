// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency protocol & state-machine core for OPD2515 Workstream 2:
//   - A7:   PMK8550 Hardware RTC (PPID 0x061) + SDAM@7100 offset cell guard
//   - A3.3: 80% Charge Limit hysteresis controller (SOCCP OUTPUT_SUSPEND prop=70)
//   - A2.3: Under-OLED tcs3720 auto-brightness curve + hysteresis + smoothing
//   - A2.4: bu52053nvx Hall magnetic cover open/close state machine
//
// Shared directly between kernel drivers and tests/aux_host_test.cpp (Gate C).

#ifndef OPD2515_AUX_PROTO_H
#define OPD2515_AUX_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_aux {

// ---- A7: PMK8550 Hardware RTC (PPID 0x061) & SDAM@7100@0xbc Cell Guard ----
constexpr uint32_t kRtcPpid         = 0x061u;
constexpr uint32_t kSdamPpid        = 0x071u;
constexpr uint8_t  kRtcRegCtrl      = 0x46u;
constexpr uint8_t  kRtcCtrlEnable   = 0x80u;
constexpr uint8_t  kRtcRegReadData  = 0x48u; // 4B LE seconds
constexpr uint8_t  kSdamRtcOffCell  = 0xbcu; // 4B LE offset (unclaimed in OPD2515 live.dts)
constexpr uint64_t kRtcMinValidUnix = 1704067200ULL; // 2024-01-01T00:00:00Z
constexpr uint64_t kRtcMaxValidUnix = 2524608000ULL; // 2050-01-01T00:00:00Z

enum RtcCellState : uint8_t {
    kRtcCellEmpty   = 0,
    kRtcCellValid   = 1,
    kRtcCellForeign = 2,
};

static inline bool rtcDualReadStable(uint32_t prevSec, uint32_t nextSec) {
    return (nextSec - prevSec) <= 1u;
}

static inline RtcCellState rtcClassifyCell(uint32_t cellVal, uint32_t rtcSec,
                                           uint64_t minUnix = kRtcMinValidUnix,
                                           uint64_t maxUnix = kRtcMaxValidUnix) {
    if (cellVal == 0u) return kRtcCellEmpty;
    const uint64_t unixSec = static_cast<uint64_t>(rtcSec) + static_cast<uint64_t>(cellVal);
    if (unixSec >= minUnix && unixSec <= maxUnix) return kRtcCellValid;
    return kRtcCellForeign;
}

static inline bool rtcComputeWallSeconds(uint32_t rtcSec, uint32_t cellVal, uint64_t *outUnix) {
    if (!outUnix) return false;
    if (rtcClassifyCell(cellVal, rtcSec) != kRtcCellValid) return false;
    *outUnix = static_cast<uint64_t>(rtcSec) + static_cast<uint64_t>(cellVal);
    return true;
}

static inline bool rtcComputeNewCell(uint32_t rtcSec, uint64_t targetUnix,
                                     uint32_t existingCell, uint32_t *outCell) {
    if (!outCell) return false;
    if (targetUnix < kRtcMinValidUnix || targetUnix > kRtcMaxValidUnix) return false;
    if (targetUnix <= static_cast<uint64_t>(rtcSec)) return false;
    const uint64_t diff = targetUnix - static_cast<uint64_t>(rtcSec);
    if (diff == 0ULL || diff > 0xffffffffULL) return false;
    // Never overwrite a foreign/unrecognized non-zero cell in SDAM!
    const RtcCellState st = rtcClassifyCell(existingCell, rtcSec);
    if (st == kRtcCellForeign) return false;
    *outCell = static_cast<uint32_t>(diff);
    return true;
}

// ---- A3.3: 80% Charge Limit Hysteresis (SOCCP OUTPUT_SUSPEND prop=70) ----
constexpr uint32_t kSoccpPropOutputSuspend = 70u; // 0x46: val=0 pause charge, val=1 resume charge
constexpr uint32_t kChgLimitMinPct         = 60u;
constexpr uint32_t kChgLimitMaxPct         = 100u;
constexpr uint32_t kChgLimitHystPct        = 5u;

struct ChargeLimitState {
    bool     enabled;
    uint8_t  limitPct;      // e.g. 80
    bool     paused;        // true => prop=70 set to 0 (charging paused, USB still powers system)
    uint32_t pauseCount;
    uint32_t resumeCount;
};

enum ChargeLimitAction : uint8_t {
    kChgActionNone   = 0,
    kChgActionPause  = 1, // send op=0x300 prop=70 val=0
    kChgActionResume = 2, // send op=0x300 prop=70 val=1
};

static inline void chargeLimitInit(ChargeLimitState &st, bool enabled = false, uint8_t limitPct = 80u) {
    st.enabled = enabled;
    st.limitPct = (limitPct < kChgLimitMinPct) ? kChgLimitMinPct
                : (limitPct > kChgLimitMaxPct) ? kChgLimitMaxPct : limitPct;
    st.paused = false;
    st.pauseCount = 0u;
    st.resumeCount = 0u;
}

static inline ChargeLimitAction chargeLimitEval(ChargeLimitState &st,
                                                bool telemetryValid,
                                                bool usbOnline,
                                                uint32_t socPct,
                                                bool inputSuspActive) {
    // Safety: if disabled, invalid telemetry, unplugged, or input_suspend active -> ensure resumed.
    if (!st.enabled || !telemetryValid || !usbOnline || inputSuspActive || st.limitPct >= 100u) {
        if (st.paused) {
            st.paused = false;
            st.resumeCount++;
            return kChgActionResume;
        }
        return kChgActionNone;
    }
    if (socPct < 20u) {
        if (st.paused) {
            st.paused = false;
            st.resumeCount++;
            return kChgActionResume;
        }
        return kChgActionNone;
    }
    const uint32_t resumeFloor = (st.limitPct > kChgLimitHystPct)
                               ? (st.limitPct - kChgLimitHystPct) : 50u;
    if (!st.paused && socPct >= st.limitPct) {
        st.paused = true;
        st.pauseCount++;
        return kChgActionPause;
    }
    if (st.paused && socPct <= resumeFloor) {
        st.paused = false;
        st.resumeCount++;
        return kChgActionResume;
    }
    return kChgActionNone;
}

// ---- A2.3: Under-OLED tcs3720 Auto-Brightness Curve & Smoothing ----
struct AutoBrightnessState {
    bool     enabled;
    int32_t  lastRawMilliLux;
    int32_t  compMilliLux;
    int32_t  anchorMilliLux; // hysteresis anchor
    uint32_t currentPct;     // 1..100
    uint32_t targetPct;      // 1..100
    uint64_t lastStepMs;
    uint32_t updates;
};

static inline void autoBrightnessInit(AutoBrightnessState &st, uint32_t initialPct = 55u) {
    st.enabled = false;
    st.lastRawMilliLux = 0;
    st.compMilliLux = 0;
    st.anchorMilliLux = -1;
    st.currentPct = (initialPct < 1u) ? 1u : (initialPct > 100u ? 100u : initialPct);
    st.targetPct = st.currentPct;
    st.lastStepMs = 0u;
    st.updates = 0u;
}

// Under-OLED emission leakage compensation:
// Stock Android dumpsys_sensorservice measured ~65 lux leakage at DBV 1385 (~40% pct -> ~1.6 lux/pct).
static inline int32_t compensateUnderOledLux(int32_t rawMilliLux, uint32_t oledPct) {
    if (rawMilliLux <= 0) return 0;
    const int32_t leakMilli = static_cast<int32_t>(oledPct) * 1600; // 1.6 lux per %
    const int32_t comp = rawMilliLux - leakMilli;
    return comp > 0 ? comp : 0;
}

// Piece-wise monotonic lux (in milli-lux) -> OLED brightness % [8..100].
static inline uint32_t luxToBrightnessPct(int32_t milliLux) {
    struct Knot { int32_t mlux; uint32_t pct; };
    static const Knot kCurve[] = {
        {       0,   8u },
        {   10000,  18u }, // 10 lux (dim room)
        {   50000,  30u }, // 50 lux (indoor dark)
        {  200000,  46u }, // 200 lux (office)
        {  500000,  62u }, // 500 lux (bright indoor)
        { 1500000,  80u }, // 1500 lux (near window)
        { 5000000, 100u }, // 5000+ lux (outdoor)
    };
    if (milliLux <= kCurve[0].mlux) return kCurve[0].pct;
    constexpr unsigned kN = sizeof(kCurve) / sizeof(kCurve[0]);
    for (unsigned i = 1u; i < kN; ++i) {
        if (milliLux <= kCurve[i].mlux) {
            const int64_t dx = kCurve[i].mlux - kCurve[i - 1].mlux;
            const int64_t dy = static_cast<int64_t>(kCurve[i].pct) - static_cast<int64_t>(kCurve[i - 1].pct);
            const int64_t off = milliLux - kCurve[i - 1].mlux;
            return static_cast<uint32_t>(static_cast<int64_t>(kCurve[i - 1].pct) + (dy * off + dx / 2) / dx);
        }
    }
    return 100u;
}

// Feed a new raw under-OLED lux reading. Returns true if brightness should step to *outPct.
static inline bool autoBrightnessUpdate(AutoBrightnessState &st, int32_t rawMilliLux,
                                        uint32_t liveOledPct, uint64_t nowMs, uint32_t *outPct) {
    st.lastRawMilliLux = rawMilliLux;
    st.currentPct = (liveOledPct < 1u) ? 1u : (liveOledPct > 100u ? 100u : liveOledPct);
    const int32_t comp = compensateUnderOledLux(rawMilliLux, st.currentPct);
    st.compMilliLux = comp;
    if (!st.enabled) return false;

    // Hysteresis deadband: ignore <15% relative change AND <15 lux absolute change
    if (st.anchorMilliLux >= 0) {
        const int32_t diff = (comp >= st.anchorMilliLux) ? (comp - st.anchorMilliLux) : (st.anchorMilliLux - comp);
        const int32_t relThresh = st.anchorMilliLux / 7; // ~14.3%
        const int32_t thresh = (relThresh > 15000) ? relThresh : 15000;
        if (diff < thresh && st.targetPct == st.currentPct) {
            return false;
        }
        if (diff >= thresh) {
            st.anchorMilliLux = comp;
            st.targetPct = luxToBrightnessPct(comp);
        }
    } else {
        st.anchorMilliLux = comp;
        st.targetPct = luxToBrightnessPct(comp);
    }

    if (st.targetPct == st.currentPct) return false;
    // Asymmetric rate limit: brighten every >=250ms (+4%), dim every >=500ms (-2%)
    const bool up = st.targetPct > st.currentPct;
    const uint64_t minGap = up ? 250ULL : 500ULL;
    if (st.lastStepMs != 0u && nowMs - st.lastStepMs < minGap) return false;

    uint32_t next = st.currentPct;
    if (up) {
        const uint32_t step = (st.targetPct - st.currentPct > 4u) ? 4u : (st.targetPct - st.currentPct);
        next = st.currentPct + step;
    } else {
        const uint32_t step = (st.currentPct - st.targetPct > 2u) ? 2u : (st.currentPct - st.targetPct);
        next = st.currentPct - step;
    }
    st.currentPct = next;
    st.lastStepMs = nowMs;
    st.updates++;
    if (outPct) *outPct = next;
    return true;
}

// ---- A2.4: bu52053nvx Hall Magnetic Cover State Machine ----
// Verified polarity on OPD2515: data[0] >= 500 milli => FAR/OPEN, < 500 milli => NEAR/CLOSED.
enum HallAction : uint8_t {
    kHallActionNone       = 0,
    kHallActionCloseSleep = 1,
    kHallActionOpenWake   = 2,
};

struct HallCoverState {
    bool     enabled;
    bool     initialized;
    bool     closed;       // debounced cover state
    uint64_t lastEdgeMs;
    uint32_t closeCount;
    uint32_t openCount;
};

static inline void hallCoverInit(HallCoverState &st, bool enabled = true) {
    st.enabled = enabled;
    st.initialized = false;
    st.closed = false;
    st.lastEdgeMs = 0u;
    st.closeCount = 0u;
    st.openCount = 0u;
}

static inline HallAction hallCoverUpdate(HallCoverState &st, int32_t rawMilli, uint64_t nowMs) {
    const bool isClosed = (rawMilli < 500);
    if (!st.initialized) {
        st.initialized = true;
        st.closed = isClosed;
        st.lastEdgeMs = nowMs;
        return kHallActionNone; // Never trigger sleep/wake on initial state report
    }
    if (isClosed == st.closed) return kHallActionNone;
    // 150 ms edge debounce
    if (nowMs >= st.lastEdgeMs && (nowMs - st.lastEdgeMs) < 150ULL) {
        return kHallActionNone;
    }
    st.closed = isClosed;
    st.lastEdgeMs = nowMs;
    if (!st.enabled) return kHallActionNone;
    if (isClosed) {
        st.closeCount++;
        return kHallActionCloseSleep;
    }
    st.openCount++;
    return kHallActionOpenWake;
}

} // namespace opd2515_aux

#endif // OPD2515_AUX_PROTO_H
