// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-kernel-dependency PM8550 MVFlash 4-CH Protocol & Safety Guardrails.
//
// Strictly verified (E3) from stock Android OPD2515_16.0.8.310(CN01):
//   - Device tree: /soc/arbiter@c400000/spmi@c426000/qcom,pm8550@1/led-controller@ee00
//                  /soc/qcom,camera-flash1 (leds = <&led_0>, led-sources = <1 4>)
//   - SPMI v8 Bus 0: SID=1, PID=0xee -> PPID=0x1ee
//   - Identity: REV1(0x00)=0x01, PERPH_TYPE(0x04)=0x18, PERPH_SUBTYPE(0x05)=0x07 (MVFlash 4-CH)
//   - Ghidra decompilation of /vendor_dlkm/lib/modules/leds-qcom-flash.ko (mvflash_4ch_regs)
//     + live 0-01 0xee00..0xeeff IDLE vs TORCH ON (brightness=32 -> 37mA -> 0x42=0x02, 0x45=0x02, 0x46=0x80, 0x4e=0x09)
#ifndef OPD2515_FLASH_PROTO_H
#define OPD2515_FLASH_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_flash {

// SPMI v8 Bus 0 PM8550@1 Flash LED peripheral identity.
constexpr uint32_t kFlashPpid         = 0x1eeu; // SID=1, PID=0xee
constexpr uint8_t  kExpectedPerphType = 0x18u;  // MVFLASH_TYPE
constexpr uint8_t  kExpectedSubtype4C = 0x07u;  // MVFLASH_4CH_SUBTYPE

// Register offsets within 0xee00..0xeeff (verified verbatim against mvflash_4ch_regs).
constexpr uint8_t kRegRev1            = 0x00u;
constexpr uint8_t kRegPerphType       = 0x04u;
constexpr uint8_t kRegPerphSubtype    = 0x05u;
constexpr uint8_t kRegStatus1         = 0x06u; // LED fault (2 bits/ch: open/short)
constexpr uint8_t kRegStatus2         = 0x07u; // bit0=VPH_DROOP, [3:1]=OTST(0x0e), [6:4]=THERM(0x70)
constexpr uint8_t kRegStatus3         = 0x09u; // safety timer fault (2 bits/ch)
constexpr uint8_t kRegModuleStatus    = 0x0au;
constexpr uint8_t kRegLedTimerBase    = 0x3eu; // +ch (0..3)
constexpr uint8_t kRegLedItargetBase  = 0x42u; // +ch (0..3), bits[6:0]
constexpr uint8_t kRegModuleEn        = 0x46u; // bit7 = 0x80
constexpr uint8_t kRegLedIres         = 0x49u; // bits[3:0]: 1=5mA/step (torch), 0=12.5mA/step (flash)
constexpr uint8_t kRegStrobeSelBase   = 0x4au; // +ch (0..3), 0x01=SW strobe
constexpr uint8_t kRegStrobeCtrl      = 0x4eu; // bits[3:0]: 1 bit per channel
constexpr uint8_t kRegThermThrsh      = 0xedu;

// led-0 (/sys/class/leds/yellow:flash-0, bound to camera-flash1): led-sources = <1 4> -> ch0 & ch3.
constexpr uint8_t kLed0ChA            = 0u;
constexpr uint8_t kLed0ChB            = 3u;
constexpr uint8_t kLed0ChCount        = 2u;
constexpr uint8_t kLed0ChMask         = (1u << kLed0ChA) | (1u << kLed0ChB); // 0x09

// Status2 fault/derate bitmasks (verified in qcom_flash_fault_get & update_allowed_flash_current).
constexpr uint8_t kSt2VphDroopMask    = 0x01u;
constexpr uint8_t kSt2OtstMask        = 0x0eu;
constexpr uint8_t kSt2ThermMask       = 0x70u;
constexpr uint8_t kSt2ThermSevereBit  = 0x10u; // bit4 -> cap to 500 mA in stock; torch derates/refuses
constexpr uint8_t kSt2ThermWarnBit    = 0x20u; // bit5 -> cap to 1000 mA in stock

