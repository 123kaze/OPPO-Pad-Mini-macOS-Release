// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency protocol, register & safety-guard core for OPD2515 67W Fast Charging:
//   - SOCCP PMIC-GLINK (PMIC_RTR_SOCCP_APPS, owner=0x800a) OEM & PPS/PDO framing
//   - Dual SouthChip SC8547D (0x6A) 2:1 charge-pump constants, ADC LSB math, WDT & fault decoder
//   - WAS4783 (0x42) USB D+/D- analog switch state decoder
//   - SuperVOOC v5 (VOOCPHY) 10-bit frame encoder/decoder, cmd 0x0c 14-bit permutation,
//     42-bit svooc_batt_sys_curve framing, voltage/current encoding
//   - Dual-CP hysteresis & strict hardware safety guardrails
//
// Shared directly between Opd2515FastChg.cpp (kernel) and tests/fastchg_host_test.cpp (Gate C).
// Every constant & bitfield below is verified against capture/live.dts, oplus_chg_v2.ko, and
// oplus_typec_switch_i2c.ko (see docs/27-OPD2515-67W快充协议签收与实施方案.md).

#ifndef OPD2515_FASTCHG_PROTO_H
#define OPD2515_FASTCHG_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_fastchg {

// ============================================================================
// 1. Hardware Bus & GPIO Constants (capture/live.dts)
// ============================================================================
constexpr uint64_t kTlmmPhys          = 0x0f100000ULL;
constexpr uint64_t kTlmmStride        = 0x1000ULL;

// Master SC8547D (i2c@1988000 / i2c18)
constexpr uint32_t kGpioMasterSda     = 80u;
constexpr uint32_t kGpioMasterScl     = 81u;
constexpr uint32_t kGpioMasterIrq     = 61u; // 0x3d

// Slave SC8547D (i2c@a8c000 / i2c3)
constexpr uint32_t kGpioSlaveSda      = 44u;
constexpr uint32_t kGpioSlaveScl      = 45u;
constexpr uint32_t kGpioSlaveIrq      = 28u; // 0x1c

// WAS4783 Type-C D+/D- switch (i2c@1990000 / i2c20, shared with TFA9866@34/35)
constexpr uint32_t kGpioSwSda         = 52u;
constexpr uint32_t kGpioSwScl         = 53u;

constexpr uint8_t  kI2cAddrSc8547     = 0x6au;
constexpr uint8_t  kI2cAddrWas4783    = 0x42u;

// ============================================================================
// 2. SOCCP PMIC-GLINK Constants & Framing (owner=0x800a)
// ============================================================================
constexpr uint32_t kBattmgrOwner      = 0x800au;
constexpr uint32_t kMsgTypeReqResp    = 1u;
constexpr uint32_t kMsgTypeNotify     = 2u;

constexpr uint32_t kOpUsbGet          = 0x32u;
constexpr uint32_t kOpSoccpSet        = 0x300u;
constexpr uint32_t kOpSoccpGet        = 0x301u;
constexpr uint32_t kOpPpsReadBuf      = 0x10004u;
constexpr uint32_t kPpsBufMaxBytes    = 512u; // 0x200
constexpr uint32_t kPpsMaxPdos        = 7u;

// SOCCP OEM property IDs (oplus,soccp_support == 1)
constexpr uint32_t kPropIclOrSusp     = 5u;    // uA (0=input_suspend, -1=resume)
constexpr uint32_t kPropChgType       = 7u;
constexpr uint32_t kPropChgSubType    = 8u;
constexpr uint32_t kPropVbusCollapse  = 9u;
constexpr uint32_t kPropCcOrient      = 15u;
constexpr uint32_t kPropTypecMode     = 17u;
constexpr uint32_t kPropPpsStatus     = 28u;   // 0x1c (PPSDB)
constexpr uint32_t kPropPpsVoltMv     = 29u;   // 0x1d (mV)
constexpr uint32_t kPropPpsCurrMa     = 30u;   // 0x1e (mA)
constexpr uint32_t kPropCpWorkStart   = 34u;   // 0x22 (0/1)
constexpr uint32_t kPropPpsAuth       = 37u;   // 0x25
constexpr uint32_t kPropInputPresent  = 45u;   // 0x2d
constexpr uint32_t kPropAiclRerun     = 62u;   // 0x3e
constexpr uint32_t kPropFcc           = 66u;   // 0x42 (uA)
constexpr uint32_t kPropOutputSusp    = 70u;   // 0x46 (0=pause, 1=resume)
constexpr uint32_t kPropFixedPdMv     = 71u;   // 0x47 (mV: 5000/9000/12000 only)
constexpr uint32_t kPropQcMv          = 72u;   // 0x48 (mV: 5000/9000/12000 only)
constexpr uint32_t kPropFvMv          = 104u;  // 0x68 (mV)
constexpr uint32_t kPropPdSvooc       = 121u;  // 0x79
constexpr uint32_t kPropPowerRole     = 126u;  // 0x7e

// Charger type mapping (oplus_chg_8350_get_charger_type)
static inline uint32_t mapChargerType(uint32_t prop7, uint32_t prop8, bool *needProp8 = nullptr) {
    uint32_t t = prop7;
    if (t == 9u) t = 2u;
    else if (t == 17u) t = 9u;
    const bool isPd = (t >= 6u && t <= 8u);
    if (needProp8) *needProp8 = !isPd;
    if (!isPd) {
        if (prop8 == 1u) t = 13u;
        else if (prop8 == 2u) t = 14u;
        else if (prop8 == 4u) t = 11u;
    }
    return t;
}

// Fail-closed guard: ONLY allow switching WAS4783 away from SoC USB (or >5V PD) when SOCCP
// explicitly returned prop7 (valid=true) AND the type is a confirmed non-host wall charger.
// Unknown/unfetched (0 or valid=false), SDP (1), and CDP (3) are strictly rejected!
static inline bool isUsbDataHostType(uint32_t chgType) {
    return chgType == 0u || chgType == 1u || chgType == 3u;
}

