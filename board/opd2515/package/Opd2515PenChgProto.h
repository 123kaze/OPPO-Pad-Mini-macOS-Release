// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-kernel-dependency MT5806 (0x2b)
// magnetic wireless pen charger protocol, packet decoder, and safety state machine.
//
// Shared directly between kernel driver (Opd2515PenChg.cpp) and Mac host
// ASan/UBSan unit tests (tests/penchg_host_test.cpp -> Gate C).
//
// Ground-truth provenance:
//   - capture/live.dts: i2c@890000 (QUP2 SE4, i2c-12) -> pencil-wireless-charger@2b
//   - oplus_wireless_pen_mt5806.ko disassembly (stock OPD2515 FW 0x00020006)
//   - Live Android capture with OPPO Pencil 3 (pen_id=4, FW 0x20006, 6.0V / 130-178mA)

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace opd2515_penchg {

// ---- Hardware constants (TLMM active tile & GPIOs) ----
constexpr uint64_t kTlmmPhys   = 0x0f100000ULL;
constexpr uint64_t kTlmmStride = 0x1000ULL;

constexpr uint32_t kGpioSda      = 117u; // qupv3_se12_i2c_sda_active (QUP2 SE4 L0 mirb)
constexpr uint32_t kGpioScl      = 118u; // qupv3_se12_i2c_scl_active (QUP2 SE4 L1 mirb)
constexpr uint32_t kGpioInt      = 67u;  // 0x43, active-low / falling-edge IRQ input
constexpr uint32_t kGpioSleep    = 105u; // 0x69, gp0: 1=WAKE (I2C active), 0=allow SLEEP
constexpr uint32_t kGpioScanMode = 106u; // 0x6a, gp1: 1=fast scan (screen on), 0=slow (off)
constexpr uint32_t kGpioOffState = 66u;  // 0x42, gp3: 1=TX disabled (OFF), 0=TX allowed (ON)
constexpr uint32_t kGpioSwEn     = 202u; // 0xca, gp2: 1=power ON, 0=power OFF (no hboost)

// ---- MT5806 I2C & register map (16-bit BE reg addr, LE data) ----
constexpr uint8_t  kI2cAddr           = 0x2bu;
constexpr uint16_t kExpectedChipId    = 0x5806u;
constexpr uint32_t kExpectedFwVer     = 0x00020006u;

constexpr uint16_t kRegFwMinor   = 0x0002u; // u16 LE (0x0006)
constexpr uint16_t kRegFwMajor   = 0x0006u; // u16 LE (0x0002)
constexpr uint16_t kRegCmd0      = 0x0008u; // bit5 (0x20) = IRQ_CLR
constexpr uint16_t kRegCmd1      = 0x0009u; // bit6 (0x40) = EPT_CLR/SYNC
constexpr uint16_t kRegCmdSync   = 0x000fu; // write 0x55 to commit cmd bits
constexpr uint16_t kRegIrqStat   = 0x0014u; // u32 LE status
constexpr uint16_t kRegIrqClr    = 0x0018u; // u32 LE write-1-to-clear mask
constexpr uint16_t kRegRxPkt     = 0x0020u; // 9-byte RX Qi packet buffer
constexpr uint16_t kRegIinMa     = 0x008eu; // u16 LE, 1 mA/LSB (read while attached)
constexpr uint16_t kRegVinMv     = 0x0090u; // u16 LE, 1 mV/LSB (read while attached)
constexpr uint16_t kRegEpt       = 0x00b0u; // 4-byte EPT fault bitmask d[0..3]
constexpr uint16_t kRegQMtp      = 0x00e4u; // 10 bytes: q, f, q_var, f_var, crc16 (all u16 LE)
constexpr uint16_t kRegChipId    = 0x166cu; // u16 LE (0x5806)

constexpr uint8_t  kCmd0IrqClrBit = 0x20u;
constexpr uint8_t  kCmd1EptClrBit = 0x40u;
constexpr uint8_t  kCmdSyncMagic  = 0x55u;

// ---- IRQ status bits (0x0014) ----
constexpr uint32_t kIrqSsp          = 1u << 0;  // 0x00000001
constexpr uint32_t kIrqIdp          = 1u << 1;  // 0x00000002
constexpr uint32_t kIrqCfgp         = 1u << 2;  // 0x00000004
constexpr uint32_t kIrqRxRemove     = 1u << 6;  // 0x00000040
constexpr uint32_t kIrqInitDone     = 1u << 9;  // 0x00000200
constexpr uint32_t kIrqRxPkt        = 1u << 11; // 0x00000800
constexpr uint32_t kIrqEpt          = 1u << 15; // 0x00008000
constexpr uint32_t kIrqPing         = 1u << 17; // 0x00020000
constexpr uint32_t kIrqCepTo        = 1u << 20; // 0x00100000
constexpr uint32_t kIrqRppTo        = 1u << 21; // 0x00200000
constexpr uint32_t kIrqPenAttach    = 1u << 25; // 0x02000000
constexpr uint32_t kIrqPosErrRemove = 1u << 26; // 0x04000000
constexpr uint32_t kIrqQcali        = 1u << 27; // 0x08000000
constexpr uint32_t kIrqPosErr       = 1u << 28; // 0x10000000

// ---- EPT fatal fault bits (0x00b0, d[0..3] assembled as u32 LE) ----
constexpr uint32_t kEptOcp     = 1u << 10; // d[1] & 0x04
constexpr uint32_t kEptOvp     = 1u << 11; // d[1] & 0x08
constexpr uint32_t kEptLvp     = 1u << 12; // d[1] & 0x10
constexpr uint32_t kEptFod     = 1u << 13; // d[1] & 0x20
constexpr uint32_t kEptOtp     = 1u << 14; // d[1] & 0x40
constexpr uint32_t kEptPingOvp = 1u << 17; // d[2] & 0x02
constexpr uint32_t kEptPingOcp = 1u << 18; // d[2] & 0x04
constexpr uint32_t kEptFatalMask =
    kEptOcp | kEptOvp | kEptLvp | kEptFod | kEptOtp | kEptPingOvp | kEptPingOcp;

// ---- Stock safety timers & thresholds ----
constexpr uint32_t kAttachMacTimeoutMs  = 5000u;           // 50 * 100ms
constexpr uint32_t kPingTimeoutMs       = 10000u;          // 2500 jiffies @ 250 Hz
constexpr uint32_t kMaxChargeMs         = 120u * 60000u;   // 120 min
constexpr uint8_t  kRechargeSocThresh   = 80u;             // rx,soc_threshold = 0x50
constexpr uint32_t kResetOffMs          = 1000u;
constexpr uint32_t kResetBootMs         = 2500u;

enum StopReason : uint8_t {
    kStopNone        = 0u,
    kStopMacTimeout  = 1u, // No valid MAC within 5s of attach
    kStopSocFull     = 2u, // 0x28 0x17 0x64 (100%); eligible for recharge <= 80%
    kStopTimeExpired = 3u, // 120-min charge timer expired
    kStopRxRequest   = 4u, // 0x28 0x17 <!=100>
    kStopEptFault    = 5u, // Fatal EPT fault; requires power-cycle on remove
    kStopMacInvalid  = 6u, // XOR check failed or mac == 0
    kStopPingTimeout = 7u, // No SSP within 10s of attach
};

enum PktResult : uint8_t {
    kPktIgnored     = 0u,
    kPktMacCheck    = 1u,
    kPktMacHalf     = 2u,
    kPktMacReady    = 3u,
    kPktMacInvalid  = 4u,
    kPktChargeFull  = 5u,
    kPktChargeStop  = 6u,
};

struct GpioOut {
    uint8_t swEn;      // GPIO 202: 1=power ON
    uint8_t sleepWake; // GPIO 105: 1=wake, 0=allow sleep
    uint8_t scanMode;  // GPIO 106: 1=fast, 0=slow
    uint8_t offState;  // GPIO 66:  1=TX OFF, 0=TX ON
};

struct MacAssembler {
    uint8_t chkB6   = 0u;
    uint8_t chkB7   = 0u;
    uint8_t penId   = 0u;
    uint8_t b[3]    = {};
    uint8_t c[3]    = {};
    bool    haveChk = false;
    bool    haveB6  = false;
    bool    haveB7  = false;

    void reset() {
        chkB6 = chkB7 = penId = 0u;
        b[0] = b[1] = b[2] = 0u;
        c[0] = c[1] = c[2] = 0u;
        haveChk = haveB6 = haveB7 = false;
    }
};

struct QMtpCali {
    uint16_t qCnt   = 0u;
    uint16_t fWidth = 0u;
    uint16_t qVar   = 0u;
    uint16_t fVar   = 0u;
    uint16_t crc    = 0u;
    uint16_t calc   = 0u;
    bool     crcOk  = false;
};

struct PenChgState {
    bool       enabled               = false;
    bool       initialized           = false;
    bool       screenOn              = true;
    bool       userTxDisable         = false;
    bool       attached              = false;
    bool       present               = false; // Valid BLE MAC received
    bool       chargeAllow           = false;
    bool       mislocated            = false;
    bool       needPowerCycleOnRem   = false;
    bool       pingTimerActive       = false;
    bool       macTimerActive        = false;
    bool       chargeTimerActive     = false;
    uint8_t    penId                 = 0u;
    uint8_t    rxSoc                 = 0u;
    bool       rxSocValid            = false;
    StopReason stopReason            = kStopNone;
    uint16_t   chipId                = 0u;
    uint32_t   fwVer                 = 0u;
    uint16_t   vinMv                 = 0u;
    uint16_t   iinMa                 = 0u;
    uint32_t   lastEptRaw            = 0u;
    uint32_t   lastEptFatal          = 0u;
    uint64_t   bleMac                = 0ULL;
    uint64_t   attachMs              = 0ULL;
    uint64_t   chargeStartMs         = 0ULL;
    MacAssembler macAsm              = {};
    QMtpCali   qCali                 = {};

    // Zero-silence counters
    uint32_t   irqCount              = 0u;
    uint32_t   pktCount              = 0u;
    uint32_t   pktIgnoredCount       = 0u;
    uint32_t   attachCount           = 0u;
    uint32_t   removeCount           = 0u;
    uint32_t   macOkCount            = 0u;
    uint32_t   macBadCount           = 0u;
    uint32_t   eptCount              = 0u;
    uint32_t   faultCount            = 0u;
    uint32_t   i2cErrCount           = 0u;
};

// ---- Little-endian helpers ----
inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void wrLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

// ---- CRC-16/CCITT-FALSE (poly 0x1021, init 0xffff) ----
inline uint16_t crc16CcittFalse(const uint8_t *data, size_t len) {
    uint16_t crc = 0xffffu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint16_t>(data[i]) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            if (crc & 0x8000u) crc = static_cast<uint16_t>((crc << 1) ^ 0x1021u);
            else crc = static_cast<uint16_t>(crc << 1);
        }
    }
    return crc;
}