// Hard safety limits for continuous torch operation (never burn LED emitter).
constexpr uint32_t kTorchStepUa       = 5000u;   // 5 mA per channel step when IRES bit = 1
constexpr uint32_t kFlashStepUa       = 12500u;  // 12.5 mA per channel step when IRES bit = 0
constexpr uint32_t kTorchDtMaxMa      = 300u;    // DT led-max-microamp = 300,000 uA
constexpr uint32_t kTorchHardCapMa    = 250u;    // Conservative continuous cap (below 300 mA DT max)
constexpr uint32_t kTorchMinOnMa      = 10u;     // Minimum meaningful non-zero torch current (5 mA x 2 ch)
constexpr uint32_t kTorchOtstCapMa    = 100u;    // Thermal derate cap if OTST warning active
constexpr uint32_t kTorchDefaultSec   = 180u;    // Default auto-off watchdog (3 min)
constexpr uint32_t kTorchMaxSec       = 600u;    // Hard auto-off watchdog ceiling (10 min)
constexpr uint32_t kFlashStrobeMaxMa  = 1000u;   // Conservative single-pulse flash cap (DT max 2000 mA)
constexpr uint32_t kFlashMaxTimeoutMs = 1280u;   // Hardware timer max 1280 ms (10 ms steps)

// 4-step UI brightness preset table (level 0..4 -> mA).
constexpr uint32_t kTorchMaxLevel     = 4u;
constexpr uint32_t kTorchLevelMa[5]   = { 0u, 50u, 100u, 175u, 250u };

enum FlashRejectReason : uint32_t {
    kFlashOk              = 0u,
    kFlashErrNotProbed    = 1u,
    kFlashErrWrongOwner   = 2u, // SPMI APID not owned by EE=0
    kFlashErrBadIdentity  = 3u, // REV/TYPE/SUBTYPE mismatch
    kFlashErrThermFault   = 4u, // STATUS2 THERM bits [6:4] set
    kFlashErrLedFault     = 5u, // STATUS1 open/short on ch0 or ch3
    kFlashErrVphDroop     = 6u, // STATUS2 VPH_DROOP active
    kFlashErrDisplaySleep = 7u, // Refused while screen is asleep
};

struct FlashIdentity {
    uint8_t rev1;
    uint8_t perphType;
    uint8_t perphSubtype;
};

struct FlashHealth {
    uint8_t status1;
    uint8_t status2;
    uint8_t status3;
};

struct TorchPlan {
    bool              enable;
    FlashRejectReason reason;
    uint32_t          clampedMa;
    uint32_t          clampedTimeoutSec;
    uint8_t           itargetCode;   // written to 0x42 and 0x45
    uint8_t           iresOrMask;    // OR into 0x49 (0x09 for torch 5mA/step)
    uint8_t           moduleEnVal;   // 0x80 ON, 0x00 OFF
    uint8_t           strobeSelVal;  // 0x01 SW strobe
    uint8_t           strobeCtrlVal; // 0x09 ON, 0x00 OFF
};

static inline bool verifyIdentity(const FlashIdentity &id) {
    return id.perphType == kExpectedPerphType && id.perphSubtype == kExpectedSubtype4C;
}

// Check if ch0 or ch3 has a latched LED fault in STATUS1 (2 bits per channel).
static inline bool hasLed0Fault(uint8_t status1) {
    const uint8_t ch0Fault = status1 & 0x03u;
    const uint8_t ch3Fault = (status1 >> 6) & 0x03u;
    return ch0Fault != 0u || ch3Fault != 0u;
}

static inline FlashRejectReason checkHealthForTorch(const FlashHealth &h, uint32_t *outCapMa) {
    uint32_t cap = kTorchHardCapMa;
    if ((h.status2 & kSt2ThermMask) != 0u) {
        if (outCapMa) *outCapMa = 0u;
        return kFlashErrThermFault;
    }
    if (hasLed0Fault(h.status1)) {
        if (outCapMa) *outCapMa = 0u;
        return kFlashErrLedFault;
    }
    if ((h.status2 & kSt2VphDroopMask) != 0u) {
        if (outCapMa) *outCapMa = 0u;
        return kFlashErrVphDroop;
    }
    if ((h.status2 & kSt2OtstMask) != 0u) {
        cap = kTorchOtstCapMa;
    }
    if (outCapMa) *outCapMa = cap;
    return kFlashOk;
}

// Exact formula verified verbatim from leds-qcom-flash.ko set_flash_current():
//   per_ch_uA = (total_mA * 1000) / ch_count
//   code      = ((per_ch_uA + 1) > step_uA) ? ((per_ch_uA + 1) / step_uA - 1) : 0
// Example (stock Android live diff): total=37mA, ch=2, step=5000uA -> per_ch=18500 -> (18501/5000)-1 = 2 (0x02).
static inline uint8_t encodeCurrentCode(uint32_t totalMa, uint32_t chCount, uint32_t stepUa) {
    if (totalMa == 0u || chCount == 0u || stepUa == 0u) return 0u;
    const uint32_t perChUa = (totalMa * 1000u) / chCount;
    uint32_t code = 0u;
    if (perChUa + 1u > stepUa) {
        code = ((perChUa + 1u) / stepUa) - 1u;
    }
    if (code > 0x7fu) code = 0x7fu;
    return static_cast<uint8_t>(code);
}