static inline bool isConfirmedWallCharger(bool prop7Valid, uint32_t chgType) {
    if (!prop7Valid) return false;
    return chgType == 2u || (chgType >= 4u && chgType <= 14u);
}

static inline bool isValidFixedPdMv(uint32_t mv) {
    return mv == 5000u || mv == 9000u || mv == 12000u;
}

static inline void putLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

static inline uint32_t getLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline void buildSoccpPropGetPkt(uint8_t out[24], uint32_t prop) {
    putLe32(out + 0,  kBattmgrOwner);
    putLe32(out + 4,  kMsgTypeReqResp);
    putLe32(out + 8,  kOpSoccpGet);
    putLe32(out + 12, 0u); // battery_id
    putLe32(out + 16, prop);
    putLe32(out + 20, 0u);
}

static inline void buildSoccpPropSetPkt(uint8_t out[24], uint32_t prop, int32_t val) {
    putLe32(out + 0,  kBattmgrOwner);
    putLe32(out + 4,  kMsgTypeReqResp);
    putLe32(out + 8,  kOpSoccpSet);
    putLe32(out + 12, 0u); // battery_id
    putLe32(out + 16, prop);
    putLe32(out + 20, static_cast<uint32_t>(val));
}

static inline void buildPpsReadBufReqPkt(uint8_t out[16]) {
    putLe32(out + 0,  kBattmgrOwner);
    putLe32(out + 4,  kMsgTypeReqResp);
    putLe32(out + 8,  kOpPpsReadBuf);
    putLe32(out + 12, kPpsBufMaxBytes); // 0x200
}

struct PdoInfo {
    uint32_t raw;
    uint8_t  type;   // 0=Fixed, 3=PPS APDO
    uint16_t minMv;
    uint16_t maxMv;
    uint16_t maxMa;
};

static inline PdoInfo decodePdo(uint32_t raw) {
    PdoInfo info = {};
    info.raw = raw;
    info.type = static_cast<uint8_t>((raw >> 30) & 0x3u);
    if (info.type == 0u) {
        const uint32_t mv = ((raw >> 10) & 0x3ffu) * 50u;
        const uint32_t ma = (raw & 0x3ffu) * 10u;
        info.minMv = static_cast<uint16_t>(mv);
        info.maxMv = static_cast<uint16_t>(mv);
        info.maxMa = static_cast<uint16_t>(ma);
    } else if (info.type == 3u) {
        info.minMv = static_cast<uint16_t>(((raw >> 8) & 0xffu) * 100u);
        info.maxMv = static_cast<uint16_t>(((raw >> 17) & 0xffu) * 100u);
        info.maxMa = static_cast<uint16_t>((raw & 0xffu) * 50u);
    }
    return info;
}

// Parse RX packet of opcode 0x10004 (up to 528 bytes):
//   +0x00..+0x08 hdr, +0x0c data[512] (u32 words: [0]=imax, [1]=vmax, [2..8]=PDOs), +0x20c size.
static inline bool parsePpsReadBufResp(const uint8_t *msg, uint32_t len,
                                       uint32_t outPdos[kPpsMaxPdos], uint32_t *outCount,
                                       uint32_t *outVmax, uint32_t *outImax) {
    if (!msg || len < 16u || len > 12u + kPpsBufMaxBytes + 4u) return false;
    if (getLe32(msg + 0) != kBattmgrOwner || getLe32(msg + 8) != kOpPpsReadBuf) return false;
    uint32_t dataBytes = len - 12u;
    if (len >= 12u + kPpsBufMaxBytes + 4u) {
        const uint32_t declared = getLe32(msg + 12u + kPpsBufMaxBytes);
        if (declared == 0u || declared > kPpsBufMaxBytes) return false;
        dataBytes = declared;
    } else if (dataBytes > kPpsBufMaxBytes) {
        dataBytes = kPpsBufMaxBytes;
    }
    const uint32_t words = dataBytes / 4u;
    if (outImax) *outImax = (words >= 1u) ? getLe32(msg + 12u) : 0u;
    if (outVmax) *outVmax = (words >= 2u) ? getLe32(msg + 16u) : 0u;
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < kPpsMaxPdos; ++i) {
        uint32_t w = (words > 2u + i) ? getLe32(msg + 20u + i * 4u) : 0u;
        if (outPdos) outPdos[i] = w;
        if (w != 0u) cnt = i + 1u;
    }
    if (outCount) *outCount = cnt;
    return true;
}

// ============================================================================
// 3. WAS4783 USB D+/D- Switch Constants (oplus_typec_switch_i2c.ko)
// ============================================================================
constexpr uint8_t kWasRegDeviceId     = 0x00u;
constexpr uint8_t kWasRegSwEnable     = 0x04u;
constexpr uint8_t kWasRegSwSelect     = 0x05u;
constexpr uint8_t kWasRegSwStatus0    = 0x06u;

constexpr uint8_t kWasIdWas4783       = 0x31u;
constexpr uint8_t kWasSelUsb          = 0x18u; // DP1/DN1 -> AP USB 2.0
constexpr uint8_t kWasSelFastChg      = 0x80u; // DP2/DN2 -> SC8547D VOOCPHY/UFCS
constexpr uint8_t kWasEnDefault       = 0x98u;
constexpr uint8_t kWasEnOpen          = 0x80u;

enum WasRoute : uint8_t {
    kWasRouteOpen    = 0,
    kWasRouteUsb     = 1, // (status0 & 0x0f) == 0x05
    kWasRouteAudio   = 2, // (dn==2 || dp==2)
    kWasRouteFastChg = 3, // (status0 & 0x0f) == 0x0f
    kWasRouteMixed   = 4,
};

