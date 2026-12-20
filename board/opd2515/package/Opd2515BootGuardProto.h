// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency Dual-Slot Boot Guard protocol & state machine for
// OPPO Pad Mini (OPD2515 / SM8845P).
//
// Shared directly between kernel driver (Opd2515BootGuard.cpp) and Gate C
// Mac host unit test (tests/boot_guard_host_test.cpp), and wire-compatible
// with UniXNU UEFI bootloader (BootGuard.c).
//
// Persistent cross-reset cell: PMK8550 sdam@7100 (PPID 0x071, APID 583, EE=0),
// 4-byte LE cell at offsets 0xb8..0xbb (unclaimed in capture/live.dts, adjacent
// to the verified RTC offset cell at 0xbc..0xbf):
//   byte 0 (0xb8): magic = 0x47 ('G')
//   byte 1 (0xb9): [7:4] version (1) | [3:2] slot (0=none,1=stable,2=next)
//                  | [1] pending | [0] fallback_tripped
//   byte 2 (0xba): fail_count (0..15)
//   byte 3 (0xbb): checksum = (byte0 ^ byte1 ^ byte2 ^ 0xA5)
//
// Fail-closed rule: any non-zero cell that fails magic/version/checksum is
// classified as kBgCellForeign and MUST NEVER be overwritten.

#ifndef OPD2515_BOOT_GUARD_PROTO_H
#define OPD2515_BOOT_GUARD_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_bootguard {

constexpr uint8_t  kSdamBgOffCell      = 0xb8u;
constexpr uint8_t  kSdamBgMemSizeReg   = 0x44u;
constexpr uint8_t  kSdamBgExpectedSize = 0x04u; // 4 * 32 = 128 bytes
constexpr uint8_t  kBgMagic            = 0x47u; // 'G'
constexpr uint8_t  kBgVersion          = 1u;
constexpr uint8_t  kBgChecksumSalt     = 0xa5u;
constexpr uint8_t  kBgMaxFailCap       = 15u;

constexpr uint32_t kBgDefaultTimeoutS  = 120u;
constexpr uint32_t kBgMinTimeoutS      = 30u;
constexpr uint32_t kBgMaxTimeoutS      = 600u;
constexpr uint32_t kBgWsStableTicks    = 3u; // 3 consecutive 2s polls = 6s stable WindowServer

enum BgSlot : uint8_t {
    kBgSlotNone   = 0u,
    kBgSlotStable = 1u,
    kBgSlotNext   = 2u,
};

enum BgCellState : uint8_t {
    kBgCellEmpty   = 0u,
    kBgCellValid   = 1u,
    kBgCellForeign = 2u,
};

struct BgRecord {
    uint8_t slot;            // BgSlot
    bool    pending;         // 1 = boot attempt in flight, awaiting WindowServer confirm
    bool    fallbackTripped; // 1 = max_failures reached, auto-fallback to stable active
    uint8_t failCount;       // 0..15 consecutive unconfirmed attempts
};

static inline uint8_t bgComputeChecksum(uint8_t b0, uint8_t b1, uint8_t b2) {
    return static_cast<uint8_t>((b0 ^ b1 ^ b2 ^ kBgChecksumSalt) & 0xffu);
}

static inline uint32_t bgPack(const BgRecord &rec) {
    const uint8_t slot = (rec.slot <= kBgSlotNext) ? rec.slot : kBgSlotNone;
    const uint8_t fails = (rec.failCount <= kBgMaxFailCap) ? rec.failCount : kBgMaxFailCap;
    const uint8_t b0 = kBgMagic;
    const uint8_t b1 = static_cast<uint8_t>(
        ((kBgVersion & 0x0fu) << 4) |
        ((slot & 0x03u) << 2) |
        (rec.pending ? 0x02u : 0x00u) |
        (rec.fallbackTripped ? 0x01u : 0x00u));
    const uint8_t b2 = fails;
    const uint8_t b3 = bgComputeChecksum(b0, b1, b2);
    return static_cast<uint32_t>(b0) |
           (static_cast<uint32_t>(b1) << 8) |
           (static_cast<uint32_t>(b2) << 16) |
           (static_cast<uint32_t>(b3) << 24);
}