inline void parseQMtpCali(const uint8_t raw[10], QMtpCali &out) {
    out.qCnt   = rdLe16(&raw[0]);
    out.fWidth = rdLe16(&raw[2]);
    out.qVar   = rdLe16(&raw[4]);
    out.fVar   = rdLe16(&raw[6]);
    out.crc    = rdLe16(&raw[8]);
    out.calc   = crc16CcittFalse(raw, 8u);
    out.crcOk  = (out.crc == out.calc) && (out.qCnt != 0u || out.fWidth != 0u);
}

// ---- Nibble-deinterleaved BLE MAC decoder ----
inline uint64_t decodeBleMac(const uint8_t b[3], const uint8_t c[3]) {
    const uint8_t y0 = static_cast<uint8_t>(((b[0] & 0x0fu) << 4) | (c[0] >> 4));
    const uint8_t y1 = static_cast<uint8_t>(((b[1] & 0x0fu) << 4) | (c[1] >> 4));
    const uint8_t y2 = static_cast<uint8_t>(((b[2] & 0x0fu) << 4) | (c[2] >> 4));
    const uint8_t y3 = static_cast<uint8_t>(((c[0] & 0x0fu) << 4) | (b[0] >> 4));
    const uint8_t y4 = static_cast<uint8_t>(((c[1] & 0x0fu) << 4) | (b[1] >> 4));
    const uint8_t y5 = static_cast<uint8_t>(((c[2] & 0x0fu) << 4) | (b[2] >> 4));
    return (static_cast<uint64_t>(y5) << 40) |
           (static_cast<uint64_t>(y4) << 32) |
           (static_cast<uint64_t>(y3) << 24) |
           (static_cast<uint64_t>(y2) << 16) |
           (static_cast<uint64_t>(y1) << 8)  |
           static_cast<uint64_t>(y0);
}