static inline uint32_t decodeTorchCurrentMa(uint8_t code, uint32_t chCount) {
    // Each channel delivers (code + 1) * 5 mA when enabled.
    return (static_cast<uint32_t>(code & 0x7fu) + 1u) * (kTorchStepUa / 1000u) * chCount;
}

static inline uint32_t levelToMa(uint32_t level) {
    if (level > kTorchMaxLevel) level = kTorchMaxLevel;
    return kTorchLevelMa[level];
}

static inline uint32_t maToNearestLevel(uint32_t ma) {
    if (ma == 0u) return 0u;
    for (uint32_t lvl = 1u; lvl <= kTorchMaxLevel; ++lvl) {
        if (ma <= kTorchLevelMa[lvl]) return lvl;
    }
    return kTorchMaxLevel;
}

static inline uint8_t encodeFlashTimerReg(uint32_t timeoutMs) {
    if (timeoutMs == 0u) return 0u;
    if (timeoutMs < 10u) timeoutMs = 10u;
    if (timeoutMs > kFlashMaxTimeoutMs) timeoutMs = kFlashMaxTimeoutMs;
    const uint32_t steps = (timeoutMs / 10u) - 1u;
    return static_cast<uint8_t>(0x80u | (steps & 0x7fu));
}

// Compute safe register programming plan for Torch ON or OFF.
static inline TorchPlan buildTorchPlan(uint32_t reqMa,
                                       uint32_t reqTimeoutSec,
                                       bool displaySleeping,
                                       bool ownerOk,
                                       const FlashIdentity &id,
                                       const FlashHealth &health) {
    TorchPlan p = {};
    if (reqMa == 0u) {
        p.enable            = false;
        p.reason            = kFlashOk;
        p.clampedMa         = 0u;
        p.clampedTimeoutSec = 0u;
        p.itargetCode       = 0u;
        p.iresOrMask        = 0u;
        p.moduleEnVal       = 0x00u;
        p.strobeSelVal      = 0x01u;
        p.strobeCtrlVal     = 0x00u;
        return p;
    }
    if (!ownerOk) {
        p.reason = kFlashErrWrongOwner;
        return p;
    }
    if (!verifyIdentity(id)) {
        p.reason = kFlashErrBadIdentity;
        return p;
    }
    if (displaySleeping) {
        p.reason = kFlashErrDisplaySleep;
        return p;
    }
    uint32_t capMa = kTorchHardCapMa;
    const FlashRejectReason hr = checkHealthForTorch(health, &capMa);
    if (hr != kFlashOk) {
        p.reason = hr;
        return p;
    }
    uint32_t ma = reqMa;
    if (ma < kTorchMinOnMa) ma = kTorchMinOnMa;
    if (ma > capMa) ma = capMa;

    uint32_t sec = (reqTimeoutSec == 0u) ? kTorchDefaultSec : reqTimeoutSec;
    if (sec > kTorchMaxSec) sec = kTorchMaxSec;

    p.enable            = true;
    p.reason            = kFlashOk;
    p.clampedMa         = ma;
    p.clampedTimeoutSec = sec;
    p.itargetCode       = encodeCurrentCode(ma, kLed0ChCount, kTorchStepUa);
    p.iresOrMask        = kLed0ChMask;
    p.moduleEnVal       = 0x80u;
    p.strobeSelVal      = 0x01u;
    p.strobeCtrlVal     = kLed0ChMask; // 0x09 (ch0 + ch3)
    return p;
}

static inline bool isWatchdogExpired(uint64_t nowMs, uint64_t startMs, uint32_t timeoutSec) {
    if (timeoutSec == 0u) return true;
    if (nowMs < startMs) return false;
    return (nowMs - startMs) >= static_cast<uint64_t>(timeoutSec) * 1000ULL;
}

static inline bool verifyOffReadback(uint8_t moduleEnVal, uint8_t strobeCtrlVal) {
    return (moduleEnVal & 0x80u) == 0u && (strobeCtrlVal & kLed0ChMask) == 0u;
}

} // namespace opd2515_flash

#endif // OPD2515_FLASH_PROTO_H