static inline WasRoute decodeWas4783Route(uint8_t status0) {
    const uint8_t dn = status0 & 0x03u;
    const uint8_t dp = (status0 >> 2) & 0x03u;
    if (dn == 2u || dp == 2u) return kWasRouteAudio;
    if (dn == 1u && dp == 1u) return kWasRouteUsb;
    if (dn == 3u && dp == 3u) return kWasRouteFastChg;
    if (dn == 0u && dp == 0u) return kWasRouteOpen;
    return kWasRouteMixed;
}

static inline const char *wasRouteStr(WasRoute r) {
    switch (r) {
    case kWasRouteOpen:    return "OPEN";
    case kWasRouteUsb:     return "USB(DP1/DN1)";
    case kWasRouteAudio:   return "AUDIO";
    case kWasRouteFastChg: return "FASTCHG(DP2/DN2)";
    default:               return "MIXED";
    }
}

// ============================================================================
// 4. SC8547D Charge Pump Constants, ADC, Watchdog & Faults (oplus_chg_v2.ko)
// ============================================================================
constexpr uint8_t kScRegVbatOvp       = 0x00u;
constexpr uint8_t kScRegVbatOvpAlm    = 0x01u;
constexpr uint8_t kScRegVacOvp        = 0x02u;
constexpr uint8_t kScRegVbusOvp       = 0x04u;
constexpr uint8_t kScRegIbusOcp       = 0x05u;
constexpr uint8_t kScRegConvStat      = 0x06u; // bit2=CP_SWITCHING_STAT, bit7=TSD, bit3=SS_TO, bit0=PIN_DIAG
constexpr uint8_t kScRegChgCtrl       = 0x07u; // bit7=CHG_EN, bit6=REG_RST; read resets WDT
constexpr uint8_t kScRegSsTimeout     = 0x08u; // bits[7:5]
constexpr uint8_t kScRegCtrl2Wdt      = 0x09u; // bit7=1:1 bypass (0=2:1), bit3=WDT_FLAG, bits[2:0]=WDT_TIME
constexpr uint8_t kScRegPmid2Out0     = 0x0cu;
constexpr uint8_t kScRegPmid2Out1     = 0x0du; // bit3=UVP, bit2=OVP
constexpr uint8_t kScRegIntStat       = 0x0eu;
constexpr uint8_t kScRegIntFlag       = 0x0fu; // bit7=VOUT_OVP,6=VBAT_OVP,5=IBAT_OCP,4=VBUS_OVP,3=IBUS_OCP
constexpr uint8_t kScRegIntMask       = 0x10u;
constexpr uint8_t kScRegAdcCtrl       = 0x11u; // bit7=ADC_EN, bit5=ADC_FREEZE
constexpr uint8_t kScRegAdcIbusHi     = 0x13u; // 0x13..0x1c: 10 bytes (5 × 12-bit BE)
constexpr uint8_t kScRegDpdmCtrl      = 0x21u;
constexpr uint8_t kScRegVoocCtrl0     = 0x22u;
constexpr uint8_t kScRegVoocCtrl      = 0x2bu; // 0x81 = VOOC_EN | HANDSHAKE_EN
constexpr uint8_t kScRegVoocTxHi      = 0x2cu;
constexpr uint8_t kScRegVoocTxLo      = 0x2du;
constexpr uint8_t kScRegVoocRxData    = 0x2eu;
constexpr uint8_t kScRegVoocFlag      = 0x2fu; // bit0=RX_START, bit1=RX_DONE, bit2=TX_DONE, bit3=TX_FAIL
constexpr uint8_t kScRegVoocIntMask   = 0x30u;
constexpr uint8_t kScRegVoocPreHi     = 0x31u;
constexpr uint8_t kScRegVoocPreLo     = 0x32u;
constexpr uint8_t kScRegVoocCfg       = 0x33u; // 0xd1
constexpr uint8_t kScRegVoocMisc      = 0x34u; // 0x60
constexpr uint8_t kScRegDeviceId      = 0x36u; // 0x49 = SC8547D, 0x4a = SC8547G
constexpr uint8_t kScRegOtgCtrl       = 0x3bu; // bit2 = always_otg_en
constexpr uint8_t kScRegAuxCtrl       = 0x3cu; // 0x60

constexpr uint8_t kScId8547D          = 0x49u;
constexpr uint8_t kScId8547G          = 0x4au;

// Stock DT protection encodings for OPD2515
constexpr uint8_t kScDtVbatOvp        = 0x36u; // 0x20 | (0x36 & 0x1f)
constexpr uint8_t kScDtVbusOvp        = 0x5au;
constexpr uint8_t kScDtIbusOcpMaster  = 0x2fu; // 0x20 | 0x0f
constexpr uint8_t kScDtIbusOcpSlave   = 0x2eu; // 0x20 | 0x0e

// Fault bitmask synthesized from 4 bytes: reg 0x06, 0x09, 0x0d, 0x0f
enum ScFaultBit : uint32_t {
    kScFaultTsd          = 1u << 0,
    kScFaultSsTimeout    = 1u << 1,
    kScFaultPinDiag      = 1u << 2,
    kScFaultWdt          = 1u << 3,
    kScFaultPmidUvp      = 1u << 4,
    kScFaultPmidOvp      = 1u << 5,
    kScFaultVoutOvp      = 1u << 6,
    kScFaultVbatOvp      = 1u << 7,
    kScFaultIbatOcp      = 1u << 8,
    kScFaultVbusOvp      = 1u << 9,
    kScFaultIbusOcp      = 1u << 10,
};