inline bool verifyAndDecodeBleMac(const uint8_t b[3], const uint8_t c[3],
                                  uint8_t chkB6, uint8_t chkB7,
                                  uint64_t *outMac) {
    const uint8_t xorB = static_cast<uint8_t>(b[0] ^ b[1] ^ b[2]);
    const uint8_t xorC = static_cast<uint8_t>(c[0] ^ c[1] ^ c[2]);
    const uint64_t mac = decodeBleMac(b, c);
    if (outMac) *outMac = mac;
    return (mac != 0ULL) && (xorB == chkB6) && (xorC == chkB7);
}

inline void formatBleMac(uint64_t mac, char out[18]) {
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 6; ++i) {
        const uint8_t byte = static_cast<uint8_t>((mac >> ((5 - i) * 8)) & 0xffu);
        out[i * 3 + 0] = kHex[byte >> 4];
        out[i * 3 + 1] = kHex[byte & 0x0fu];
        if (i < 5) out[i * 3 + 2] = ':';
    }
    out[17] = '\0';
}

inline const char *penIdName(uint8_t penId) {
    switch (penId) {
        case 4u: return "OPPO Pencil 3";
        default: return "unknown";
    }
}

inline const char *stopReasonName(StopReason r) {
    switch (r) {
        case kStopNone:        return "none";
        case kStopMacTimeout:  return "mac_timeout";
        case kStopSocFull:     return "soc_full";
        case kStopTimeExpired: return "time_expired";
        case kStopRxRequest:   return "rx_request";
        case kStopEptFault:    return "ept_fault";
        case kStopMacInvalid:  return "mac_invalid";
        case kStopPingTimeout: return "ping_timeout";
        default:               return "?";
    }
}