static inline BgCellState bgClassify(uint32_t raw) {
    if (raw == 0u) return kBgCellEmpty;
    const uint8_t b0 = static_cast<uint8_t>(raw & 0xffu);
    const uint8_t b1 = static_cast<uint8_t>((raw >> 8) & 0xffu);
    const uint8_t b2 = static_cast<uint8_t>((raw >> 16) & 0xffu);
    const uint8_t b3 = static_cast<uint8_t>((raw >> 24) & 0xffu);
    if (b0 != kBgMagic) return kBgCellForeign;
    if (((b1 >> 4) & 0x0fu) != kBgVersion) return kBgCellForeign;
    if (((b1 >> 2) & 0x03u) > kBgSlotNext) return kBgCellForeign;
    if (b2 > kBgMaxFailCap) return kBgCellForeign;
    if (b3 != bgComputeChecksum(b0, b1, b2)) return kBgCellForeign;
    return kBgCellValid;
}

static inline bool bgUnpack(uint32_t raw, BgRecord *out) {
    if (!out) return false;
    if (bgClassify(raw) != kBgCellValid) return false;
    const uint8_t b1 = static_cast<uint8_t>((raw >> 8) & 0xffu);
    const uint8_t b2 = static_cast<uint8_t>((raw >> 16) & 0xffu);
    out->slot = static_cast<uint8_t>((b1 >> 2) & 0x03u);
    out->pending = (b1 & 0x02u) != 0u;
    out->fallbackTripped = (b1 & 0x01u) != 0u;
    out->failCount = b2;
    return true;
}

// UEFI bootloader pre-menu decision (mirrors UniXNU BootGuard.c exactly).
struct BgBootDecision {
    bool     useFallback;    // TRUE -> override DefaultIndex to FallbackIndex (stable)
    bool     trippedNow;     // TRUE -> threshold was just reached on this boot
    bool     shouldWrite;    // TRUE -> persist newRaw before menu
    bool     foreignBlocked; // TRUE -> cell holds foreign data; Boot Guard disabled
    uint8_t  failCount;      // updated failure counter
    uint32_t newRaw;         // packed cell to write if shouldWrite == true
};

static inline BgBootDecision bgEvaluateOnBoot(uint32_t rawCell,
                                              bool defaultIsFallback,
                                              uint8_t maxFailures) {
    BgBootDecision d = {};
    if (maxFailures == 0u || defaultIsFallback) {
        return d;
    }
    if (maxFailures > kBgMaxFailCap) maxFailures = kBgMaxFailCap;

    const BgCellState st = bgClassify(rawCell);
    if (st == kBgCellForeign) {
        d.foreignBlocked = true;
        return d;
    }
    if (st == kBgCellEmpty) {
        return d;
    }

    BgRecord rec = {};
    (void)bgUnpack(rawCell, &rec);

    if (rec.fallbackTripped) {
        d.useFallback = true;
        d.failCount = rec.failCount;
        return d;
    }

    if (rec.pending && rec.slot == kBgSlotNext) {
        const uint8_t fails = (rec.failCount < kBgMaxFailCap)
                            ? static_cast<uint8_t>(rec.failCount + 1u) : kBgMaxFailCap;
        d.failCount = fails;
        if (fails >= maxFailures) {
            BgRecord tripped = { kBgSlotStable, false, true, fails };
            d.useFallback = true;
            d.trippedNow = true;
            d.shouldWrite = true;
            d.newRaw = bgPack(tripped);
            return d;
        }
        // Still below threshold: retry next slot once more with incremented failCount.
        return d;
    }

    d.failCount = rec.failCount;
    return d;
}