static inline uint32_t decodeSc8547Faults(uint8_t r06, uint8_t r09, uint8_t r0d, uint8_t r0f) {
    uint32_t f = 0u;
    if (r06 & 0x80u) f |= kScFaultTsd;
    if (r06 & 0x08u) f |= kScFaultSsTimeout;
    if (r06 & 0x01u) f |= kScFaultPinDiag;
    if (r09 & 0x08u) f |= kScFaultWdt;
    if (r0d & 0x08u) f |= kScFaultPmidUvp;
    if (r0d & 0x04u) f |= kScFaultPmidOvp;
    if (r0f & 0x80u) f |= kScFaultVoutOvp;
    if (r0f & 0x40u) f |= kScFaultVbatOvp;
    if (r0f & 0x20u) f |= kScFaultIbatOcp;
    if (r0f & 0x10u) f |= kScFaultVbusOvp;
    if (r0f & 0x08u) f |= kScFaultIbusOcp;
    return f;
}

// Returns WDT code (0..5) for REG 0x09 bits[2:0], or -1 if > 30000 ms.
static inline int encodeSc8547Wdt(uint32_t ms) {
    if (ms == 0u) return 0;
    if (ms <= 200u) return 1;
    if (ms <= 500u) return 2;
    if (ms <= 1000u) return 3;
    if (ms <= 5000u) return 4;
    if (ms <= 30000u) return 5;
    return -1;
}

struct Sc8547Adc {
    uint32_t ibusMa;
    uint32_t vbusMv;
    uint32_t vacMv;
    uint32_t vsysMv;
    uint32_t vbatMv;
};

static inline uint16_t raw12Be(uint8_t hi, uint8_t lo) {
    return static_cast<uint16_t>(((static_cast<uint16_t>(hi) & 0x0fu) << 8) | lo);
}

static inline Sc8547Adc decodeSc8547Adc10(const uint8_t buf[10]) {
    Sc8547Adc a = {};
    a.ibusMa = (static_cast<uint32_t>(raw12Be(buf[0], buf[1])) * 1875u) / 1000u;
    a.vbusMv = (static_cast<uint32_t>(raw12Be(buf[2], buf[3])) * 375u) / 100u;
    a.vacMv  = static_cast<uint32_t>(raw12Be(buf[4], buf[5])) * 5u;
    a.vsysMv = (static_cast<uint32_t>(raw12Be(buf[6], buf[7])) * 125u) / 100u;
    a.vbatMv = (static_cast<uint32_t>(raw12Be(buf[8], buf[9])) * 125u) / 100u;
    return a;
}

static inline uint8_t sc8547ChgCtrlVal(uint8_t devId, bool isSlave, bool enable) {
    const bool isG = (devId == kScId8547G);
    uint8_t base = isSlave ? (isG ? 0x04u : 0x01u) : (isG ? 0x03u : 0x00u);
    return enable ? static_cast<uint8_t>(base | 0x80u) : base;
}

// ============================================================================
// 5. SuperVOOC v5 (VOOCPHY) Frame Codec (oplus_chg_v2.ko verified)
// ============================================================================
constexpr uint8_t kVoocFlagRxStart    = 0x01u;
constexpr uint8_t kVoocFlagRxDone     = 0x02u;
constexpr uint8_t kVoocFlagTxDone     = 0x04u;
constexpr uint8_t kVoocFlagTxFail     = 0x08u;

enum VoocProtoType : uint8_t {
    kVoocUnknown = 0xff,
    kVooc20      = 0,
    kVooc30      = 1,
    kVoocSvooc   = 2,
};

struct VoocRxFrame {
    VoocProtoType type;
    uint8_t       replyHead; // 3-bit: 0x1=SVOOC, 0x6=VOOC30, 0x5=VOOC20
    uint8_t       mesg;      // 4-bit adapter command
    bool          moveHead;
    bool          valid;
};

static inline VoocRxFrame decodeVoocRx(uint8_t rx) {
    VoocRxFrame f = {};
    f.type = kVoocUnknown;
    const uint8_t head = static_cast<uint8_t>(rx >> 5);
    const uint8_t mhead = static_cast<uint8_t>((rx >> 4) & 0x7u);
    if (head == 5u && mhead == 3u) {
        f.type = kVooc20; f.replyHead = 0x5u; f.moveHead = false; f.valid = true;
    } else if (head == 4u) {
        f.type = kVoocSvooc; f.replyHead = 0x1u; f.moveHead = false; f.valid = true;
    } else if (head == 3u) {
        f.type = kVooc30; f.replyHead = 0x6u; f.moveHead = false; f.valid = true;
    } else if (head == 5u) {
        f.type = kVooc20; f.replyHead = 0x5u; f.moveHead = false; f.valid = true;
    } else if (mhead == 4u) {
        f.type = kVoocSvooc; f.replyHead = 0x1u; f.moveHead = true; f.valid = true;
    } else if (mhead == 3u) {
        f.type = kVooc30; f.replyHead = 0x6u; f.moveHead = true; f.valid = true;
    } else if (mhead == 5u) {
        f.type = kVooc20; f.replyHead = 0x5u; f.moveHead = true; f.valid = true;
    }
    if (f.valid) {
        f.mesg = static_cast<uint8_t>((rx >> (f.moveHead ? 0u : 1u)) & 0x0fu);
    }
    return f;
}

static inline uint8_t rbitN(uint32_t v, unsigned bits) {
    uint32_t r = 0u;
    for (unsigned i = 0u; i < bits; ++i) {
        r = (r << 1) | ((v >> i) & 1u);
    }
    return static_cast<uint8_t>(r);
}

static inline uint16_t rbit10(uint16_t v) {
    uint16_t r = 0u;
    for (unsigned i = 0u; i < 10u; ++i) {
        r = static_cast<uint16_t>((r << 1) | ((v >> i) & 1u));
    }
    return r;
}

