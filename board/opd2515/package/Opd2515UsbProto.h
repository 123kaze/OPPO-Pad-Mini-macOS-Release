// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-kernel-dependency USB-C / UCSI 2.1 / AltMode /
// SMMU CB2 / DWC3 / PHY protocol, register contract, and host-role state machine.
//
// Compiled identically by both the XNU driver (Opd2515Usb.cpp) and the Mac Gate C host unit
// test (tests/usb_host_test.cpp, -std=c++17 -Wall -Wextra -Werror -fsanitize=address,undefined).
//
// Hardware & wire facts verified directly from:
//   - capture/live.dts (dwc3@a600000, ssusb@a600000, hsphy@88e3000, ssphy@88e8000, eusb2-repeater@fd00)
//   - capture/groundtruth/ipc/ipc_logs_all.txt (IPC:ucsi, IPC:altmode)
//   - capture/groundtruth/ko/vendor_dlkm/lib/modules/{ucsi_qti_glink,altmode-glink,phy-qcom-qmp-combo}.ko
//   - capture/groundtruth/ko/display/msm_drm.ko (dp_altmode_notify)
//   - out/boot60-adsp.log (apps-smmu@15000000 geometry & UEFI SMR[2]/CB2 handoff)
//   - UCSI state machine & HostGate concepts cross-checked with UniXNU-iceland (BSD-2-Clause-Patent).
#ifndef OPD2515_USB_PROTO_H
#define OPD2515_USB_PROTO_H

#include <stddef.h>
#include <stdint.h>