// Compute the SDAM cell to write right before launching an XNU entry.
static inline bool bgComputeOnLaunch(uint32_t currentRaw,
                                     bool launchingFallback,
                                     bool wasTripped,
                                     uint8_t carryFailCount,
                                     uint32_t *outNewRaw) {
    if (!outNewRaw) return false;
    const BgCellState st = bgClassify(currentRaw);
    if (st == kBgCellForeign) return false;

    if (!launchingFallback) {
        // Launching guarded non-fallback slot (e.g. macos-next).
        // If user manually picked next after a fallback trip, start fresh at failCount=0.
        const uint8_t fails = wasTripped ? 0u : carryFailCount;
        BgRecord armed = { kBgSlotNext, true, false, fails };
        *outNewRaw = bgPack(armed);
        return true;
    }

    // Launching fallback slot (macos-stable): clear pending; preserve tripped state if set.
    BgRecord prev = {};
    const bool valid = (st == kBgCellValid) && bgUnpack(currentRaw, &prev);
    BgRecord stable = {
        kBgSlotStable,
        false,
        valid ? prev.fallbackTripped : wasTripped,
        valid ? prev.failCount : carryFailCount,
    };
    *outNewRaw = bgPack(stable);
    return true;
}

// Kernel-side confirmation once WindowServer is stably alive.
// Returns true if cell should be updated (only clears pending/fails on valid cell;
// refuses foreign cells).
static inline bool bgComputeConfirmHealthy(uint32_t currentRaw, uint32_t *outNewRaw) {
    if (!outNewRaw) return false;
    BgRecord rec = {};
    if (!bgUnpack(currentRaw, &rec)) return false;
    if (!rec.pending && rec.failCount == 0u) return false;
    BgRecord healthy = {
        rec.slot,
        false,
        (rec.slot == kBgSlotNext) ? false : rec.fallbackTripped,
        0u,
    };
    *outNewRaw = bgPack(healthy);
    return true;
}

// Kernel-side pre-WindowServer watchdog evaluation.
enum BgWatchdogAction : uint8_t {
    kBgWdogContinue = 0u,
    kBgWdogConfirm  = 1u,
    kBgWdogReboot   = 2u,
    kBgWdogDone     = 3u,
};

struct BgWatchdogState {
    bool     armed;        // true only when SDAM cell was valid & pending == 1 at boot
    bool     confirmed;
    uint32_t timeoutSec;   // 0 = disabled; otherwise clamped 30..600s
    uint32_t wsStableCnt;  // consecutive polls where WindowServer PID > 1
};

static inline uint32_t bgClampTimeout(uint32_t rawSec) {
    if (rawSec == 0u) return 0u;
    if (rawSec < kBgMinTimeoutS) return kBgMinTimeoutS;
    if (rawSec > kBgMaxTimeoutS) return kBgMaxTimeoutS;
    return rawSec;
}

static inline void bgWatchdogInit(BgWatchdogState &st, uint32_t rawCell, uint32_t timeoutSec) {
    BgRecord rec = {};
    const bool isPending = bgUnpack(rawCell, &rec) && rec.pending;
    st.armed = isPending;
    st.confirmed = false;
    st.timeoutSec = bgClampTimeout(timeoutSec);
    st.wsStableCnt = 0u;
}

static inline BgWatchdogAction bgWatchdogStep(BgWatchdogState &st,
                                              bool wsAlive,
                                              uint32_t uptimeSec) {
    if (st.confirmed) return kBgWdogDone;

    if (wsAlive) {
        st.wsStableCnt++;
        if (st.wsStableCnt >= kBgWsStableTicks) {
            st.confirmed = true;
            return st.armed ? kBgWdogConfirm : kBgWdogDone;
        }
        return kBgWdogContinue;
    }

    st.wsStableCnt = 0u;
    if (st.armed && st.timeoutSec > 0u && uptimeSec >= st.timeoutSec) {
        return kBgWdogReboot;
    }
    return kBgWdogContinue;
}

} // namespace opd2515_bootguard

#endif // OPD2515_BOOT_GUARD_PROTO_H