// ---- Proprietary Qi packet parser (0x0020, 9 bytes) ----
inline PktResult parseQiPacket(MacAssembler &a, const uint8_t pkt[9],
                               uint64_t *outMac, uint8_t *outPenId) {
    if (pkt[0] == 0x48u && pkt[1] == 0xc1u) {
        a.haveB6  = false;
        a.haveB7  = false;
        a.chkB7   = pkt[2];
        a.chkB6   = pkt[3];
        a.penId   = pkt[4];
        a.haveChk = true;
        return kPktMacCheck;
    }
    if (pkt[0] == 0x48u && pkt[1] == 0xb6u) {
        a.b[0]   = pkt[2];
        a.b[1]   = pkt[3];
        a.b[2]   = pkt[4];
        a.haveB6 = true;
        if (!a.haveB7) return kPktMacHalf;
    } else if (pkt[0] == 0x48u && pkt[1] == 0xb7u) {
        a.c[0]   = pkt[2];
        a.c[1]   = pkt[3];
        a.c[2]   = pkt[4];
        a.haveB7 = true;
        if (!a.haveB6) return kPktMacHalf;
    } else if (pkt[0] == 0x28u && pkt[1] == 0x17u) {
        return (pkt[2] == 100u) ? kPktChargeFull : kPktChargeStop;
    } else {
        return kPktIgnored;
    }

    // Both b6 and b7 arrived (order-independent)
    uint64_t mac = 0ULL;
    const bool ok = a.haveChk && verifyAndDecodeBleMac(a.b, a.c, a.chkB6, a.chkB7, &mac);
    const uint8_t pid = a.penId;
    a.haveB6 = false;
    a.haveB7 = false;
    if (ok) {
        if (outMac) *outMac = mac;
        if (outPenId) *outPenId = pid;
        return kPktMacReady;
    }
    return kPktMacInvalid;
}

// ---- Desired GPIO levels derived from state ----
inline GpioOut computeGpioOut(const PenChgState &st, bool forceWakeI2c = false) {
    GpioOut g = {0u, 0u, 0u, 1u};
    if (!st.enabled) return g;
    g.swEn = 1u;
    g.sleepWake = forceWakeI2c ? 1u : 0u;
    if (st.attached && st.stopReason == kStopEptFault) {
        g.scanMode = 1u;
    } else {
        g.scanMode = st.screenOn ? 1u : 0u;
    }
    const bool allowTx = st.chargeAllow && !st.userTxDisable;
    g.offState = allowTx ? 0u : 1u;
    return g;
}

// ---- State machine transitions ----
inline void smOnInitDone(PenChgState &st) {
    st.macAsm.reset();
    st.initialized = true;
    st.chargeAllow = true;
    st.stopReason  = kStopNone;
}

inline void smOnAttach(PenChgState &st, uint64_t nowMs) {
    st.attached          = true;
    st.mislocated        = false;
    st.chargeAllow       = true;
    st.stopReason        = kStopNone;
    st.attachMs          = nowMs;
    st.chargeStartMs     = nowMs;
    st.pingTimerActive   = true;
    st.macTimerActive    = true;
    st.chargeTimerActive = true;
    st.macAsm.reset();
    st.attachCount++;
}