// Encodes (replyHead[2:0], payload[6:0]) into SC8547D reg[0x2c] (outHi) and reg[0x2d] (outLo).
// Verified bit-exact against oplus_voocphy_send_mesg_to_adapter (0x200b48..0x200b8c) + set_txbuff.
static inline void encodeVoocTx(uint8_t replyHead, uint8_t payload7, bool moveHead,
                                uint8_t *outReg2c, uint8_t *outReg2d) {
    const uint8_t txL = static_cast<uint8_t>((replyHead & 0x07u) | ((payload7 & 0x1fu) << 3));
    const uint8_t txH = static_cast<uint8_t>((payload7 >> 5) & 0x03u);
    const uint16_t w9 = static_cast<uint16_t>(static_cast<uint16_t>(rbitN(txL, 8u)) << 2);
    uint8_t newH = 0u, newL = 0u;
    if (moveHead) {
        newH = static_cast<uint8_t>((w9 >> 9) & 0xffu);
        newL = static_cast<uint8_t>(((w9 | static_cast<uint16_t>((txH & 1u) << 1)) >> 1) & 0xffu);
    } else {
        newH = static_cast<uint8_t>((w9 >> 8) & 0xffu);
        newL = static_cast<uint8_t>((w9 | rbitN(txH, 2u)) & 0xffu);
    }
    if (outReg2c) *outReg2c = newH;
    if (outReg2d) *outReg2d = newL;
}

// Exact 14-bit permutation for SuperVOOC cmd 0x0c (verified from ARM64 @ 0x1ff4a0..0x1ff544).
static inline void svoocEncodeIdent(uint8_t randL7, uint8_t randH7,
                                    uint8_t *outPayload1, uint8_t *outPayload2,
                                    uint16_t *outCodeIdLocal) {
    const uint8_t w2 = randL7 & 0x7fu;
    const uint8_t w3 = randH7 & 0x7fu;
    const uint8_t p1 = static_cast<uint8_t>(
        (((w2 >> 6) & 1u) << 0) |
        (((w2 >> 4) & 1u) << 1) |
        (((w3 >> 6) & 1u) << 2) |
        (((w2 >> 0) & 1u) << 3) |
        (((w3 >> 0) & 1u) << 4) |
        (((w3 >> 4) & 1u) << 5) |
        (((w2 >> 2) & 1u) << 6));
    const uint8_t p2 = static_cast<uint8_t>(
        (((w2 >> 3) & 1u) << 0) |
        (((w3 >> 5) & 1u) << 1) |
        (((w2 >> 5) & 1u) << 2) |
        (((w3 >> 1) & 1u) << 3) |
        (((w3 >> 2) & 1u) << 4) |
        (((w2 >> 1) & 1u) << 5) |
        (((w3 >> 3) & 1u) << 6));
    if (outPayload1) *outPayload1 = p1;
    if (outPayload2) *outPayload2 = p2;
    if (outCodeIdLocal) {
        *outCodeIdLocal = static_cast<uint16_t>((static_cast<uint16_t>(w3) << 9) |
                                                (static_cast<uint16_t>(w2) << 1));
    }
}

static inline bool svoocVerifyIdent(uint16_t codeIdFar, uint16_t codeIdLocal) {
    return (codeIdFar & 0xfefeu) == codeIdLocal;
}

static inline uint8_t svoocEncodeVbatPayload(int32_t vbatMv) {
    int32_t step = (vbatMv - 3404) / 10;
    if (step < 0) step = 0;
    if (step > 125) step = 125;
    return rbitN(static_cast<uint32_t>(step), 7u);
}

static inline uint8_t svoocEncodeCurrPayload(uint8_t currLevel100mA) {
    uint8_t clamped = (currLevel100mA > 61u) ? 61u : currLevel100mA; // OPD2515 max 6.1A (67W)
    return rbitN(clamped, 7u);
}

// OPD2515 svooc_batt_sys_curve (capture/live.dts:24427), 42 bits packed into 6 × 7-bit payloads
// indexed by (step - 1) for 0xf3 step 6..1 (LSB first: bit k = curve[(step-1)*7 + k]).
constexpr uint8_t kSvoocBattCurvePayload[6] = {
    0x5eu, // step 1: curve[0..6]   = 0,1,1,1,1,0,1 -> [2c]=0x02, [2d]=0x3d
    0x40u, // step 2: curve[7..13]  = 0,0,0,0,0,0,1 -> [2c]=0x02, [2d]=0x01
    0x2cu, // step 3: curve[14..20] = 0,0,1,1,0,1,0 -> [2c]=0x02, [2d]=0x1a
    0x3fu, // step 4: curve[21..27] = 1,1,1,1,1,1,0 -> [2c]=0x02, [2d]=0x7e
    0x50u, // step 5: curve[28..34] = 0,0,0,0,1,0,1 -> [2c]=0x02, [2d]=0x05
    0x3fu, // step 6: curve[35..41] = 1,1,1,1,1,1,0 -> [2c]=0x02, [2d]=0x7e
};

// SVOOC compensated vbat (mV) for cmd 0x01 (oplus_chg_v2.ko @ 0x200784, bidirect=0, parallel=0).
static inline int32_t svoocComputeCompVbatMv(uint32_t cpVbusMv, uint32_t cpVsysMv,
                                             int32_t gaugeVbatMv, uint32_t cpIchgMa) {
    const int32_t halfVbus = static_cast<int32_t>(cpVbusMv >> 1);
    const int32_t diff = static_cast<int32_t>(cpVsysMv) - gaugeVbatMv;
    return halfVbus - (diff / 4) - static_cast<int32_t>((cpIchgMa * 75u) / 1000u);
}