namespace opd2515_usb {

// ---------------------------------------------------------------------------
// 1. Hardware physical addresses, interrupts, SMMU, SPMI & GDSC constants
// ---------------------------------------------------------------------------
constexpr uint64_t kDwc3Phys           = 0x0a600000ULL; // xHCI 0x0000..0x7fff, Global/Dev 0xc100..0xc8ff
constexpr uint32_t kXhciRegsSize       = 0x00008000u;
constexpr uint32_t kDwc3RegsSize       = 0x0000e000u;
constexpr uint64_t kQscratchPagePhys   = 0x0a6f8000ULL; // QSCRATCH starts at +0x800 (0x0a6f8800)
constexpr uint32_t kQscratchPageSize   = 0x00001000u;
constexpr uint64_t kHsPhyPhys          = 0x088e3000ULL; // M31 eUSB2 PHY (size 0x29c)
constexpr uint64_t kSsPhyPhys          = 0x088e8000ULL; // QMP Combo PHY v8 (size 0x3000)
constexpr uint32_t kSsPhySize          = 0x00003000u;
constexpr uint64_t kAppsSmmuPhys       = 0x15000000ULL;
constexpr uint32_t kAppsSmmuSize       = 0x00100000u;

constexpr uint64_t kGccUsb30GdscPhys   = 0x00139004ULL; // gcc_usb30_prim_gdsc (bit 31 = PWR_ON)
constexpr uint64_t kGccUsb3PhyGdscPhys = 0x00150018ULL; // gcc_usb3_phy_gdsc   (bit 31 = PWR_ON)
constexpr uint32_t kGdscPwrOnBit       = 1u << 31;

constexpr uint32_t kUsbCoreSpi         = 133u;          // 0x85 -> GIC INTID 165 (level-high)
constexpr uint32_t kUsbCoreIntid       = 165u;
constexpr uint32_t kUsbPwrEventIntid   = 162u;          // SPI 130
constexpr uint32_t kUsbNumInterrupters = 3u;
constexpr uint32_t kUsbSmmuSid         = 0x0040u;       // iommus = <&apps_smmu 0x40 0x0>

// DWC3 global register offsets (from kDwc3Phys)
constexpr uint32_t kDwc3Gsbucfg0       = 0xc100u;
constexpr uint32_t kDwc3Gsbucfg1       = 0xc104u;
constexpr uint32_t kDwc3Gctl           = 0xc110u;
constexpr uint32_t kDwc3Gsts           = 0xc118u;
constexpr uint32_t kDwc3Guctl1         = 0xc11cu;
constexpr uint32_t kDwc3Gsnpsid        = 0xc120u;
constexpr uint32_t kDwc3Guctl          = 0xc12cu;
constexpr uint32_t kDwc3Ghwparams1     = 0xc144u;
constexpr uint32_t kDwc3Ghwparams3     = 0xc14cu;
constexpr uint32_t kDwc3Gusb2phycfg0   = 0xc200u;
constexpr uint32_t kDwc3Gusb3pipectl0  = 0xc2c0u;
constexpr uint32_t kDwc3Dcfg           = 0xc700u;
constexpr uint32_t kDwc3Dctl           = 0xc704u;
constexpr uint32_t kDwc3Dsts           = 0xc70cu;
constexpr uint32_t kDwc3Lluctl0        = 0xd024u;       // bit 10 = FORCE_GEN1 (OPD2515 max-speed=super-speed)
constexpr uint32_t kDwc3Gvernumber     = 0xc1a0u;       // DWC_usb31 revision (live: 0x3230302a = 2.00a)

constexpr uint32_t kGctlDsblClkGtng    = 1u << 0;
constexpr uint32_t kGctlPrtCapMask     = 3u << 12;
constexpr uint32_t kGctlPrtCapHost     = 1u << 12;
constexpr uint32_t kGctlPrtCapDevice   = 2u << 12;
constexpr uint32_t kGuctl1ResumeHsHost = 1u << 10;
constexpr uint32_t kGusb2SusphyEn      = (1u << 6) | (1u << 8);
constexpr uint32_t kGusb3Susphy        = 1u << 17;
constexpr uint32_t kGusb3UxExitPx      = 1u << 27;
constexpr uint32_t kDctlCsftRst        = 1u << 30;
constexpr uint32_t kDctlRunStop        = 1u << 31;
constexpr uint32_t kDstsDevCtrlHlt     = 1u << 22;
constexpr uint32_t kLluctlForceGen1    = 1u << 10;

// QSCRATCH offsets (from kQscratchPagePhys = 0x0a6f8000)
constexpr uint32_t kQsGeneralCfg       = 0x808u;
constexpr uint32_t kQsHsPhyCtrl        = 0x810u;
constexpr uint32_t kQsSsPhyCtrl        = 0x830u;
constexpr uint32_t kQsPwrEvntIrqStat   = 0x858u;

// M31 eUSB2 PHY offsets (from kHsPhyPhys)
constexpr uint32_t kM31Xcfgi199_192    = 0x1bcu;        // bit 4 = HS_DISCONNECT_EN_TX

// QMP Combo PHY v8 offsets (from kSsPhyPhys = 0x088e8000, verified 166/166 against live.dts)
constexpr uint32_t kQmpComPhyModeCtrl  = 0x0000u;       // 0x3 = USB3 | DP
constexpr uint32_t kQmpComSwReset      = 0x0004u;
constexpr uint32_t kQmpComPwrDownCtrl  = 0x0008u;
constexpr uint32_t kQmpComSwiCtrl      = 0x000cu;
constexpr uint32_t kQmpComTypecCtrl    = 0x0010u;       // 0x2 = NORMAL (CC1), 0x3 = REVERSE (CC2)
constexpr uint32_t kQmpComResetOvrd    = 0x001cu;
constexpr uint32_t kQmpPcsSwReset      = 0x1e00u;
constexpr uint32_t kQmpPcsStatus       = 0x1e14u;       // bit 6 (0x40) = PHYSTATUS (poll == 0)
constexpr uint32_t kQmpPcsPwrDownCtrl  = 0x1e40u;
constexpr uint32_t kQmpPcsStartCtrl    = 0x1e44u;       // 0x3 = SERDES_START | PCS_START
constexpr uint32_t kQmpPcsMisc         = 0x2000u;
constexpr uint32_t kQmpPcsUsbAutoMode  = 0x2108u;

constexpr uint32_t kQmpPcsStatusBusy   = 1u << 6;       // 0x40
constexpr uint32_t kQmpTypecNormal     = 0x2u;          // SW_PORTSELECT_MUX
constexpr uint32_t kQmpTypecReverse    = 0x3u;          // SW_PORTSELECT_MUX | SW_PORTSELECT

// PM7550BA eUSB2 repeater (SPMI SID 7, 0xfd00 -> PPID 0x7fd)
constexpr uint32_t kRepeaterPpid       = 0x7fdu;
constexpr uint8_t  kRptrRegRev2        = 0x04u;
constexpr uint8_t  kRptrRegRev3        = 0x05u;
constexpr uint8_t  kRptrRegEnCtl1      = 0x46u;         // bit 7 = 0x80 enable
constexpr uint8_t  kRptrRegForceEn5    = 0xe8u;         // bit 6 = 0x40 force 19.2 MHz host clock
constexpr uint8_t  kRptrRegForceVal5   = 0xedu;         // bit 6 = 0x40 host, 0x00 device

struct RegPair8 {
    uint8_t reg;
    uint8_t val;
};

// Converted from live.dts `<val reg>` order (verified by dmesg `write 0x0f to 0x51`).
constexpr RegPair8 kRptrDeviceTune[] = {
    { 0x51u, 0x0fu },
    { 0x52u, 0x05u },
    { 0x53u, 0x07u },
    { 0x54u, 0x01u },
    { 0x55u, 0x03u },
    { 0x57u, 0x06u },
};

constexpr RegPair8 kRptrHostTune[] = {
    { 0x51u, 0x05u },
    { 0x52u, 0x01u },
    { 0x53u, 0x07u },
    { 0x54u, 0x00u },
    { 0x55u, 0x00u },
    { 0x57u, 0x02u },
};

constexpr size_t kRptrTuneCount = 6u;

// ---------------------------------------------------------------------------
// 2. Little-endian helpers
// ---------------------------------------------------------------------------
static inline uint16_t getLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

static inline uint32_t getLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline void putLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

static inline void putLe64(uint8_t *p, uint64_t v) {
    putLe32(p, static_cast<uint32_t>(v));
    putLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

static inline void zeroBytes(uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; ++i) p[i] = 0u;
}

// ---------------------------------------------------------------------------
// 3. PMIC-GLINK header & UCSI 2.1 wire protocol (ucsi_qti_glink.ko)
// ---------------------------------------------------------------------------
constexpr uint32_t kPmicGlinkHdrBytes  = 12u;
constexpr uint32_t kPmicGlinkMaxMsg    = 560u;
constexpr uint32_t kPmicGlinkTypeReq   = 1u;
constexpr uint32_t kPmicGlinkTypeNotif = 2u;

constexpr uint32_t kOwnerBattmgr       = 0x800au;       // 32778
constexpr uint32_t kOwnerUcsi          = 0x800bu;       // 32779
constexpr uint32_t kOwnerAltmode       = 0x800cu;       // 32780

constexpr uint32_t kUcsiOpRead         = 0x11u;         // 17
constexpr uint32_t kUcsiOpWrite        = 0x12u;         // 18
constexpr uint32_t kUcsiOpNotify       = 0x13u;         // 19

constexpr uint32_t kUcsiV1BufBytes     = 48u;           // 0x30 (UCSI 1.2) -> 64 B wire msg
constexpr uint32_t kUcsiV2BufBytes     = 528u;          // 0x210 (UCSI 2.0/2.1) -> 544 B wire msg
constexpr uint32_t kUcsiV1MsgBytes     = 64u;           // 0x40
constexpr uint32_t kUcsiV2MsgBytes     = 544u;          // 0x220
constexpr uint32_t kUcsiWriteAckBytes  = 16u;           // 0x10
constexpr uint32_t kUcsiNotifyBytes    = 24u;           // 0x18
constexpr uint32_t kUcsiMaxVersion     = 0x0210u;       // ucsi_qti_glink.ko rejects >= 0x0211

// Offsets inside the UCSI OPM buffer (wire + 0x0c)
constexpr uint32_t kUcsiOffVersion     = 0x00u;         // 2 B
constexpr uint32_t kUcsiOffCci         = 0x04u;         // 4 B
constexpr uint32_t kUcsiOffControl     = 0x08u;         // 8 B (wire + 0x14)
constexpr uint32_t kUcsiOffMsgIn       = 0x10u;         // 16 B (v1) / 256 B (v2)
constexpr uint32_t kUcsiWireRetCodeV2  = 0x21cu;        // ucsi_qti_glink.ko checks +0x21c

// CCI bits
constexpr uint32_t kCciNotSupported    = 1u << 25;
constexpr uint32_t kCciCancelComp      = 1u << 26;
constexpr uint32_t kCciResetComp       = 1u << 27;
constexpr uint32_t kCciBusy            = 1u << 28;
constexpr uint32_t kCciAckComp         = 1u << 29;
constexpr uint32_t kCciError           = 1u << 30;
constexpr uint32_t kCciCmdComp         = 1u << 31;

static inline uint32_t cciConnectorChange(uint32_t cci) { return (cci >> 1) & 0x7fu; }
static inline uint32_t cciDataLength(uint32_t cci)      { return (cci >> 8) & 0xffu; }

// UCSI 64-bit CONTROL commands
constexpr uint64_t kUcsiCmdPpmReset    = 0x01ULL;
constexpr uint64_t kUcsiCmdAckCcCi     = 0x04ULL;
constexpr uint64_t kUcsiCmdAckChange   = kUcsiCmdAckCcCi | (1ULL << 16);
constexpr uint64_t kUcsiCmdAckCommand  = kUcsiCmdAckCcCi | (1ULL << 17);
constexpr uint64_t kUcsiCmdSetNotif    = 0x05ULL;
constexpr uint64_t kUcsiCmdNotifClear  = kUcsiCmdSetNotif;
constexpr uint64_t kUcsiCmdNotifAll    = kUcsiCmdSetNotif | (0xdbe7ULL << 16);
constexpr uint64_t kUcsiCmdGetCap      = 0x06ULL;
constexpr uint64_t kUcsiCmdGetConnCap  = 0x07ULL | (1ULL << 16); // connector 1
constexpr uint64_t kUcsiCmdGetConnStat = 0x12ULL | (1ULL << 16); // connector 1

enum UcsiPartnerType : uint8_t {
    kPartnerNone          = 0u,
    kPartnerDfp           = 1u, // host / PC
    kPartnerUfp           = 2u, // peripheral
    kPartnerPoweredCable  = 3u,
    kPartnerCableUfp      = 4u,
    kPartnerDebugAcc      = 5u,
    kPartnerAudioAcc      = 6u,
};

enum UcsiPowerOpMode : uint8_t {
    kOpModeNone           = 0u,
    kOpModeDefault        = 1u,
    kOpModeBc             = 2u,
    kOpModePd             = 3u,
    kOpModeTypeC15A       = 4u,
    kOpModeTypeC30A       = 5u,
};

static inline uint32_t ucsiBufBytesForVersion(uint16_t version) {
    return (version > 0x0120u) ? kUcsiV2BufBytes : kUcsiV1BufBytes;
}

static inline uint32_t buildUcsiReadReq(uint8_t *out) {
    putLe32(out + 0, kOwnerUcsi);
    putLe32(out + 4, kPmicGlinkTypeReq);
    putLe32(out + 8, kUcsiOpRead);
    return kPmicGlinkHdrBytes;
}

// `out` must have capacity >= kUcsiV2MsgBytes (544 B).
static inline uint32_t buildUcsiWriteReq(uint8_t *out, uint32_t bufBytes, uint64_t control) {
    const uint32_t usedBuf = (bufBytes == kUcsiV1BufBytes) ? kUcsiV1BufBytes : kUcsiV2BufBytes;
    const uint32_t total = kPmicGlinkHdrBytes + usedBuf + 4u;
    zeroBytes(out, total);
    putLe32(out + 0, kOwnerUcsi);
    putLe32(out + 4, kPmicGlinkTypeReq);
    putLe32(out + 8, kUcsiOpWrite);
    putLe64(out + kPmicGlinkHdrBytes + kUcsiOffControl, control);
    return total;
}

struct UcsiReadReply {
    bool     valid;
    uint16_t version;
    uint32_t bufBytes;
    uint32_t cci;
    uint32_t retCode;
    uint32_t msgIn[4]; // first 16 bytes of MESSAGE_IN (LE words)
};

// Matches ucsi_qti_glink.ko `ucsi_callback` op=0x11 rules.
static inline bool parseUcsiReadReply(const uint8_t *msg, uint32_t len, UcsiReadReply *out) {
    if (!msg || !out || len < kUcsiV1MsgBytes || len > kUcsiV2MsgBytes) return false;
    if (getLe32(msg + 0) != kOwnerUcsi || getLe32(msg + 8) != kUcsiOpRead) return false;
    const uint32_t bufBytes = (len >= kUcsiV2MsgBytes) ? kUcsiV2BufBytes : kUcsiV1BufBytes;
    uint32_t retCode = 0u;
    if (len >= kUcsiV2MsgBytes) {
        retCode = getLe32(msg + kUcsiWireRetCodeV2);
    } else if (len >= kUcsiV1MsgBytes) {
        // ucsi_qti_glink.ko only inspects +0x21c after zeroing, so v1 +0x3c is informational.
        retCode = getLe32(msg + kPmicGlinkHdrBytes + kUcsiV1BufBytes);
    }
    const uint8_t *buf = msg + kPmicGlinkHdrBytes;
    out->valid    = (retCode == 0u);
    out->version  = getLe16(buf + kUcsiOffVersion);
    out->bufBytes = bufBytes;
    out->cci      = getLe32(buf + kUcsiOffCci);
    out->retCode  = retCode;
    for (uint32_t i = 0; i < 4u; ++i) {
        out->msgIn[i] = getLe32(buf + kUcsiOffMsgIn + i * 4u);
    }
    return true;
}

static inline bool parseUcsiWriteAck(const uint8_t *msg, uint32_t len, uint32_t *outRetCode) {
    if (!msg || len != kUcsiWriteAckBytes) return false;
    if (getLe32(msg + 0) != kOwnerUcsi || getLe32(msg + 8) != kUcsiOpWrite) return false;
    if (outRetCode) *outRetCode = getLe32(msg + 12);
    return true;
}

static inline bool parseUcsiNotify(const uint8_t *msg, uint32_t len, uint32_t *outCci) {
    if (!msg || len != kUcsiNotifyBytes) return false;
    if (getLe32(msg + 0) != kOwnerUcsi || getLe32(msg + 8) != kUcsiOpNotify) return false;
    if (outCci) *outCci = getLe32(msg + 12);
    return true;
}

struct UcsiConnectorStatus {
    uint32_t rawStatus;
    uint32_t rdo;
    uint16_t changeBits;
    uint8_t  opMode;
    uint8_t  partnerType;
    bool     connected;
    bool     powerSource;   // true = we source VBUS, false = we sink
    bool     partnerUsb;
    bool     partnerAltMode;
    bool     connectChange;
};

static inline UcsiConnectorStatus decodeConnectorStatus(uint32_t word0, uint32_t word1) {
    UcsiConnectorStatus s = {};
    s.rawStatus      = word0;
    s.rdo            = word1;
    s.changeBits     = static_cast<uint16_t>(word0 & 0xffffu);
    s.connectChange  = ((word0 >> 14) & 1u) != 0u;
    s.opMode         = static_cast<uint8_t>((word0 >> 16) & 0x7u);
    s.connected      = ((word0 >> 19) & 1u) != 0u;
    s.powerSource    = ((word0 >> 20) & 1u) != 0u;
    s.partnerUsb     = ((word0 >> 21) & 1u) != 0u;
    s.partnerAltMode = ((word0 >> 22) & 1u) != 0u;
    s.partnerType    = static_cast<uint8_t>((word0 >> 29) & 0x7u);
    return s;
}

enum UcsiState : uint8_t {
    kUcsiIdle = 0,
    kUcsiFirstRead,
    kUcsiClearing,
    kUcsiResetting,
    kUcsiEnabling,
    kUcsiAckEnable,
    kUcsiAskCap,
    kUcsiAckCap,
    kUcsiAskStatus,
    kUcsiAckStatus,
    kUcsiAckChange,
    kUcsiReady,
    kUcsiFailed,
};

struct UcsiSm {
    UcsiState state;
    uint16_t  version;
    uint32_t  bufBytes;
    uint32_t  cci;
    uint32_t  capNumConnectors;
    uint16_t  bcdUsbPd;
    uint16_t  bcdTypeC;
    uint32_t  polls;
    uint32_t  changes;
    uint32_t  errors;
    uint32_t  generation;
    bool      polling;
    bool      changePending;
    bool      changeRead;
    bool      statusValid;
    bool      connectChangeLatched;
    UcsiConnectorStatus conn;
};

constexpr uint32_t kUcsiMaxPolls = 250u; // 250 * 20 ms = 5 s

static inline uint32_t ucsiStart(UcsiSm *u, uint8_t *out) {
    zeroBytes(reinterpret_cast<uint8_t *>(u), sizeof(*u));
    u->state    = kUcsiFirstRead;
    u->bufBytes = kUcsiV1BufBytes;
    return buildUcsiReadReq(out);
}

static inline uint32_t ucsiIssue(UcsiSm *u, UcsiState next, uint8_t *out, uint64_t ctrl) {
    u->state   = next;
    u->polls   = 0u;
    u->polling = false;
    return buildUcsiWriteReq(out, u->bufBytes, ctrl);
}

static inline uint32_t ucsiAdvance(UcsiSm *u, const UcsiReadReply &r, uint8_t *out) {
    u->cci = r.cci;
    if (u->version == 0u && r.version != 0u) {
        u->version = r.version;
    }
    if (r.bufBytes == kUcsiV2BufBytes || (u->version > 0x0120u && u->version <= kUcsiMaxVersion)) {
        u->bufBytes = kUcsiV2BufBytes;
    }
    if (r.cci & kCciBusy) {
        u->polling = (u->state != kUcsiReady);
        return 0u;
    }
    if (cciConnectorChange(r.cci) != 0u && !u->changeRead && u->state >= kUcsiAskStatus) {
        u->changePending = true;
    }

    switch (u->state) {
    case kUcsiFirstRead:
        if (r.cci & kCciResetComp) {
            return ucsiIssue(u, kUcsiClearing, out, kUcsiCmdNotifClear);
        }
        return ucsiIssue(u, kUcsiResetting, out, kUcsiCmdPpmReset);
    case kUcsiClearing:
        if (r.cci & kCciCmdComp) {
            return ucsiIssue(u, kUcsiResetting, out, kUcsiCmdPpmReset);
        }
        break;
    case kUcsiResetting:
        if (r.cci & kCciResetComp) {
            return ucsiIssue(u, kUcsiEnabling, out, kUcsiCmdNotifAll);
        }
        break;
    case kUcsiEnabling:
        if (r.cci & (kCciCmdComp | kCciError)) {
            return ucsiIssue(u, kUcsiAckEnable, out, kUcsiCmdAckCommand);
        }
        break;
    case kUcsiAckEnable:
        if (r.cci & kCciAckComp) {
            return ucsiIssue(u, kUcsiAskCap, out, kUcsiCmdGetCap);
        }
        break;
    case kUcsiAskCap:
        if (r.cci & kCciError) {
            u->errors++;
            return ucsiIssue(u, kUcsiAckCap, out, kUcsiCmdAckCommand);
        }
        if (r.cci & kCciCmdComp) {
            u->capNumConnectors = r.msgIn[1] & 0x7fu;
            u->bcdUsbPd         = static_cast<uint16_t>(r.msgIn[3] & 0xffffu);
            u->bcdTypeC         = static_cast<uint16_t>((r.msgIn[3] >> 16) & 0xffffu);
            return ucsiIssue(u, kUcsiAckCap, out, kUcsiCmdAckCommand);
        }
        break;
    case kUcsiAckCap:
        if (r.cci & kCciAckComp) {
            return ucsiIssue(u, kUcsiAskStatus, out, kUcsiCmdGetConnStat);
        }
        break;
    case kUcsiAskStatus:
        if (r.cci & kCciError) {
            u->errors++;
            return ucsiIssue(u, kUcsiAckStatus, out, kUcsiCmdAckCommand);
        }
        if (r.cci & kCciCmdComp) {
            const UcsiConnectorStatus cs = decodeConnectorStatus(r.msgIn[0], r.msgIn[1]);
            if (!u->statusValid || cs.connected != u->conn.connected ||
                (cs.connectChange && !u->connectChangeLatched)) {
                u->generation++;
            }
            if (cs.connectChange) u->connectChangeLatched = true;
            u->conn        = cs;
            u->statusValid = true;
            return ucsiIssue(u, kUcsiAckStatus, out, kUcsiCmdAckCommand);
        }
        break;
    case kUcsiAckStatus:
        if (r.cci & kCciAckComp) {
            if (u->changeRead) {
                u->changeRead = false;
                u->changes++;
                return ucsiIssue(u, kUcsiAckChange, out, kUcsiCmdAckChange);
            }
            if (u->changePending) {
                u->changePending = false;
                u->changeRead    = true;
                return ucsiIssue(u, kUcsiAskStatus, out, kUcsiCmdGetConnStat);
            }
            u->state   = kUcsiReady;
            u->polling = false;
            return 0u;
        }
        break;
    case kUcsiAckChange:
        if (r.cci & kCciAckComp) {
            u->connectChangeLatched = false;
            if (u->changePending) {
                u->changePending = false;
                u->changeRead    = true;
                return ucsiIssue(u, kUcsiAskStatus, out, kUcsiCmdGetConnStat);
            }
            u->state   = kUcsiReady;
            u->polling = false;
            return 0u;
        }
        break;
    case kUcsiReady:
        if (u->changePending) {
            u->changePending = false;
            u->changeRead    = true;
            return ucsiIssue(u, kUcsiAskStatus, out, kUcsiCmdGetConnStat);
        }
        return 0u;
    default:
        return 0u;
    }

    u->polling = true;
    return 0u;
}

static inline uint32_t ucsiReceive(UcsiSm *u, const uint8_t *msg, uint32_t len, uint8_t *out) {
    if (!u || !msg || len < kPmicGlinkHdrBytes) return 0u;
    if (getLe32(msg + 0) != kOwnerUcsi || u->state == kUcsiIdle || u->state == kUcsiFailed) {
        return 0u;
    }
    const uint32_t op = getLe32(msg + 8);
    if (op == kUcsiOpNotify) {
        uint32_t cci = 0u;
        if (!parseUcsiNotify(msg, len, &cci)) return 0u;
        return buildUcsiReadReq(out);
    }
    if (op == kUcsiOpWrite) {
        uint32_t rc = 0u;
        if (!parseUcsiWriteAck(msg, len, &rc)) return 0u;
        if (rc != 0u) {
            u->errors++;
            u->polling = true;
            return 0u;
        }
        return buildUcsiReadReq(out);
    }
    if (op == kUcsiOpRead) {
        UcsiReadReply rep = {};
        if (!parseUcsiReadReply(msg, len, &rep) || !rep.valid) {
            u->errors++;
            return 0u;
        }
        return ucsiAdvance(u, rep, out);
    }
    return 0u;
}

static inline uint32_t ucsiTick(UcsiSm *u, uint8_t *out) {
    if (!u || !u->polling) return 0u;
    if (++u->polls > kUcsiMaxPolls) {
        u->state   = kUcsiFailed;
        u->polling = false;
        return 0u;
    }
    u->polling = false;
    return buildUcsiReadReq(out);
}

// ---------------------------------------------------------------------------
// 4. AltMode / PAN wire protocol (altmode-glink.ko + msm_drm.ko)
// ---------------------------------------------------------------------------
constexpr uint32_t kAltmodeOpCmd       = 0x15u;
constexpr uint32_t kAltmodeOpNotify    = 0x16u;
constexpr uint32_t kAltmodeCmdPanEn    = 0x10u;
constexpr uint32_t kAltmodeCmdPanAck   = 0x11u;
constexpr uint32_t kAltmodeTxBytes     = 24u;           // 0x18
constexpr uint32_t kAltmodeNotifyBytes = 32u;           // 0x20
constexpr uint16_t kSvidDisplayPort    = 0xff01u;
constexpr uint8_t  kAltmodeMaxPort     = 3u;

enum TypecOrientation : uint8_t {
    kOrientNone    = 0u,
    kOrientNormal  = 1u, // CC1
    kOrientReverse = 2u, // CC2
};

enum AltmodeLinkMode : uint8_t {
    kModeUsbOnly   = 0u,
    kModeDpOnly    = 1u, // 4-lane DP (pin C=3 or E=5)
    kModeUsbDp     = 2u, // 2-lane USB + DP (pin A=1, B=2, D=4, F=6)
};

static inline uint32_t buildAltmodePanEn(uint8_t out[kAltmodeTxBytes]) {
    zeroBytes(out, kAltmodeTxBytes);
    putLe32(out + 0, kOwnerAltmode);
    putLe32(out + 4, kPmicGlinkTypeReq);
    putLe32(out + 8, kAltmodeOpCmd);
    putLe32(out + 12, kAltmodeCmdPanEn);
    return kAltmodeTxBytes;
}

static inline uint32_t buildAltmodePanAck(uint8_t out[kAltmodeTxBytes], uint8_t portIndex) {
    zeroBytes(out, kAltmodeTxBytes);
    putLe32(out + 0, kOwnerAltmode);
    putLe32(out + 4, kPmicGlinkTypeReq);
    putLe32(out + 8, kAltmodeOpCmd);
    putLe32(out + 12, kAltmodeCmdPanAck);
    out[16] = portIndex;
    return kAltmodeTxBytes;
}

struct AltmodeEvent {
    uint16_t         svid;
    uint8_t          portIndex;
    TypecOrientation orientation;
    uint8_t          mux;       // payload[2]: 0=NONE, 1=USB, 2=DP-only(4L), 3=USB+DP(2L)
    uint8_t          pin;       // 0=none, 1=A, 2=B, 3=C, 4=D, 5=E, 6=F
    bool             hpdHigh;
    bool             hpdIrq;
    AltmodeLinkMode  mode;
};

static inline bool parseAltmodeNotify(const uint8_t *msg, uint32_t len, AltmodeEvent *out) {
    if (!msg || !out || len != kAltmodeNotifyBytes) return false;
    if (getLe32(msg + 0) != kOwnerAltmode) return false;
    const uint32_t op = getLe32(msg + 8);
    if ((op & 0xffu) != kAltmodeOpNotify) return false;
    const uint8_t *payload = msg + kPmicGlinkHdrBytes;
    const uint8_t port = payload[0];
    if (port > kAltmodeMaxPort) return false;
    const uint8_t rawOrient = payload[1];
    TypecOrientation orient = kOrientNone;
    if (rawOrient == 0u)      orient = kOrientNormal;
    else if (rawOrient == 1u) orient = kOrientReverse;

    const uint8_t dpState = payload[8];
    const uint8_t pin     = dpState & 0x3fu;
    const bool    hpdHigh = (dpState & 0x40u) != 0u;
    const bool    hpdIrq  = (dpState & 0x80u) != 0u;

    AltmodeLinkMode mode = kModeUsbOnly;
    if (pin != 0u) {
        // Matches msm_drm.ko `dp_altmode_notify`: ((-0x2aULL >> pin) & 1).
        const bool multiFunc = ((static_cast<uint64_t>(-0x2aLL) >> pin) & 1ULL) != 0ULL;
        mode = multiFunc ? kModeUsbDp : kModeDpOnly;
    }

    out->svid        = static_cast<uint16_t>(op >> 16);
    out->portIndex   = port;
    out->orientation = orient;
    out->mux         = payload[2];
    out->pin         = pin;
    out->hpdHigh     = hpdHigh;
    out->hpdIrq      = hpdIrq;
    out->mode        = mode;
    return true;
}

static inline uint32_t qmpTypecCtrlForOrient(TypecOrientation orient) {
    return (orient == kOrientReverse) ? kQmpTypecReverse : kQmpTypecNormal;
}

// ---------------------------------------------------------------------------
// 5. Host-role gate, own-bus guard & FastChg interlock
// ---------------------------------------------------------------------------
static inline bool hostGateOpen(bool statusValid, bool connected, uint8_t partnerType,
                                bool powerSource, bool allowSinkHost) {
    if (!statusValid || !connected) return false;
    if (partnerType != kPartnerUfp && partnerType != kPartnerCableUfp) return false;
    return powerSource || (allowSinkHost && !powerSource);
}

// Automatic host-role gate when manual 5V-boost OTG (`usb_otg`) is OFF:
// Self-powered PD-IN / DP combo UFP docks supply their own power (`powerSource == false`)
// and never require SOCCP 5V VBUS reverse boost (`OTG_SWITCH=0`). Allow them to enter
// xHCI Host automatically alongside plug-and-play DP Alt-Mode while keeping Mac DFP
// cables (`partnerType == kPartnerDfp`, `cableLive == true`) and wall chargers untouched.
static inline bool autoPoweredDockHostOpen(bool autoDockEnabled, bool statusValid,
                                           bool connected, uint8_t partnerType,
                                           bool powerSource, bool cableLive,
                                           bool dpActive) {
    if (!autoDockEnabled || cableLive) return false;
    if (!statusValid || !connected) return false;
    if (partnerType != kPartnerUfp && partnerType != kPartnerCableUfp) return false;
    return !powerSource || dpActive;
}

struct HostGate {
    bool     wanted;
    uint32_t gen;
    uint64_t sinceMs;
    uint32_t failedGenPlus1; // 0 = none
};

// Returns +1 to enter host, -1 to leave host, 0 to stay.
static inline int hostGateStep(HostGate *g, bool open, bool connected, uint32_t gen,
                               bool inHost, uint64_t nowMs, uint32_t debounceMs) {
    if (!connected) g->failedGenPlus1 = 0u;
    const bool want = open && !(g->failedGenPlus1 != 0u && g->failedGenPlus1 == gen + 1u);
    if (want != g->wanted || gen != g->gen) {
        g->wanted  = want;
        g->gen     = gen;
        g->sinceMs = nowMs;
    }
    if (inHost && !want) return -1;
    if (!inHost && want && (nowMs - g->sinceMs) >= debounceMs) return 1;
    return 0;
}

static inline void hostGateMarkFailed(HostGate *g, uint32_t gen) {
    g->failedGenPlus1 = gen + 1u;
}

// When we source VBUS ourselves, our own bus is not an external charger.
static inline bool isOwnBus(bool statusValid, bool connected, bool powerSource) {
    return statusValid && connected && powerSource;
}

static inline bool isOwnBusOrVbus(bool statusValid, bool connected, bool powerSource, bool vbusOn) {
    return vbusOn || isOwnBus(statusValid, connected, powerSource);
}

// Decides whether the Mac CDC-ACM host cable is truly live.
// DWC3 device mode keeps QSCRATCH VBUS/BSV override latched HIGH across unplug, so
// sm8845_usbcon_is_configured() can stay 1 when a powered PD-IN dock immediately supplies
// external VBUS. When UCSI explicitly confirms a connected UFP peripheral/dock (NOT DFP),
// the port is physically NOT attached to a Mac host -> allow immediate OTG host switch.
static inline bool isUsbconCableLiveDecided(bool usbconConfigured, bool telUp, bool usbOnline,
                                            bool boostOn, int32_t vbusMv,
                                            bool ucsiStatusValid, bool ucsiConnected,
                                            uint8_t partnerType) {
    if (!usbconConfigured) return false;
    if (ucsiStatusValid && ucsiConnected &&
        (partnerType == kPartnerUfp || partnerType == kPartnerCableUfp)) {
        return false;
    }
    if (!telUp) return true; // fail closed if telemetry unavailable
    if (usbOnline) return true;
    return (!boostOn && vbusMv > 1500);
}

// Interlock for Opd2515FastChg: refuse flipping WAS4783 or forcing VOOC/PD while host,
// own-bus VBUS boost, connected UFP dock, or DP Alt-Mode is active.
static inline bool fastChgBlockedByUsb(bool hostActive, bool ownBus, bool ufpOrDpActive = false) {
    return hostActive || ownBus || ufpOrDpActive;
}

// ---------------------------------------------------------------------------
// 6. APPS SMMU helpers (read-only safety + identity map table for CB2)
// ---------------------------------------------------------------------------
constexpr uint32_t kSmmuMaxSmr         = 128u;
constexpr uint32_t kSmmuMaxCb          = 80u;
constexpr uint32_t kSmmuCbarStage1S2Byp = (1u << 16) | (3u << 8) | (0xfu << 12);

static inline bool isReservedSmmuBankForUsb(uint32_t bank) {
    switch (bank) {
    case 0u:  // UFS
    case 1u:  // UEFI reserved
    case 3u:  // DPU13 Display
    case 4u:  // UEFI reserved
    case 7u:  // ADSP Audio
    case 8u:  // Iris 4 VPU
    case 9u:  // ADSP Sensors FastRPC
    case 78u: // WCN7750 Wi-Fi
    case 79u: // Goodix Touch
        return true;
    default:
        return bank >= kSmmuMaxCb;
    }
}

static inline bool smrMatchesSid(uint32_t smr, uint16_t sid) {
    if ((smr & (1u << 31)) == 0u) return false;
    const uint32_t id   = smr & 0x7fffu;
    const uint32_t mask = (smr >> 16) & 0x7fffu;
    return ((id ^ sid) & ~mask & 0x7fffu) == 0u;
}

struct SmmuUsbPlan {
    int32_t  err;       // 0 = ok, < 0 = refused
    uint32_t smrIdx;
    uint32_t bank;
    uint32_t how;       // 1 = reuse existing translate bank (e.g. CB2) without touching SMR/S2CR
    uint32_t smrVal;
    uint32_t s2crVal;
};

// Pure read-only plan over a snapshot of SMR/S2CR entries (never emits BYPASS S2CR).
static inline SmmuUsbPlan planUsbSmmuFromSnapshot(const uint32_t *smrs, const uint32_t *s2crs,
                                                  uint32_t nsmr, uint32_t bankSctlr, uint32_t bankCbar) {
    SmmuUsbPlan p = {};
    p.err = -1;
    if (!smrs || !s2crs || nsmr == 0u || nsmr > kSmmuMaxSmr) return p;

    uint32_t matchCount = 0u;
    uint32_t matchIdx   = 0u;
    for (uint32_t i = 0; i < nsmr; ++i) {
        if (smrMatchesSid(smrs[i], static_cast<uint16_t>(kUsbSmmuSid))) {
            matchIdx = i;
            matchCount++;
        }
    }
    if (matchCount == 0u) { p.err = -2; return p; } // No UEFI SMR for 0x40
    if (matchCount > 1u)  { p.err = -3; return p; } // Duplicate SMR would multi-hit fault

    const uint32_t s2cr = s2crs[matchIdx];
    const uint32_t type = (s2cr >> 16) & 3u;
    if (type != 0u) { p.err = -4; return p; }       // Refuse bypass (1) / fault (2/3)

    const uint32_t bank = s2cr & 0xffu;
    if (isReservedSmmuBankForUsb(bank)) { p.err = -5; return p; }
    if ((bankSctlr & 1u) != 0u)         { p.err = -6; return p; } // Already translating
    if (bankCbar != 0u && ((bankCbar >> 16) & 3u) != 1u) { p.err = -7; return p; }

    // Ensure no other valid SMR routes to the same bank.
    for (uint32_t i = 0; i < nsmr; ++i) {
        if (i == matchIdx) continue;
        if ((smrs[i] & (1u << 31)) != 0u && ((s2crs[i] >> 16) & 3u) == 0u && (s2crs[i] & 0xffu) == bank) {
            p.err = -8;
            return p;
        }
    }

    p.err     = 0;
    p.smrIdx  = matchIdx;
    p.bank    = bank;
    p.how     = 1u;
    p.smrVal  = smrs[matchIdx];
    p.s2crVal = s2cr;
    return p;
}

// Fill a 4 KiB level-1 AArch64 identity table covering 2 GiB..64 GiB in 1 GiB blocks
// (AF=1, Inner Shareable SH=3, AP=RW EL1/0, AttrIndx=0 Normal WB, Block descriptor bit 0 = 1).
// OPD2515 DRAM sits in [0x8000_0000..0x1_0000_0000] and [0x9_8000_0000..0xB_0000_0000] (38..44 GiB).
static inline void buildSmmuIdentityL1(uint64_t table[512]) {
    for (uint64_t i = 0; i < 512u; ++i) {
        if (i >= 2u && i < 64u) {
            table[i] = (i << 30) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 1ULL;
        } else {
            table[i] = 0ULL;
        }
    }
}

// ---------------------------------------------------------------------------
// 7. A3.4 OTG 5V VBUS boost (SOCCP PMIC-GLINK owner=0x800a, oplus_chg_v2.ko)
// ---------------------------------------------------------------------------
// Verified directly from OPD2515 oplus_chg_v2.ko (oplus,soccp_support == 1) and
// capture/live.dts (oplus,otg_scheme = 0, qcom,otg_boost_src = 0).
constexpr uint32_t kBattmgrOpNotif         = 0x07u;
constexpr uint32_t kBattmgrOpSoccpSet      = 0x300u;
constexpr uint32_t kBattmgrOpSoccpGet      = 0x301u;
constexpr uint32_t kBattmgrSoccpPktBytes   = 24u;

constexpr uint32_t kBattmgrNotifOtgEnable  = 0x50u; // sets otg_enable=1, VIRQ 0xa
constexpr uint32_t kBattmgrNotifOtgDisable = 0x51u; // sets otg_enable=0, queues cid_work
constexpr uint32_t kBattmgrNotifCidChange  = 0x53u; // queues cid_work + VIRQ 0x1

constexpr uint32_t kSoccpPropOtgApEnable   = 12u;   // 0x0c (oplus_otg_init_status_func)
constexpr uint32_t kSoccpPropOtgSwitch     = 13u;   // 0x0d (oplus_chg_8350_{set,get}_otg_switch_status)
constexpr uint32_t kSoccpPropCidStatus     = 16u;   // 0x10 (oplus_get_otg_online_status_with_cid_scheme)
constexpr uint32_t kSoccpPropTypecMode     = 17u;   // 0x11 (oplus_chg_8350_get_typec_mode)
constexpr uint32_t kSoccpPropOtgVbusEnable = 19u;   // 0x13 (oplus_chg_8350_otg_boost_enable)
constexpr uint32_t kSoccpPropOtgBoostMa    = 59u;   // 0x3b (oplus_chg_8350_set_otg_boost_curr_limit, mA)

constexpr int32_t  kOtgVbusMinVbatMv       = 3600;
constexpr int32_t  kOtgVbusMinSocPct       = 15;
constexpr int32_t  kOtgVbusMinDegC         = 0;
constexpr int32_t  kOtgVbusMaxDegC         = 45;
constexpr int32_t  kOtgVbusColdDegC        = 10;
constexpr uint32_t kOtgVbusDefaultMa       = 500u;
constexpr uint32_t kOtgVbusMinMa           = 100u;
constexpr uint32_t kOtgVbusMaxMa           = 1500u; // stock DT usbtemp_otg_cc_boot_current_limit=2000 mA
constexpr uint32_t kOtgVbusColdClampMa     = 500u;  // matches oplus_chg_8350_set_otg_boost_curr_limit silicon clamp
// Stock oplus_otg_status_check_work has NO active usage duration cap; 0 = unlimited active use
// (guarded by VBAT/SOC/temp/discharge-current protection). Non-zero still allowed for serial tests.
constexpr uint32_t kOtgVbusDefaultLimitS   = 0u;
constexpr uint32_t kOtgVbusMinLimitS       = 15u;
constexpr uint32_t kOtgVbusMaxLimitS       = 3600u;
// Battery & USB VBUS over-current protection thresholds:
// - OPD2515 (7500 mAh / SM8845P) legitimately bursts 15-18 W (3.8-4.5 A) under normal macOS CPU/GPU
//   load, so total battery discharge shedding must sit well above desktop bursts (6.0 A hard /
//   4.0 A when cold/warm/low-SOC, 3 consecutive samples ~6 s) to avoid false drops on keyboards/mice.
// - Separately guard actual USB VBUS output current (ibusMa) against runaway/shorted peripherals.
constexpr int32_t  kOtgVbusHardMaxBatDischgMa   = 6000; // ~24 W sustained battery load
constexpr int32_t  kOtgVbusDerateBatDischgMa    = 4000; // ~16 W when cold (<10C) / hot / low-SOC
constexpr int32_t  kOtgVbusMaxUsbIbusMa         = 1800; // absolute USB VBUS output over-current cap
constexpr uint32_t kOtgVbusUsbOverMarginMa      = 350u; // tolerance above configured effMa
constexpr uint8_t  kOtgVbusProtectTripCount     = 3u;   // 3 consecutive samples (~6 s) debounce
// Stock ColorOS OTG switch idle auto-off (no peripheral connected for 10 min -> auto OFF).
constexpr uint32_t kOtgIdleTimeoutDefaultS = 600u;
constexpr uint32_t kOtgIdleTimeoutMinS     = 30u;
constexpr uint32_t kOtgIdleTimeoutMaxS     = 3600u;
constexpr uint32_t kOtgVbusMaxApRetries    = 3u;
constexpr uint32_t kOtgVbusApRetryMs       = 3000u;
constexpr uint32_t kOtgVbusCidPollMs       = 2000u;
constexpr uint32_t kOtgVbusIdlePollMs      = 5000u;
constexpr uint32_t kOtgVbusGraceMs         = 500u;

enum UsbOtgMode : int32_t {
    kUsbOtgModeOff  = 0,
    kUsbOtgModeUsb2 = 1,
    kUsbOtgModeUsb3 = 2,
};

enum OtgVbusDeny : uint32_t {
    kDenyNone           = 0u,
    kDenyDisabled       = 1u << 0,
    kDenyNoGlink        = 1u << 1,
    kDenyNoTelemetry    = 1u << 2,
    kDenyNoCid          = 1u << 3,
    kDenyUsbOnline      = 1u << 4,
    kDenyNotSourcing    = 1u << 5, // firmware has not sent 0x50 OTG_ENABLE yet
    kDenyPartnerDfp     = 1u << 6,
    kDenyUsbconActive   = 1u << 7,
    kDenyRefused        = 1u << 8,
    kDenyLowVbat        = 1u << 9,
    kDenyLowSoc         = 1u << 10,
    kDenyTempOutOfRange = 1u << 11,
    kDenyTimeLimit      = 1u << 12,
    kDenyOverCurrent    = 1u << 13, // stock oplus_otg_status_check_work 2-sample battery discharge latch
};

struct OtgVbusInput {
    bool     enabled;
    bool     glinkUp;
    bool     haveTel;
    bool     haveTemp;
    bool     haveCid;
    bool     cidPresent;
    bool     usbOnline;
    bool     sourcing;
    bool     partnerDfp;
    bool     usbconConfigured;
    bool     refused;
    bool     overCurrentTripped;
    int32_t  vbatMv;
    int32_t  socPct;
    int32_t  degC;
    int32_t  batDischgMa;
    uint32_t onSec;
    uint32_t limitSec; // 0 = unlimited active use (stock behavior)
};

static inline uint32_t buildBattmgrSoccpGet(uint8_t out[kBattmgrSoccpPktBytes], uint32_t prop) {
    putLe32(out + 0,  kOwnerBattmgr);
    putLe32(out + 4,  kPmicGlinkTypeReq);
    putLe32(out + 8,  kBattmgrOpSoccpGet);
    putLe32(out + 12, 0u);
    putLe32(out + 16, prop);
    putLe32(out + 20, 0u);
    return kBattmgrSoccpPktBytes;
}

static inline uint32_t buildBattmgrSoccpSet(uint8_t out[kBattmgrSoccpPktBytes], uint32_t prop, int32_t val) {
    putLe32(out + 0,  kOwnerBattmgr);
    putLe32(out + 4,  kPmicGlinkTypeReq);
    putLe32(out + 8,  kBattmgrOpSoccpSet);
    putLe32(out + 12, 0u);
    putLe32(out + 16, prop);
    putLe32(out + 20, static_cast<uint32_t>(val));
    return kBattmgrSoccpPktBytes;
}

static inline uint32_t clampOtgBoostMa(uint32_t reqMa, int32_t degC) {
    uint32_t ma = reqMa;
    if (ma < kOtgVbusMinMa) ma = kOtgVbusMinMa;
    if (ma > kOtgVbusMaxMa) ma = kOtgVbusMaxMa;
    if (degC < kOtgVbusColdDegC && ma > kOtgVbusColdClampMa) ma = kOtgVbusColdClampMa;
    return ma;
}

static inline uint32_t clampOtgLimitSec(uint32_t reqSec) {
    if (reqSec == 0u) return 0u;
    if (reqSec < kOtgVbusMinLimitS) return kOtgVbusMinLimitS;
    if (reqSec > kOtgVbusMaxLimitS) return kOtgVbusMaxLimitS;
    return reqSec;
}

static inline uint32_t clampOtgIdleTimeoutSec(uint32_t reqSec) {
    if (reqSec == 0u) return 0u;
    if (reqSec < kOtgIdleTimeoutMinS) return kOtgIdleTimeoutMinS;
    if (reqSec > kOtgIdleTimeoutMaxS) return kOtgIdleTimeoutMaxS;
    return reqSec;
}

static inline bool isOtgOutputOrBatteryUnsafe(int32_t usbIbusMa, uint32_t effMa,
                                              int32_t batDischgMa, int32_t degC, int32_t socPct) {
    const int32_t absUsbMa = (usbIbusMa < 0) ? -usbIbusMa : usbIbusMa;
    const int32_t usbCapMa = static_cast<int32_t>(effMa + kOtgVbusUsbOverMarginMa);
    if (absUsbMa >= kOtgVbusMaxUsbIbusMa || (effMa > 0u && absUsbMa > usbCapMa)) return true;
    if (batDischgMa >= kOtgVbusHardMaxBatDischgMa) return true;
    if (batDischgMa >= kOtgVbusDerateBatDischgMa &&
        (degC < kOtgVbusColdDegC || degC > kOtgVbusMaxDegC || socPct < kOtgVbusMinSocPct)) {
        return true;
    }
    return false;
}

static inline bool updateOtgOverCurrentLatch(uint8_t *consecCnt, bool *tripped, bool unsafe) {
    if (!consecCnt || !tripped) return false;
    if (unsafe) {
        if (*consecCnt < 255u) (*consecCnt)++;
        if (*consecCnt >= kOtgVbusProtectTripCount) *tripped = true;
    } else {
        *consecCnt = 0u;
    }
    return *tripped;
}

static inline bool shouldOtgIdleAutoOff(bool enabled, bool peripheralActive, uint64_t idleStartMs,
                                        uint64_t nowMs, uint32_t timeoutSec, uint32_t *outRemainSec) {
    if (!enabled || timeoutSec == 0u) {
        if (outRemainSec) *outRemainSec = 0u;
        return false;
    }
    if (peripheralActive) {
        if (outRemainSec) *outRemainSec = timeoutSec;
        return false;
    }
    const uint64_t elapsedSec = (nowMs > idleStartMs) ? ((nowMs - idleStartMs) / 1000ULL) : 0ULL;
    if (elapsedSec >= static_cast<uint64_t>(timeoutSec)) {
        if (outRemainSec) *outRemainSec = 0u;
        return true;
    }
    if (outRemainSec) *outRemainSec = timeoutSec - static_cast<uint32_t>(elapsedSec);
    return false;
}

// Fail-closed policy: returns kDenyNone (0) strictly when every safety condition passes.
static inline uint32_t evaluateOtgVbus(const OtgVbusInput &in) {
    uint32_t deny = kDenyNone;
    if (!in.enabled)                                         deny |= kDenyDisabled;
    if (!in.glinkUp)                                         deny |= kDenyNoGlink;
    if (!in.haveTel)                                         deny |= kDenyNoTelemetry;
    if (!in.haveCid || !in.cidPresent)                       deny |= kDenyNoCid;
    if (in.usbOnline)                                        deny |= kDenyUsbOnline;
    if (!in.sourcing)                                        deny |= kDenyNotSourcing;
    if (in.partnerDfp)                                       deny |= kDenyPartnerDfp;
    if (in.usbconConfigured)                                 deny |= kDenyUsbconActive;
    if (in.refused)                                          deny |= kDenyRefused;
    if (!in.haveTel || in.vbatMv < kOtgVbusMinVbatMv)        deny |= kDenyLowVbat;
    if (!in.haveTel || in.socPct < kOtgVbusMinSocPct)        deny |= kDenyLowSoc;
    if (!in.haveTemp || in.degC < kOtgVbusMinDegC ||
        in.degC > kOtgVbusMaxDegC)                           deny |= kDenyTempOutOfRange;
    if (in.limitSec > 0u && in.onSec >= in.limitSec)         deny |= kDenyTimeLimit;
    if (in.overCurrentTripped)                               deny |= kDenyOverCurrent;
    return deny;
}

} // namespace opd2515_usb

#endif // OPD2515_USB_PROTO_H