inline void smOnSsp(PenChgState &st) {
    st.pingTimerActive = false;
}

inline PktResult smOnRxPacket(PenChgState &st, const uint8_t pkt[9]) {
    st.pktCount++;
    uint64_t mac = 0ULL;
    uint8_t pid = 0u;
    const PktResult r = parseQiPacket(st.macAsm, pkt, &mac, &pid);
    switch (r) {
        case kPktMacReady:
            st.present        = true;
            st.bleMac         = mac;
            st.penId          = pid;
            st.macTimerActive = false;
            st.macOkCount++;
            break;
        case kPktMacInvalid:
            st.chargeAllow       = false;
            st.stopReason        = kStopMacInvalid;
            st.macTimerActive    = false;
            st.chargeTimerActive = false;
            st.macBadCount++;
            st.faultCount++;
            break;
        case kPktChargeFull:
            st.chargeAllow       = false;
            st.stopReason        = kStopSocFull;
            st.chargeTimerActive = false;
            break;
        case kPktChargeStop:
            st.chargeAllow       = false;
            st.stopReason        = kStopRxRequest;
            st.chargeTimerActive = false;
            break;
        case kPktIgnored:
            st.pktIgnoredCount++;
            break;
        default:
            break;
    }
    return r;
}

inline uint32_t smOnEpt(PenChgState &st, const uint8_t raw[4]) {
    st.eptCount++;
    st.lastEptRaw   = rdLe32(raw);
    st.lastEptFatal = st.lastEptRaw & kEptFatalMask;
    if (st.lastEptFatal != 0u) {
        st.chargeAllow         = false;
        st.stopReason          = kStopEptFault;
        st.needPowerCycleOnRem = true;
        st.pingTimerActive     = false;
        st.macTimerActive      = false;
        st.chargeTimerActive   = false;
        st.faultCount++;
    }
    return st.lastEptFatal;
}

// Returns true if caller must perform a hard wls_sw_en power-cycle (fatal EPT recovery).
inline bool smOnRemove(PenChgState &st) {
    const bool needCycle = st.needPowerCycleOnRem || (st.stopReason == kStopEptFault);
    st.attached            = false;
    st.present             = false;
    st.mislocated          = false;
    st.bleMac              = 0ULL;
    st.penId               = 0u;
    st.rxSoc               = 0u;
    st.rxSocValid          = false;
    st.vinMv               = 0u;
    st.iinMa               = 0u;
    st.pingTimerActive     = false;
    st.macTimerActive      = false;
    st.chargeTimerActive   = false;
    st.needPowerCycleOnRem = false;
    st.stopReason          = kStopNone;
    st.chargeAllow         = true;
    st.macAsm.reset();
    st.removeCount++;
    return needCycle;
}

// Updates SOC (pushed from BLE Battery Service / sysctl). Returns true if recharge triggered.
inline bool smSetRxSoc(PenChgState &st, uint8_t soc, uint64_t nowMs) {
    st.rxSoc      = (soc > 100u) ? 100u : soc;
    st.rxSocValid = true;
    if (st.attached && !st.chargeAllow && st.stopReason == kStopSocFull &&
        st.rxSoc <= kRechargeSocThresh) {
        st.chargeAllow       = true;
        st.stopReason        = kStopNone;
        st.chargeStartMs     = nowMs;
        st.chargeTimerActive = true;
        return true;
    }
    return false;
}

// Periodic safety timer tick. Returns true if state stopped charging.
inline bool smTick(PenChgState &st, uint64_t nowMs) {
    if (!st.attached) return false;
    if (st.macTimerActive && !st.present && (nowMs - st.attachMs) >= kAttachMacTimeoutMs) {
        st.macTimerActive    = false;
        st.chargeAllow       = false;
        st.chargeTimerActive = false;
        st.stopReason        = kStopMacTimeout;
        st.faultCount++;
        return true;
    }
    if (st.pingTimerActive && (nowMs - st.attachMs) >= kPingTimeoutMs) {
        st.pingTimerActive   = false;
        st.chargeAllow       = false;
        st.chargeTimerActive = false;
        st.stopReason        = kStopPingTimeout;
        st.faultCount++;
        return true;
    }
    if (st.chargeTimerActive && (nowMs - st.chargeStartMs) >= kMaxChargeMs) {
        st.chargeTimerActive = false;
        st.chargeAllow       = false;
        st.stopReason        = kStopTimeExpired;
        return true;
    }
    return false;
}

} // namespace opd2515_penchg