// ============================================================================
// 5b. SuperVOOC v5 Protocol State Machine (zero-kernel-dependency, bit-exact)
// ============================================================================
struct SvoocFsm {
    bool     firstFrameOk;
    uint8_t  firstFrameTries;
    bool     cmd04Seen;
    bool     idOk;
    bool     fastchgAllow;     // set when 0xf3 step 1 completes
    bool     fastchgAllowedTx; // set after cmd 0x04 replied allow
    bool     needPredata;
    uint8_t  askCmd;           // 0xff = idle, or 0xf1/0xf2/0xf3
    uint8_t  identStep;        // [0xa6]: 6 -> 5..1
    uint8_t  modelStep;        // [0x123]: 3 -> 2..1
    uint8_t  curveStep;        // [0x124]: 7 -> 6..1
    uint8_t  identNextPayload;
    uint16_t codeIdLocal;
    uint16_t codeIdFar;
    uint8_t  adapterModel;
    uint8_t  targetCurrLevel;  // 100 mA/unit (10..61)
    uint8_t  sentCurrLevel;
    uint8_t  currChangeReq;
    uint8_t  errCount;
    uint8_t  replyHead;        // [0x163]: starts 0x1 (SVOOC), falls back 0x6 (VOOC30) -> 0x5 (VOOC20)
    uint8_t  headRetry;        // [0xa1]: starts 3; keeps replyHead across 3 head=5 frames before fallback
    bool     triedVooc30;      // [0x208]: 0 -> try VOOC30 next, 1 -> fall back to VOOC20
    VoocProtoType protoType;   // [0x238]: starts kVoocSvooc (2)
    uint32_t rxFrames;
};

struct SvoocStepOut {
    bool    sendTx;
    uint8_t reg2c;
    uint8_t reg2d;
    bool    writePredataSame; // cmd 0x01: mirror reg2c/2d into reg31/32
    bool    apAllowFastchg;   // suspend buck, predata=0x2002, master/slave hw_setting(2)
    bool    enableMasterCp;   // cmd 0x02 OK: set master CHG_EN=1
    bool    abortSession;     // fatal error / usb bad / 7 non-0xa8 frames
    uint8_t cmdHandled;
};

static inline void svoocFsmInit(SvoocFsm &s, uint8_t targetLevel100mA) {
    s = {};
    s.askCmd = 0xffu;
    // Matches oplus_voocphy_reset_variables (0x20729c..0x20735c):
    // Adapters begin by advertising VOOC 2.0 header 0xa8; phone replies with SVOOC
    // replyHead=0x1 for 3 frames to upgrade them before falling back to VOOC30/VOOC20.
    s.protoType = kVoocSvooc;
    s.replyHead = 0x1u;
    s.headRetry = 3u;
    s.triedVooc30 = false;
    s.targetCurrLevel = (targetLevel100mA < 10u) ? 10u
                      : (targetLevel100mA > 61u) ? 61u : targetLevel100mA;
}

static inline void svoocFsmSetTargetCurr(SvoocFsm &s, uint8_t targetLevel100mA) {
    const uint8_t c = (targetLevel100mA < 10u) ? 10u
                    : (targetLevel100mA > 61u) ? 61u : targetLevel100mA;
    if (c != s.targetCurrLevel) {
        s.targetCurrLevel = c;
        if (s.sentCurrLevel != 0u && s.sentCurrLevel != c) {
            s.currChangeReq = 3u; // trigger 0x7f on next cmd 0x01
        }
    }
}

static inline SvoocStepOut svoocFsmOnRx(SvoocFsm &s, uint8_t rx, uint16_t rand16,
                                        uint32_t cpVbusMv, uint32_t cpVsysMv,
                                        int32_t gaugeVbatMv, uint32_t cpIchgMa,
                                        bool hostAllowFastchg) {
    SvoocStepOut out = {};
    if (!s.firstFrameOk) {
        s.firstFrameTries++;
        if (rx != 0xa8u && rx != 0x54u && rx != 0x88u && rx != 0x44u) {
            if (s.firstFrameTries >= 7u) out.abortSession = true;
            return out;
        }
        s.firstFrameOk = true;
    }

    // Exact header/fallback state machine (oplus_voocphy_svooc_commu_with_voocphy @ 0x1feb34..0x1ff080)
    const uint8_t head = static_cast<uint8_t>(rx >> 5);
    uint8_t mhead = static_cast<uint8_t>((rx >> 4) & 0x7u);
    if (head == 5u && mhead == 3u) mhead = 0u;
    bool moveHead = false;
    if (head == 4u || mhead == 4u) {
        moveHead = (head != 4u);
        s.replyHead = 0x1u;
        s.protoType = kVoocSvooc;
    } else if (head == 3u || mhead == 3u) {
        moveHead = (head != 3u);
        s.replyHead = 0x6u;
        s.protoType = kVooc30;
    } else if (head == 5u || mhead == 5u) {
        moveHead = (mhead == 5u);
        if (s.headRetry > 0u) {
            s.headRetry--;
            // Keep current protoType & replyHead (SVOOC 0x1 initially) to negotiate upgrade
        } else if (!s.triedVooc30) {
            s.triedVooc30 = true;
            s.fastchgAllow = false;
            s.headRetry = 3u;
            s.protoType = kVooc30;
            s.replyHead = 0x6u;
        } else {
            s.fastchgAllow = false;
            s.protoType = kVooc20;
            s.replyHead = 0x5u;
        }
    } else {
        return out;
    }
    const uint8_t mesg = static_cast<uint8_t>((rx >> (moveHead ? 0u : 1u)) & 0x0fu);
    s.rxFrames++;

    if (s.askCmd != 0xf1u && s.askCmd != 0xf2u && s.askCmd != 0xf3u) {
        s.askCmd = mesg;
    }
    out.cmdHandled = s.askCmd;

    uint8_t payload7 = 0x00u;
    bool doSend = true;
    const uint8_t cmd = s.askCmd;

    if (cmd == 0x04u) { // ASK_FASTCHG_ORNOT (0x1ff0f4..0x200988, bidirect=0, parallel=0)
        s.cmd04Seen = true;
        if (s.protoType == kVoocSvooc) {
            const bool allow = s.fastchgAllow && hostAllowFastchg;
            payload7 = allow ? 0x07u : 0x06u; // 0x38>>3 / 0x30>>3
            if (allow && !s.fastchgAllowedTx) {
                s.fastchgAllowedTx = true;
                out.apAllowFastchg = true;
                s.needPredata = false;
            }
        } else if (s.protoType == kVooc30) {
            payload7 = 0x0cu; // 0x60>>3 deny (1:1 bypass VOOC30 not enabled)
        } else {
            payload7 = 0x04u; // 0x20>>3 deny (VOOC20)
        }
    } else if (cmd == 0x0cu) { // IDENTIFICATION
        s.identStep = 6u;
        s.askCmd = 0xf1u;
        uint8_t p1 = 0u, p2 = 0u;
        uint16_t loc = 0u;
        svoocEncodeIdent(static_cast<uint8_t>(rand16 & 0x7fu),
                         static_cast<uint8_t>((rand16 >> 8) & 0x7fu), &p1, &p2, &loc);
        payload7 = p1;
        s.identNextPayload = p2;
        s.codeIdLocal = loc;
        s.codeIdFar = 0u;
    } else if (cmd == 0xf1u) {
        if (s.identStep == 5u) {
            payload7 = s.identNextPayload;
        } else if (s.identStep == 4u) {
            s.codeIdFar = static_cast<uint16_t>(static_cast<uint16_t>(mesg) << 12);
            payload7 = 0x04u;
        } else if (s.identStep == 3u) {
            s.codeIdFar |= static_cast<uint16_t>(static_cast<uint16_t>(mesg) << 8);
            payload7 = 0x04u;
        } else if (s.identStep == 2u) {
            s.codeIdFar |= static_cast<uint16_t>(static_cast<uint16_t>(mesg) << 4);
            payload7 = 0x04u;
        } else if (s.identStep == 1u) {
            s.codeIdFar = static_cast<uint16_t>((s.codeIdFar | mesg) & 0xfefeu);
            s.idOk = svoocVerifyIdent(s.codeIdFar, s.codeIdLocal);
            s.askCmd = 0xffu;
            payload7 = 0x04u;
            if (!s.idOk) out.abortSession = true;
        }
    } else if (cmd == 0x05u) { // TELL_MODEL
        s.modelStep = 3u;
        s.askCmd = 0xf2u;
        s.adapterModel = 0u;
        payload7 = 0x0au;
    } else if (cmd == 0xf2u) {
        if (s.modelStep == 2u) {
            s.adapterModel = static_cast<uint8_t>(mesg << 4);
            payload7 = 0x04u;
        } else if (s.modelStep == 1u) {
            s.adapterModel = static_cast<uint8_t>((s.adapterModel | mesg) & 0x7fu);
            s.askCmd = 0xffu;
            payload7 = 0x04u;
        }
    } else if (cmd == 0x0du) { // ASK_BAT_MODEL
        s.curveStep = 7u;
        s.askCmd = 0xf3u;
        payload7 = 0x0cu;
    } else if (cmd == 0xf3u) {
        if (s.curveStep >= 1u && s.curveStep <= 6u) {
            payload7 = kSvoocBattCurvePayload[s.curveStep - 1u];
            if (s.curveStep == 1u) {
                s.fastchgAllow = (s.adapterModel != 0u && hostAllowFastchg);
                s.needPredata = true;
                s.askCmd = 0xffu;
            }
        }
    } else if (cmd == 0x02u) { // IS_VBUS_OK (delta = cpVbus - 2*vbat, OK = [100, 200] mV)
        const int32_t vbat = (gaugeVbatMv > 0) ? gaugeVbatMv : 4000;
        const int32_t delta = static_cast<int32_t>(cpVbusMv) - (2 * vbat);
        if (delta < 100) {
            payload7 = 0x04u; // LOW
        } else if (delta > 200) {
            payload7 = 0x02u; // HIGH
        } else {
            payload7 = 0x06u; // OK
            out.enableMasterCp = true;
        }
    } else if (cmd == 0x03u) { // ASK_CURRENT_LEVEL
        s.sentCurrLevel = s.targetCurrLevel;
        s.currChangeReq = 0u;
        payload7 = svoocEncodeCurrPayload(s.targetCurrLevel);
    } else if (cmd == 0x01u) { // GET_BATT_VOL (heartbeat)
        if (s.currChangeReq > 0u) {
            s.currChangeReq--;
            payload7 = 0x7fu; // request adapter to re-send cmd 0x03
        } else {
            const int32_t comp = (cpVbusMv > 0u && cpVsysMv > 0u)
                               ? svoocComputeCompVbatMv(cpVbusMv, cpVsysMv, gaugeVbatMv, cpIchgMa)
                               : gaugeVbatMv;
            payload7 = svoocEncodeVbatPayload(comp);
        }
        out.writePredataSame = true;
    } else if (cmd == 0x09u) { // TELL_USB_BAD
        out.abortSession = true;
        payload7 = 0x00u;
    } else if (cmd == 0x0au) { // NOP
        s.errCount = 0u;
        payload7 = 0x00u;
    } else if (cmd == 0x00u || cmd == 0x0eu || cmd == 0x0fu) {
        s.errCount++;
        if (s.errCount >= 3u) out.abortSession = true;
        payload7 = 0x00u;
    }

    // Mutually exclusive step decrement before sending (oplus_voocphy_send_mesg_to_adapter @ 0x200b18)
    if (s.identStep > 0u) s.identStep--;
    else if (s.modelStep > 0u) s.modelStep--;
    else if (s.curveStep > 0u) s.curveStep--;

    if (doSend) {
        out.sendTx = true;
        // SC8547D + OPPO 67W (model=0x24) wire-verified: even when SC8547D RX is shifted
        // right by 1 bit (e.g. 0x4c/0x41), the adapter samples our TX unshifted (moveHead=false).
        encodeVoocTx(s.replyHead, payload7, false, &out.reg2c, &out.reg2d);
    }
    return out;
}

// ============================================================================
// 6. Dual-CP Hysteresis & Safety Guardrails
// ============================================================================
struct DualCpState {
    bool    slaveEnabled;
    uint8_t lowStreak; // requires 3 consecutive hits < closeThrMa to turn off (VOOCPHY)
};

static inline bool evalSlaveCpHyst(DualCpState &st, uint32_t totalIbusMa,
                                   uint32_t openThrMa, uint32_t closeThrMa,
                                   uint8_t closeDebounce = 1u) {
    if (!st.slaveEnabled) {
        st.lowStreak = 0u;
        if (totalIbusMa >= openThrMa) st.slaveEnabled = true;
    } else {
        if (totalIbusMa <= closeThrMa) {
            if (st.lowStreak < 255u) st.lowStreak++;
            if (st.lowStreak >= closeDebounce) {
                st.slaveEnabled = false;
                st.lowStreak = 0u;
            }
        } else {
            st.lowStreak = 0u;
        }
    }
    return st.slaveEnabled;
}

// Conservative hard safety envelope for high-power fast charging on OPD2515 (1S cell).
constexpr int32_t  kSafeMinTempCentiC = 500;   //  5.00 C
constexpr int32_t  kSafeMaxTempCentiC = 4500;  // 45.00 C
constexpr uint32_t kSafeMinVbatMv     = 3200u;
constexpr uint32_t kSafeMaxVbatMv     = 4560u;
constexpr uint32_t kSafeMaxSocPct     = 90u;

enum SafetyReject : uint8_t {
    kSafeOk = 0,
    kSafeRejectUnplugged,
    kSafeRejectUsbHost,
    kSafeRejectTemp,
    kSafeRejectVbat,
    kSafeRejectSoc,
    kSafeRejectCpFault,
    kSafeRejectLimitPaused,
};

// Stock OPD2515 svooc_charge_strategy (capture/live.dts:24445-24506).
// Returns max SuperVOOC input current level (100 mA/unit, 10..61), or 0 if out of envelope.
// SOC bands: <55, 55..74, 75..84, 85..89 (oplus_spec,soc_range = 0,20,35,55,75,85,90).
// Temp bands (centi-C): [500,1200) little_cold, [1200,1600) cool, [1600,2100) little_cool,
//   [2100,3500) normal_low, [3500,4100) normal_high, [4100,4500] warm.
static inline uint8_t svoocCurveMaxLevel(uint32_t socPct, int32_t batCentiC, uint32_t vbatMv) {
    if (socPct >= kSafeMaxSocPct) return 0u;
    if (batCentiC < kSafeMinTempCentiC || batCentiC > kSafeMaxTempCentiC) return 0u;
    if (vbatMv >= kSafeMaxVbatMv) return 0u;

    // 1. Base ceiling from SOC x temperature band (live.dts strategy_soc_*_to_*)
    uint8_t lvl = 10u;
    if (batCentiC < 1200) { // little_cold
        lvl = (socPct < 55u) ? 17u : (socPct < 75u) ? 15u : 10u;
    } else if (batCentiC < 1600) { // cool
        lvl = (socPct < 55u) ? 29u : (socPct < 85u) ? 15u : 10u;
    } else if (batCentiC < 2100) { // little_cool
        lvl = (socPct < 55u) ? 37u : (socPct < 75u) ? 25u : (socPct < 85u) ? 20u : 15u;
    } else if (batCentiC < 3500) { // normal_low (21..35 C)
        lvl = (socPct < 55u) ? 61u : (socPct < 85u) ? 30u : 20u;
    } else if (batCentiC < 4100) { // normal_high (35..41 C)
        lvl = (socPct < 55u) ? 61u : (socPct < 75u) ? 35u : (socPct < 85u) ? 30u : 25u;
    } else { // warm (41..45 C)
        lvl = (socPct < 55u) ? 20u : 10u;
    }

    // 2. Voltage taper thresholds (0x1036=4150, 0x1086=4230, 0x119e=4510, 0x11bc=4540, 0x11c6=4550 mV)
    uint8_t vCap = 61u;
    if (batCentiC >= 4100) {
        if (vbatMv > 4130u) return 0u;       // 0x1022
        if (vbatMv > 4120u) vCap = 10u;      // 0x1018
    } else if (vbatMv > 4550u) {
        return 0u;                           // 0x11c6 cutoff -> hand back to PMIC trickle
    } else if (vbatMv > 4540u) {
        vCap = (batCentiC >= 3500) ? 15u : 10u;
    } else if (vbatMv > 4510u) {
        vCap = 29u;                          // 0x119e..0x11bc
    } else if (vbatMv > 4230u) {
        vCap = 45u;                          // 0x1086..0x119e (0x2d = 4.5A)
    } else if (vbatMv > 4150u) {
        vCap = 56u;                          // 0x1036..0x1086 (0x38 = 5.6A)
    }
    return (lvl < vCap) ? lvl : vCap;
}

static inline SafetyReject checkFastChgSafety(bool usbOnline, uint32_t chgType,
                                              int32_t batCentiC, uint32_t vbatMv,
                                              uint32_t socPct, uint32_t cpFaultMask,
                                              bool limitPaused, bool requiresDpdmSwitch) {
    if (!usbOnline) return kSafeRejectUnplugged;
    if (requiresDpdmSwitch && isUsbDataHostType(chgType)) return kSafeRejectUsbHost;
    if (batCentiC < kSafeMinTempCentiC || batCentiC > kSafeMaxTempCentiC) return kSafeRejectTemp;
    if (vbatMv < kSafeMinVbatMv || vbatMv > kSafeMaxVbatMv) return kSafeRejectVbat;
    if (socPct >= kSafeMaxSocPct) return kSafeRejectSoc;
    if (cpFaultMask != 0u) return kSafeRejectCpFault;
    if (limitPaused) return kSafeRejectLimitPaused;
    return kSafeOk;
}

} // namespace opd2515_fastchg

#endif // OPD2515_FASTCHG_PROTO_H
