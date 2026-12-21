// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): USB-C Host (xHCI) / UCSI 2.1 / AltMode Driver (A1.1–A1.3).
//
// Zero MMIO / SPMI / GLINK writes occur at boot.
//   - A1.1: Strictly read-only `usb status|regs|smmu|rptr|phy|ucsi|altmode|all` commands.
//   - A1.2: DWC3 Device<->Host role switch (`usb host enter [sec] [ss]` / `leave` / `status`),
//           SMMU CB2 Stage-1 identity map (2..64 GiB), eUSB2 repeater SPMI tuning + 19.2 MHz clk,
//           M31 0x1bc HS_DISCONNECT_EN_TX, optional QMP SS PIPE clk + LLUCTL0 FORCE_GEN1,
//           PSCI idle WFI hold, auto-return timer, and synchronous reset hook.
//   - A1.3: UCSI 2.1 HostGate auto-role (`usb otg on|off`, `usb otg sink on|off`, default OFF),
//           FastChg WAS4783 interlock, and Battery own-bus guard.
#include "Opd2515Usb.h"
#include "Opd2515UsbProto.h"
#include "Opd2515PowerProto.h"
#include "Opd2515Dp.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
uint32_t opd2515_psci_idle_get_mode(void);
int opd2515_psci_idle_set_mode(uint32_t mode);
void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out);
int opd2515_battery_get_soccp_temp(int32_t *outCentiC);
void opd2515_battery_refresh_now(void);
}

using namespace opd2515_usb;

namespace {

constexpr uint64_t kSpmiCorePhys  = 0x0c400000ULL;
constexpr uint64_t kSpmiMapPhys   = 0x0c403000ULL;
constexpr uint64_t kSpmiOwnerPhys = 0x0c42a000ULL;
constexpr uint64_t kSpmiObsPhys   = 0x0c4c0000ULL;
constexpr uint64_t kSpmiChnPhys   = 0x0c900000ULL;
constexpr uint32_t kObsStrideV8   = 0x20u;
constexpr uint32_t kChnStrideV8   = 0x200u;
constexpr uint32_t kOpExtReadl    = 1u;
constexpr uint32_t kStatusDone    = 1u << 0;
constexpr uint32_t kStatusErrMask = 0x0eu;

enum UsbCmdMask : uint32_t {
    kCmdStatus     = 1u << 0,
    kCmdRegs       = 1u << 1,
    kCmdSmmu       = 1u << 2,
    kCmdRptr       = 1u << 3,
    kCmdPhy        = 1u << 4,
    kCmdUcsiRead   = 1u << 5,
    kCmdUcsiInit   = 1u << 6,
    kCmdAltEn      = 1u << 7,
    kCmdAltStatus  = 1u << 8,
    kCmdHostEnter  = 1u << 9,
    kCmdHostLeave  = 1u << 10,
    kCmdHostStatus = 1u << 11,
    kCmdVbusStatus = 1u << 12,
    kCmdVbusDisarm = 1u << 13,
};

struct UsbState {
    bool              inited;
    thread_call_t     workCall;
    thread_call_t     tickCall;
    thread_call_t     returnCall;
    thread_call_t     devonCall;
    thread_call_t     otgCall;
    thread_call_t     vbusCall;
    IOLock           *lock;
    volatile uint32_t pendingCmd;
    volatile uint32_t glinkUp;
    volatile uint32_t hostActive;
    volatile uint32_t hostBusy;

    // Requested host-enter parameters
    volatile uint32_t reqReturnSec;
    volatile uint32_t reqEnableSs;
    bool              hostSsActive;
    bool              hostByOtg;
    uint32_t          savedIdleMode;
    uint64_t          hostEnterMs;

    // A1.3 OTG auto-role state
    bool              otgEnabled;
    bool              autoDockEnabled; // Passive self-powered PD-IN / DP UFP dock auto-host (no 5V boost)
    bool              otgAllowSink;
    bool              otgEnableSs;
    bool              otgIdleManaged;
    uint32_t          otgIdleTimeoutSec;
    uint64_t          otgIdleStartMs;
    HostGate          gate;

    // A3.4 OTG 5V VBUS boost state (default OFF; zero boot-time writes)
    bool              vbusEnabled;
    volatile uint32_t vbusOn;
    bool              vbusSourcing;
    uint64_t          vbusSourcingMs;
    bool              vbusRefused;
    bool              vbusReleased;
    bool              vbusApSent;
    bool              vbusWantSw;
    uint8_t           vbusOcConsec;
    bool              vbusOcTripped;
    uint32_t          vbusMa;
    uint32_t          vbusLimitSec;
    uint64_t          vbusOnStartMs;
    uint64_t          vbusOnMsAccum;
    uint32_t          vbusRetries;
    uint64_t          vbusLastRetryMs;
    uint32_t          vbusLastDeny;
    uint32_t          vbusLastLogKey;
    bool              vbusHasLogged;
    uint32_t          vbusNotifMask; // bit0=0x50, bit1=0x51, bit2=0x53
    uint32_t          vbusNotifCnt;
    uint32_t          vbusLastNotif;
    bool              cidValid;
    int32_t           cidVal;
    uint64_t          cidRxMs;
    bool              swValid;
    int32_t           swVal;
    bool              apEnValid;
    int32_t           apEnVal;
    bool              tcModeValid;
    int32_t           tcModeVal;
    uint32_t          lastSetProp;
    int32_t           lastSetRes;
    uint32_t          lastSetCnt;
    uint8_t           vbusResetBuf[kBattmgrSoccpPktBytes];

    // Static buffers (never placed on stack to stay well under 512 B Gate A budget)
    uint8_t           txBuf[kPmicGlinkMaxMsg];
    uint8_t           altTxBuf[kAltmodeTxBytes];
    uint32_t          smrSnap[kSmmuMaxSmr];
    uint32_t          s2crSnap[kSmmuMaxSmr];

    // UCSI & AltMode observation state
    UcsiSm            ucsi;
    UcsiReadReply     lastRead;
    uint32_t          ucsiRxCnt;
    uint32_t          ucsiNotifyCnt;
    uint32_t          ucsiLastNotifyCci;
    uint32_t          ucsiTxCnt;
    uint32_t          ucsiTxErr;
    uint32_t          ucsiLastWriteRc;
    bool              hasLastRead;

    AltmodeEvent      lastAlt;
    AltmodeEvent      lastDpAlt;
    uint32_t          altRxCnt;
    uint32_t          dpAltRxCnt;
    uint32_t          altAckCnt;
    uint32_t          altDropCnt;
    bool              hasLastAlt;
    bool              hasLastDpAlt;
    bool              altEnabled;

    // Cached SPMI v8 observer & channel for eusb2-repeater@fd00 (PPID 0x7fd)
    bool              rptrProbed;
    bool              rptrWrOk;
    int32_t           rptrApid;
    uint32_t          rptrOwner;
    IOMemoryMap      *rptrObsMap;
    volatile uint8_t *rptrObsVa;
    IOMemoryMap      *rptrChnMap;
    volatile uint8_t *rptrChnVa;

    // Cached RW MMIO & SMMU L1 page (also used by synchronous reset hook)
    IOMemoryMap      *dwcMap;
    volatile uint8_t *dwcVa;
    IOMemoryMap      *qsMap;
    volatile uint8_t *qsVa;
    IOMemoryMap      *hsMap;
    volatile uint8_t *hsVa;
    IOMemoryMap      *ssMap;
    volatile uint8_t *ssVa;
    IOMemoryMap      *smmuMap;
    volatile uint8_t *smmuVa;
    IOBufferMemoryDescriptor *smmuL1Desc;
    uint64_t          smmuL1Pa;
    bool              smmuHostOn;
    uint32_t          smmuBank;
    uint32_t          smmuAsid;
    uint32_t          smmuCbOff;
    uint32_t          smmuSavedSctlr;
};

static UsbState gUsb = {};

// Gunyah EL2 ISV=1 compliant non-writeback MMIO accessors.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t val = 0u;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    volatile uint8_t *addr = base + off;
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(addr) : "memory");
}

__attribute__((noinline))
void mmioRmw32(volatile uint8_t *base, uint32_t off, uint32_t clr, uint32_t set) {
    mmioWr32(base, off, (mmioRd32(base, off) & ~clr) | set);
}

__attribute__((noinline))
uint64_t nowMs() {
    uint64_t ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

__attribute__((noinline))
IOMemoryMap *mapMmio(uint64_t phys, uint64_t size, volatile uint8_t **outVa, bool readOnly) {
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return nullptr;
    IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache;
    if (readOnly) opts |= kIOMapReadOnly;
    IOMemoryMap *m = mem->map(opts);
    mem->release();
    if (!m || !m->getVirtualAddress()) {
        OSSafeReleaseNULL(m);
        return nullptr;
    }
    *outVa = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
    return m;
}

__attribute__((noinline))
void armCallMs(thread_call_t call, uint32_t ms) {
    if (!call) return;
    uint64_t deadline = 0u;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    thread_call_enter_delayed(call, deadline);
}

__attribute__((noinline))
void sendUcsiPacket(uint32_t len) {
    if (len == 0u || len > kPmicGlinkMaxMsg) return;
    const int rc = opd2515_pmic_glink_send(gUsb.txBuf, len);
    if (rc == 0) gUsb.ucsiTxCnt++;
    else gUsb.ucsiTxErr++;
}

__attribute__((noinline))
int obsRead8(volatile uint8_t *obsVa, uint8_t regAddr, uint8_t *outVal) {
    if (!obsVa || !outVal) return -1;
    const uint32_t cmd = (kOpExtReadl << 27) | (static_cast<uint32_t>(regAddr) << 4);
    mmioWr32(obsVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(obsVa, 0x08u);
        if (st & kStatusDone) {
            if (st & kStatusErrMask) return -3;
            *outVal = static_cast<uint8_t>(mmioRd32(obsVa, 0x18u) & 0xffu);
            return 0;
        }
    }
    return -4;
}

__attribute__((noinline))
int chnWrite8(volatile uint8_t *chnVa, uint8_t regAddr, uint8_t val) {
    if (!chnVa) return -1;
    mmioWr32(chnVa, 0x10u, val);
    const uint32_t cmd = static_cast<uint32_t>(regAddr) << 4; // EXT_WRITEL (0), bc=0 (1 B)
    mmioWr32(chnVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(chnVa, 0x08u);
        if (st & kStatusDone) return (st == kStatusDone) ? 0 : -3;
    }
    return -4;
}

__attribute__((noinline))
bool ensureRptrProbedLocked() {
    if (gUsb.rptrProbed) return gUsb.rptrObsVa != nullptr;
    gUsb.rptrProbed = true;
    gUsb.rptrApid   = -1;

    volatile uint8_t *core = nullptr, *cmap = nullptr, *own = nullptr;
    IOMemoryMap *mCore = mapMmio(kSpmiCorePhys, 0x1000u, &core, true);
    IOMemoryMap *mMap  = mapMmio(kSpmiMapPhys, 0x8000u, &cmap, true);
    IOMemoryMap *mOwn  = mapMmio(kSpmiOwnerPhys, 0x8000u, &own, true);
    if (!mCore || !mMap || !mOwn) {
        OSSafeReleaseNULL(mCore); OSSafeReleaseNULL(mMap); OSSafeReleaseNULL(mOwn);
        return false;
    }

    const uint32_t ver  = mmioRd32(core, 0x0000u);
    const uint32_t feat = mmioRd32(core, 0x0004u);
    const bool v8 = ((ver >> 28) & 0xfu) >= 8u;
    uint32_t maxApids = v8 ? (feat & 0x1fffu) : (feat & 0x7ffu);
    if (maxApids == 0u || maxApids > 4096u) maxApids = 2048u;

    for (uint32_t apid = 0u; apid < maxApids; ++apid) {
        const uint32_t m = mmioRd32(cmap, apid * 4u);
        if (m == 0u || m == 0xffffffffu) continue;
        const uint32_t ppid = v8 ? (m & 0xfffu) : ((m >> 8) & 0xfffu);
        if (ppid == kRepeaterPpid) {
            gUsb.rptrApid  = static_cast<int32_t>(apid);
            gUsb.rptrOwner = mmioRd32(own, apid * 4u);
            gUsb.rptrWrOk  = (gUsb.rptrOwner & 7u) == 0u;
            break;
        }
    }

    OSSafeReleaseNULL(mCore); OSSafeReleaseNULL(mMap); OSSafeReleaseNULL(mOwn);
    if (gUsb.rptrApid >= 0) {
        const uint64_t obsPa = kSpmiObsPhys + static_cast<uint64_t>(gUsb.rptrApid) * kObsStrideV8;
        gUsb.rptrObsMap = mapMmio(obsPa, 0x20u, &gUsb.rptrObsVa, false);
        if (gUsb.rptrWrOk) {
            const uint64_t chnPa = kSpmiChnPhys + static_cast<uint64_t>(gUsb.rptrApid) * kChnStrideV8;
            gUsb.rptrChnMap = mapMmio(chnPa, 0x200u, &gUsb.rptrChnVa, false);
            if (!gUsb.rptrChnVa) gUsb.rptrWrOk = false;
        }
    }
    return gUsb.rptrObsVa != nullptr;
}

__attribute__((noinline))
void repeaterSetHostLocked(bool host) {
    if (!ensureRptrProbedLocked() || !gUsb.rptrWrOk || !gUsb.rptrChnVa) return;
    const RegPair8 *tbl = host ? kRptrHostTune : kRptrDeviceTune;
    (void)chnWrite8(gUsb.rptrChnVa, kRptrRegEnCtl1, 0x80u);
    for (size_t i = 0; i < kRptrTuneCount; ++i) {
        (void)chnWrite8(gUsb.rptrChnVa, tbl[i].reg, tbl[i].val);
    }
    const uint8_t clkForce = host ? 0x40u : 0x00u;
    (void)chnWrite8(gUsb.rptrChnVa, kRptrRegForceEn5, clkForce);
    (void)chnWrite8(gUsb.rptrChnVa, kRptrRegForceVal5, clkForce);
}

__attribute__((noinline))
bool ensureHostMmioLocked() {
    if (!gUsb.dwcMap)  gUsb.dwcMap  = mapMmio(kDwc3Phys, kDwc3RegsSize, &gUsb.dwcVa, false);
    if (!gUsb.qsMap)   gUsb.qsMap   = mapMmio(kQscratchPagePhys, kQscratchPageSize, &gUsb.qsVa, false);
    if (!gUsb.hsMap)   gUsb.hsMap   = mapMmio(kHsPhyPhys, 0x1000u, &gUsb.hsVa, false);
    if (!gUsb.ssMap)   gUsb.ssMap   = mapMmio(kSsPhyPhys, kSsPhySize, &gUsb.ssVa, false);
    if (!gUsb.smmuMap) gUsb.smmuMap = mapMmio(kAppsSmmuPhys, kAppsSmmuSize, &gUsb.smmuVa, false);
    return gUsb.dwcVa && gUsb.qsVa && gUsb.smmuVa;
}

__attribute__((noinline))
int smmuEnableHostLocked() {
    if (gUsb.smmuHostOn) return 0;
    if (!gUsb.smmuVa) return -1;
    if (!gUsb.smmuL1Desc) {
        gUsb.smmuL1Desc = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            4096u, 4096u);
        if (!gUsb.smmuL1Desc) return -12;
        uint64_t *tbl = reinterpret_cast<uint64_t *>(gUsb.smmuL1Desc->getBytesNoCopy());
        if (!tbl) return -12;
        buildSmmuIdentityL1(tbl);
        const uint8_t *p = reinterpret_cast<const uint8_t *>(tbl);
        for (uint32_t off = 0u; off < 4096u; off += 64u) {
            __asm__ volatile("dc cvac, %0" :: "r"(p + off) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
        gUsb.smmuL1Pa = gUsb.smmuL1Desc->getPhysicalAddress();
        if (gUsb.smmuL1Pa == 0u || (gUsb.smmuL1Pa & 0xfffu) != 0u) return -14;
    }

    const uint32_t id0  = mmioRd32(gUsb.smmuVa, 0x20u);
    const uint32_t id1  = mmioRd32(gUsb.smmuVa, 0x24u);
    const uint32_t nsmr = id0 & 0xffu;
    const uint32_t ncb  = id1 & 0xffu;
    const uint32_t pg   = (id1 >> 31) ? 0x10000u : 0x1000u;
    const uint32_t npg  = 1u << (((id1 >> 28) & 7u) + 1u);
    if (nsmr == 0u || nsmr > kSmmuMaxSmr || ncb < 3u) return -20;

    uint32_t candBank = 2u;
    for (uint32_t i = 0u; i < nsmr; ++i) {
        gUsb.smrSnap[i]  = mmioRd32(gUsb.smmuVa, 0x800u + i * 4u);
        gUsb.s2crSnap[i] = mmioRd32(gUsb.smmuVa, 0xc00u + i * 4u);
        if (smrMatchesSid(gUsb.smrSnap[i], static_cast<uint16_t>(kUsbSmmuSid))) {
            candBank = gUsb.s2crSnap[i] & 0xffu;
        }
    }
    if (candBank >= ncb || static_cast<uint64_t>(npg + candBank + 1u) * pg > kAppsSmmuSize) return -21;
    const uint32_t cbOff = (npg + candBank) * pg;
    const uint32_t cbar  = mmioRd32(gUsb.smmuVa, pg + candBank * 4u);
    const uint32_t sctlr = mmioRd32(gUsb.smmuVa, cbOff + 0x00u);

    const SmmuUsbPlan plan = planUsbSmmuFromSnapshot(gUsb.smrSnap, gUsb.s2crSnap, nsmr, sctlr, cbar);
    if (plan.err != 0) {
        sm8845_usbcon_printf("[usb] smmu: plan refused err=%d (cb=%u sctlr=0x%x cbar=0x%x)\r\n",
                             plan.err, candBank, sctlr, cbar);
        return plan.err;
    }

    const uint32_t asid = plan.bank;
    if (mmioRd32(gUsb.smmuVa, pg + 0x800u + plan.bank * 4u) != 1u) {
        mmioWr32(gUsb.smmuVa, pg + 0x800u + plan.bank * 4u, 1u);
    }
    if (((cbar >> 16) & 3u) != 1u) {
        mmioWr32(gUsb.smmuVa, pg + plan.bank * 4u, kSmmuCbarStage1S2Byp);
    }
    mmioWr32(gUsb.smmuVa, cbOff + 0x10u, 2u | (7u << 15)); // TCR2: 40-bit PA, SEP=7
    mmioWr32(gUsb.smmuVa, cbOff + 0x20u, static_cast<uint32_t>(gUsb.smmuL1Pa));
    mmioWr32(gUsb.smmuVa, cbOff + 0x24u, static_cast<uint32_t>(gUsb.smmuL1Pa >> 32) | (asid << 16));
    mmioWr32(gUsb.smmuVa, cbOff + 0x30u, 28u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
    mmioWr32(gUsb.smmuVa, cbOff + 0x38u, 0xffu);
    mmioWr32(gUsb.smmuVa, cbOff + 0x3cu, 0u);
    mmioWr32(gUsb.smmuVa, cbOff + 0x610u, asid);
    mmioWr32(gUsb.smmuVa, cbOff + 0x7f0u, 0u);
    for (uint32_t i = 0u; i < 50000u && (mmioRd32(gUsb.smmuVa, cbOff + 0x7f4u) & 1u); ++i) {}
    mmioWr32(gUsb.smmuVa, cbOff + 0x58u, mmioRd32(gUsb.smmuVa, cbOff + 0x58u));
    mmioWr32(gUsb.smmuVa, cbOff + 0x00u, 1u | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12));

    if ((mmioRd32(gUsb.smmuVa, cbOff + 0x00u) & 1u) == 0u ||
        mmioRd32(gUsb.smmuVa, cbOff + 0x20u) != static_cast<uint32_t>(gUsb.smmuL1Pa)) {
        mmioWr32(gUsb.smmuVa, cbOff + 0x00u, sctlr & ~1u);
        return -22;
    }

    gUsb.smmuBank       = plan.bank;
    gUsb.smmuAsid       = asid;
    gUsb.smmuCbOff      = cbOff;
    gUsb.smmuSavedSctlr = sctlr;
    gUsb.smmuHostOn     = true;
    return 0;
}

__attribute__((noinline))
uint32_t smmuDisableHostNoLock() {
    if (!gUsb.smmuHostOn || !gUsb.smmuVa) return 0u;
    const uint32_t fsr = mmioRd32(gUsb.smmuVa, gUsb.smmuCbOff + 0x58u);
    mmioWr32(gUsb.smmuVa, gUsb.smmuCbOff + 0x00u, gUsb.smmuSavedSctlr & ~1u);
    mmioWr32(gUsb.smmuVa, gUsb.smmuCbOff + 0x610u, gUsb.smmuAsid);
    mmioWr32(gUsb.smmuVa, gUsb.smmuCbOff + 0x7f0u, 0u);
    for (uint32_t i = 0u; i < 50000u && (mmioRd32(gUsb.smmuVa, gUsb.smmuCbOff + 0x7f4u) & 1u); ++i) {}
    mmioWr32(gUsb.smmuVa, gUsb.smmuCbOff + 0x58u, fsr);
    gUsb.smmuHostOn = false;
    return fsr;
}

__attribute__((noinline))
void xhciHaltResetNoLock() {
    if (!gUsb.dwcVa) return;
    const uint32_t capLen = mmioRd32(gUsb.dwcVa, 0x0000u) & 0xffu;
    if (capLen == 0u || capLen >= 0x200u) return;
    mmioRmw32(gUsb.dwcVa, capLen + 0x00u, 1u, 0u); // USBCMD.RUN = 0
    for (uint32_t i = 0u; i < 50000u && (mmioRd32(gUsb.dwcVa, capLen + 0x04u) & 1u) == 0u; ++i) {
        IODelay(1);
    }
    mmioRmw32(gUsb.dwcVa, capLen + 0x00u, 0u, 1u << 1); // USBCMD.HCRST = 1
    for (uint32_t i = 0u; i < 100000u && (mmioRd32(gUsb.dwcVa, capLen + 0x00u) & (1u << 1)) != 0u; ++i) {
        IODelay(1);
    }
}

void usbResetHook(void) {
    if (__atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE)) {
        if (__atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE)) {
            (void)opd2515_pmic_glink_send(gUsb.vbusResetBuf,
                                          buildBattmgrSoccpSet(gUsb.vbusResetBuf, kSoccpPropOtgVbusEnable, 0));
            __atomic_store_n(&gUsb.vbusOn, 0u, __ATOMIC_RELEASE);
        }
        if (gUsb.vbusWantSw || (gUsb.swValid && gUsb.swVal != 0)) {
            (void)opd2515_pmic_glink_send(gUsb.vbusResetBuf,
                                          buildBattmgrSoccpSet(gUsb.vbusResetBuf, kSoccpPropOtgSwitch, 0));
            gUsb.vbusWantSw = false;
        }
    }
    if (!__atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE)) return;
    xhciHaltResetNoLock();
    (void)smmuDisableHostNoLock();
    if (gUsb.dwcVa) {
        mmioRmw32(gUsb.dwcVa, kDwc3Gctl, kGctlPrtCapMask | kGctlDsblClkGtng, kGctlPrtCapDevice);
    }
    __atomic_store_n(&gUsb.hostActive, 0u, __ATOMIC_RELEASE);
}

void leaveHostInternal(const char *reason);

__attribute__((noinline))
int enterHostInternal(uint32_t returnSec, bool enableSs, bool byOtg) {
    if (__atomic_exchange_n(&gUsb.hostBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return -16;
    if (__atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gUsb.hostBusy, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    if (returnSec != 0u) {
        if (returnSec < 5u) returnSec = 5u;
        if (returnSec > 300u) returnSec = 300u;
    }

    if (enableSs && opd2515_dp_wants_4lane()) {
        enableSs = false; // 4-lane DP Pin C/E owns all SS lanes; keep USB 2.0 Host only
    }
    IOLockLock(gUsb.lock);
    const bool mmioOk = ensureHostMmioLocked();
    const TypecOrientation orient = gUsb.hasLastDpAlt && gUsb.lastDpAlt.orientation != kOrientNone
                                        ? gUsb.lastDpAlt.orientation
                                        : (gUsb.hasLastAlt ? gUsb.lastAlt.orientation : kOrientNone);
    IOLockUnlock(gUsb.lock);
    if (!mmioOk) {
        sm8845_usbcon_printf("[usb] host: MMIO map failed\r\n");
        __atomic_store_n(&gUsb.hostBusy, 0u, __ATOMIC_RELEASE);
        return -12;
    }

    sm8845_usbcon_printf("[usb] host: entering (ret=%us ss=%u otg=%u) - serial console pausing...\r\n",
                         returnSec, enableSs ? 1u : 0u, byOtg ? 1u : 0u);
    IOSleep(20);

    const int src = sm8845_usbcon_suspend_for_host();
    if (src != 0) {
        sm8845_usbcon_printf("[usb] host: usbcon suspend failed rc=%d\r\n", src);
        __atomic_store_n(&gUsb.hostBusy, 0u, __ATOMIC_RELEASE);
        return src;
    }

    gUsb.savedIdleMode = opd2515_psci_idle_get_mode();
    (void)opd2515_psci_idle_set_mode(0u); // Hold WFI while hosting (SM8845/8850 inbound transfer quirk)

    IOLockLock(gUsb.lock);
    const int mrc = smmuEnableHostLocked();
    if (mrc != 0) {
        IOLockUnlock(gUsb.lock);
        (void)opd2515_psci_idle_set_mode(gUsb.savedIdleMode);
        (void)sm8845_usbcon_resume_from_host();
        __atomic_store_n(&gUsb.hostBusy, 0u, __ATOMIC_RELEASE);
        return mrc;
    }

    if (gUsb.hsVa) {
        mmioRmw32(gUsb.hsVa, kM31Xcfgi199_192, 0u, 1u << 4); // HS_DISCONNECT_EN_TX
    }
    if (enableSs && gUsb.ssVa) {
        if (orient != kOrientNone) {
            mmioWr32(gUsb.ssVa, kQmpComTypecCtrl, qmpTypecCtrlForOrient(orient));
        }
        // Switch QSCRATCH PIPE clock back to QMP PHY (clear UTMI-as-PIPE bits 0|3 under bit 8 mux).
        mmioRmw32(gUsb.qsVa, kQsGeneralCfg, 0u, 1u << 8);
        IODelay(100);
        mmioRmw32(gUsb.qsVa, kQsGeneralCfg, (1u << 0) | (1u << 3), 0u);
        IODelay(100);
        mmioRmw32(gUsb.qsVa, kQsGeneralCfg, 1u << 8, 0u);
        mmioRmw32(gUsb.dwcVa, kDwc3Lluctl0, 0u, kLluctlForceGen1);
    }

    // DWC_usb31 2.00a (>= 1.90a): skip GCTL.CoreSoftReset; run DCTL.CSFTRST once.
    mmioWr32(gUsb.dwcVa, kDwc3Dctl, (mmioRd32(gUsb.dwcVa, kDwc3Dctl) & ~(kDctlRunStop | (0xfu << 5))) | kDctlCsftRst);
    for (uint32_t i = 0u; i < 10u && (mmioRd32(gUsb.dwcVa, kDwc3Dctl) & kDctlCsftRst) != 0u; ++i) {
        IOSleep(20);
    }
    IOSleep(50);

    mmioRmw32(gUsb.dwcVa, kDwc3Gctl, kGctlPrtCapMask, kGctlPrtCapHost | kGctlDsblClkGtng);
    mmioRmw32(gUsb.dwcVa, kDwc3Gusb2phycfg0, kGusb2SusphyEn, 0u);
    mmioRmw32(gUsb.dwcVa, kDwc3Gusb3pipectl0, kGusb3Susphy | kGusb3UxExitPx, 0u);
    mmioRmw32(gUsb.dwcVa, kDwc3Guctl1, 0u, kGuctl1ResumeHsHost);
    mmioRmw32(gUsb.qsVa, kQsHsPhyCtrl, (1u << 20) | (1u << 28), 0u);
    mmioRmw32(gUsb.qsVa, kQsSsPhyCtrl, 1u << 24, 0u);
    repeaterSetHostLocked(true);

    gUsb.hostSsActive = enableSs;
    gUsb.hostByOtg    = byOtg;
    gUsb.hostEnterMs  = nowMs();
    __atomic_store_n(&gUsb.hostActive, 1u, __ATOMIC_RELEASE);
    IOLockUnlock(gUsb.lock);

    const int xrc = opd2515_xhci_enter();
    sm8845_usbcon_printf("[usb] host: AppleUSBXHCI enter rc=%d (CB%u L1=0x%llx)\r\n",
                         xrc, gUsb.smmuBank, static_cast<unsigned long long>(gUsb.smmuL1Pa));
    if (xrc != 0) {
        IOLockLock(gUsb.lock);
        hostGateMarkFailed(&gUsb.gate, gUsb.ucsi.generation);
        IOLockUnlock(gUsb.lock);
        __atomic_store_n(&gUsb.hostBusy, 0u, __ATOMIC_RELEASE);
        leaveHostInternal("xhci-start-failed");
        return xrc;
    }

    __atomic_store_n(&gUsb.hostBusy, 0u, __ATOMIC_RELEASE);
    if (returnSec > 0u) armCallMs(gUsb.returnCall, returnSec * 1000u);
    armCallMs(gUsb.devonCall, 150u);
    return 0;
}

__attribute__((noinline))
void leaveHostInternal(const char *reason) {
    if (__atomic_exchange_n(&gUsb.hostBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    if (!__atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&gUsb.hostBusy, 0u, __ATOMIC_RELEASE);
        return;
    }
    if (gUsb.returnCall) thread_call_cancel(gUsb.returnCall);
    if (gUsb.devonCall)  thread_call_cancel_wait(gUsb.devonCall);

    uint32_t ps1 = 0u, ps2 = 0u;
    if (gUsb.dwcVa) {
        const uint32_t cap = mmioRd32(gUsb.dwcVa, 0x0000u) & 0xffu;
        if (cap > 0u && cap < 0x200u) {
            ps1 = mmioRd32(gUsb.dwcVa, cap + 0x400u);
            ps2 = mmioRd32(gUsb.dwcVa, cap + 0x410u);
        }
    }
    opd2515_xhci_dump_status();
    opd2515_xhci_leave();

    IOLockLock(gUsb.lock);
    xhciHaltResetNoLock();
    const uint32_t fsr = smmuDisableHostNoLock();
    repeaterSetHostLocked(false);
    if (gUsb.dwcVa) {
        mmioRmw32(gUsb.dwcVa, kDwc3Gctl, kGctlPrtCapMask | kGctlDsblClkGtng, kGctlPrtCapDevice);
    }
    gUsb.hostSsActive = false;
    gUsb.hostByOtg    = false;
    const uint32_t durMs = static_cast<uint32_t>(nowMs() - gUsb.hostEnterMs);
    __atomic_store_n(&gUsb.hostActive, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(gUsb.lock);

    (void)opd2515_psci_idle_set_mode(gUsb.savedIdleMode);
    const int rrc = sm8845_usbcon_resume_from_host();
    __atomic_store_n(&gUsb.hostBusy, 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[usb] host: left (%s) dur=%ums PORTSC=[0x%08x 0x%08x] CB%u_FSR=0x%x resume_rc=%d\r\n",
                         reason ? reason : "-", durMs, ps1, ps2, gUsb.smmuBank, fsr, rrc);
}

__attribute__((noinline))
const char *orientName(TypecOrientation o) {
    if (o == kOrientNormal)  return "NORMAL(CC1)";
    if (o == kOrientReverse) return "REVERSE(CC2)";
    return "NONE";
}

__attribute__((noinline))
const char *partnerName(uint8_t p) {
    switch (p) {
    case kPartnerDfp:          return "DFP";
    case kPartnerUfp:          return "UFP";
    case kPartnerPoweredCable: return "CABLE";
    case kPartnerCableUfp:     return "CABLE+UFP";
    case kPartnerDebugAcc:     return "DEBUG";
    case kPartnerAudioAcc:     return "AUDIO";
    default:                   return "NONE";
    }
}

__attribute__((noinline))
void dumpRegs() {
    volatile uint8_t *dwc = nullptr, *qs = nullptr, *g0 = nullptr, *g1 = nullptr;
    IOMemoryMap *mDwc = mapMmio(kDwc3Phys, kDwc3RegsSize, &dwc, true);
    IOMemoryMap *mQs  = mapMmio(kQscratchPagePhys, kQscratchPageSize, &qs, true);
    IOMemoryMap *mG0  = mapMmio(kGccUsb30GdscPhys & ~0xfffULL, 0x1000u, &g0, true);
    IOMemoryMap *mG1  = mapMmio(kGccUsb3PhyGdscPhys & ~0xfffULL, 0x1000u, &g1, true);

    const uint32_t gdsc0 = g0 ? mmioRd32(g0, static_cast<uint32_t>(kGccUsb30GdscPhys & 0xfffu)) : 0u;
    const uint32_t gdsc1 = g1 ? mmioRd32(g1, static_cast<uint32_t>(kGccUsb3PhyGdscPhys & 0xfffu)) : 0u;
    sm8845_usbcon_printf("[usb] gdsc: usb30=0x%08x(on=%u) phy=0x%08x(on=%u)\r\n",
                         gdsc0, (gdsc0 & kGdscPwrOnBit) ? 1u : 0u,
                         gdsc1, (gdsc1 & kGdscPwrOnBit) ? 1u : 0u);

    if (dwc) {
        const uint32_t snps = mmioRd32(dwc, kDwc3Gsnpsid);
        const uint32_t ver  = mmioRd32(dwc, kDwc3Gvernumber);
        const uint32_t gctl = mmioRd32(dwc, kDwc3Gctl);
        const uint32_t gsts = mmioRd32(dwc, kDwc3Gsts);
        const uint32_t gu1  = mmioRd32(dwc, kDwc3Guctl1);
        const uint32_t hwp1 = mmioRd32(dwc, kDwc3Ghwparams1);
        const uint32_t u2   = mmioRd32(dwc, kDwc3Gusb2phycfg0);
        const uint32_t u3   = mmioRd32(dwc, kDwc3Gusb3pipectl0);
        const uint32_t dctl = mmioRd32(dwc, kDwc3Dctl);
        const uint32_t dsts = mmioRd32(dwc, kDwc3Dsts);
        const uint32_t cap  = mmioRd32(dwc, 0x0000u);
        const uint32_t hcs1 = mmioRd32(dwc, 0x0004u);
        sm8845_usbcon_printf("[usb] dwc3: GSNPSID=0x%08x VER=0x%08x GCTL=0x%08x(dir=%u) GSTS=0x%08x\r\n",
                             snps, ver, gctl, (gctl >> 12) & 3u, gsts);
        sm8845_usbcon_printf("[usb] dwc3: GUCTL1=0x%08x GHWPARAMS1=0x%08x U2CFG=0x%08x U3PIPE=0x%08x\r\n",
                             gu1, hwp1, u2, u3);
        sm8845_usbcon_printf("[usb] dwc3: DCTL=0x%08x DSTS=0x%08x xHCI CAPLEN=0x%x HCI=0x%04x HCS1=0x%08x(ports=%u intrs=%u)\r\n",
                             dctl, dsts, cap & 0xffu, cap >> 16, hcs1, hcs1 >> 24, (hcs1 >> 8) & 0x7ffu);
    }
    if (qs) {
        sm8845_usbcon_printf("[usb] qs:   GEN=0x%08x HS=0x%08x SS=0x%08x PWR_IRQ=0x%08x\r\n",
                             mmioRd32(qs, kQsGeneralCfg), mmioRd32(qs, kQsHsPhyCtrl),
                             mmioRd32(qs, kQsSsPhyCtrl), mmioRd32(qs, kQsPwrEvntIrqStat));
    }
    OSSafeReleaseNULL(mDwc); OSSafeReleaseNULL(mQs);
    OSSafeReleaseNULL(mG0);  OSSafeReleaseNULL(mG1);
}

__attribute__((noinline))
void dumpSmmu() {
    volatile uint8_t *smmu = nullptr;
    IOMemoryMap *m = mapMmio(kAppsSmmuPhys, kAppsSmmuSize, &smmu, true);
    if (!m) { sm8845_usbcon_printf("[usb] smmu: map failed\r\n"); return; }
    const uint32_t id0 = mmioRd32(smmu, 0x20u), id1 = mmioRd32(smmu, 0x24u);
    const uint32_t nsmr = id0 & 0xffu, ncb = id1 & 0xffu;
    const uint32_t pg = (id1 >> 31) ? 0x10000u : 0x1000u;
    const uint32_t npg = 1u << (((id1 >> 28) & 7u) + 1u);
    sm8845_usbcon_printf("[usb] smmu: IDR0=0x%08x IDR1=0x%08x nsmr=%u ncb=%u pg=0x%x npg=%u GFSR=0x%x\r\n",
                         id0, id1, nsmr, ncb, pg, npg, mmioRd32(smmu, 0x48u));
    const uint32_t lim = (nsmr < kSmmuMaxSmr) ? nsmr : kSmmuMaxSmr;
    uint32_t matches = 0u;
    for (uint32_t i = 0u; i < lim; ++i) {
        const uint32_t smr = mmioRd32(smmu, 0x800u + i * 4u);
        if (!smrMatchesSid(smr, static_cast<uint16_t>(kUsbSmmuSid))) continue;
        matches++;
        const uint32_t s2cr = mmioRd32(smmu, 0xc00u + i * 4u);
        const uint32_t cb = s2cr & 0xffu;
        uint32_t cbar = 0u, cba2r = 0u, sctlr = 0u, fsr = 0u;
        if (cb < ncb && static_cast<uint64_t>(npg + cb + 1u) * pg <= kAppsSmmuSize) {
            const uint32_t cbOff = (npg + cb) * pg;
            cbar = mmioRd32(smmu, pg + cb * 4u);
            cba2r = mmioRd32(smmu, pg + 0x800u + cb * 4u);
            sctlr = mmioRd32(smmu, cbOff + 0x00u);
            fsr = mmioRd32(smmu, cbOff + 0x58u);
        }
        sm8845_usbcon_printf("[usb] smmu: SMR[%u]=0x%08x -> S2CR=0x%08x(type=%u cb=%u res=%u) CBAR=0x%x CBA2R=0x%x SCTLR=0x%x FSR=0x%x\r\n",
                             i, smr, s2cr, (s2cr >> 16) & 3u, cb, isReservedSmmuBankForUsb(cb) ? 1u : 0u,
                             cbar, cba2r, sctlr, fsr);
    }
    if (matches == 0u) sm8845_usbcon_printf("[usb] smmu: no SMR matches SID 0x%x\r\n", kUsbSmmuSid);
    OSSafeReleaseNULL(m);
}

__attribute__((noinline))
void dumpRptr() {
    IOLockLock(gUsb.lock);
    const bool ok = ensureRptrProbedLocked();
    const int32_t apid = gUsb.rptrApid;
    const uint32_t own = gUsb.rptrOwner;
    volatile uint8_t *va = gUsb.rptrObsVa;
    if (!ok || !va) {
        IOLockUnlock(gUsb.lock);
        sm8845_usbcon_printf("[usb] rptr: PPID 0x%x not found (apid=%d)\r\n", kRepeaterPpid, apid);
        return;
    }
    uint8_t rev2 = 0, rev3 = 0, en = 0, fe = 0, fv = 0, t[kRptrTuneCount] = {};
    int rc = obsRead8(va, kRptrRegRev2, &rev2) | obsRead8(va, kRptrRegRev3, &rev3) |
             obsRead8(va, kRptrRegEnCtl1, &en) | obsRead8(va, kRptrRegForceEn5, &fe) |
             obsRead8(va, kRptrRegForceVal5, &fv);
    for (size_t i = 0; i < kRptrTuneCount; ++i) rc |= obsRead8(va, kRptrDeviceTune[i].reg, &t[i]);
    IOLockUnlock(gUsb.lock);
    sm8845_usbcon_printf("[usb] rptr: ppid=0x%x apid=%d own=0x%x rc=%d rev=%02x.%02x en=0x%02x fclk=%02x/%02x 51=%02x 52=%02x 53=%02x 54=%02x 55=%02x 57=%02x\r\n",
                         kRepeaterPpid, apid, own, rc, rev3, rev2, en, fe, fv, t[0], t[1], t[2], t[3], t[4], t[5]);
}

__attribute__((noinline))
void dumpPhy() {
    volatile uint8_t *hs = nullptr, *ss = nullptr, *g0 = nullptr, *g1 = nullptr;
    IOMemoryMap *mG0 = mapMmio(kGccUsb30GdscPhys & ~0xfffULL, 0x1000u, &g0, true);
    IOMemoryMap *mG1 = mapMmio(kGccUsb3PhyGdscPhys & ~0xfffULL, 0x1000u, &g1, true);
    const uint32_t gdsc0 = g0 ? mmioRd32(g0, static_cast<uint32_t>(kGccUsb30GdscPhys & 0xfffu)) : 0u;
    const uint32_t gdsc1 = g1 ? mmioRd32(g1, static_cast<uint32_t>(kGccUsb3PhyGdscPhys & 0xfffu)) : 0u;
    OSSafeReleaseNULL(mG0); OSSafeReleaseNULL(mG1);

    if (gdsc0 & kGdscPwrOnBit) {
        IOMemoryMap *mHs = mapMmio(kHsPhyPhys, 0x1000u, &hs, true);
        if (hs) sm8845_usbcon_printf("[usb] hsphy: XCFGI_199_192(0x1bc)=0x%08x\r\n", mmioRd32(hs, kM31Xcfgi199_192));
        OSSafeReleaseNULL(mHs);
    } else {
        sm8845_usbcon_printf("[usb] hsphy: skipped (usb30 GDSC OFF)\r\n");
    }
    if (gdsc1 & kGdscPwrOnBit) {
        IOMemoryMap *mSs = mapMmio(kSsPhyPhys, kSsPhySize, &ss, true);
        if (ss) {
            sm8845_usbcon_printf("[usb] ssphy: MODE=0x%x RST=0x%x PD=0x%x TYPEC=0x%x OVRD=0x%x PCS_RST=0x%x PCS_ST=0x%x PCS_PD=0x%x PCS_START=0x%x\r\n",
                                 mmioRd32(ss, kQmpComPhyModeCtrl), mmioRd32(ss, kQmpComSwReset),
                                 mmioRd32(ss, kQmpComPwrDownCtrl), mmioRd32(ss, kQmpComTypecCtrl),
                                 mmioRd32(ss, kQmpComResetOvrd), mmioRd32(ss, kQmpPcsSwReset),
                                 mmioRd32(ss, kQmpPcsStatus), mmioRd32(ss, kQmpPcsPwrDownCtrl),
                                 mmioRd32(ss, kQmpPcsStartCtrl));
        }
        OSSafeReleaseNULL(mSs);
    } else {
        sm8845_usbcon_printf("[usb] ssphy: skipped (phy GDSC OFF)\r\n");
    }
}

__attribute__((noinline))
void dumpStatus() {
    IOLockLock(gUsb.lock);
    const UcsiSm sm = gUsb.ucsi;
    const UcsiReadReply lr = gUsb.lastRead;
    const bool hasLr = gUsb.hasLastRead;
    const AltmodeEvent ae = gUsb.lastAlt;
    const AltmodeEvent dpAe = gUsb.lastDpAlt;
    const bool hasAe = gUsb.hasLastAlt;
    const bool hasDpAe = gUsb.hasLastDpAlt;
    const uint32_t rx = gUsb.ucsiRxCnt, ntf = gUsb.ucsiNotifyCnt, tx = gUsb.ucsiTxCnt, te = gUsb.ucsiTxErr;
    const uint32_t arx = gUsb.altRxCnt, dprx = gUsb.dpAltRxCnt, aack = gUsb.altAckCnt, adrop = gUsb.altDropCnt;
    const bool aen = gUsb.altEnabled, otg = gUsb.otgEnabled, autoDock = gUsb.autoDockEnabled, sink = gUsb.otgAllowSink;
    const bool otgSs = gUsb.otgEnableSs, vben = gUsb.vbusEnabled;
    IOLockUnlock(gUsb.lock);

    sm8845_usbcon_printf("[usb] status: glinkUp=%u host=%u otg=%u(auto=%u sink=%u ss=%u) vbus=%u(on=%u) ucsi(st=%u ver=0x%04x buf=%u cci=0x%08x rx=%u ntf=%u tx=%u/%u err=%u gen=%u chg=%u)\r\n",
                         __atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE),
                         __atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE),
                         otg ? 1u : 0u, autoDock ? 1u : 0u, sink ? 1u : 0u, otgSs ? 1u : 0u,
                         vben ? 1u : 0u, __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE),
                         static_cast<unsigned>(sm.state), sm.version, sm.bufBytes, sm.cci,
                         rx, ntf, tx, te, sm.errors, sm.generation, sm.changes);
    if (sm.statusValid) {
        sm8845_usbcon_printf("[usb] conn:   present=%u partner=%s src=%u opmode=%u usb=%u alt=%u rdo=0x%08x ownBus=%u cap(ports=%u pd=0x%04x tc=0x%04x)\r\n",
                             sm.conn.connected ? 1u : 0u, partnerName(sm.conn.partnerType),
                             sm.conn.powerSource ? 1u : 0u, sm.conn.opMode,
                             sm.conn.partnerUsb ? 1u : 0u, sm.conn.partnerAltMode ? 1u : 0u,
                             sm.conn.rdo,
                             isOwnBus(sm.statusValid, sm.conn.connected, sm.conn.powerSource) ? 1u : 0u,
                             sm.capNumConnectors, sm.bcdUsbPd, sm.bcdTypeC);
    }
    if (hasLr) {
        sm8845_usbcon_printf("[usb] ucsi-r: valid=%u ver=0x%04x buf=%u cci=0x%08x rc=%u in=[%08x %08x %08x %08x]\r\n",
                             lr.valid ? 1u : 0u, lr.version, lr.bufBytes, lr.cci, lr.retCode,
                             lr.msgIn[0], lr.msgIn[1], lr.msgIn[2], lr.msgIn[3]);
    }
    sm8845_usbcon_printf("[usb] alt:    en=%u rx=%u(dp=%u) ack=%u drop=%u", aen ? 1u : 0u, arx, dprx, aack, adrop);
    if (hasAe) {
        sm8845_usbcon_printf(" usb(svid=0x%04x o=%s mux=%u)", ae.svid, orientName(ae.orientation), ae.mux);
    }
    if (hasDpAe) {
        sm8845_usbcon_printf(" dp(o=%s mux=%u pin=%u m=%u hpd=%u irq=%u)",
                             orientName(dpAe.orientation), dpAe.mux, dpAe.pin,
                             static_cast<unsigned>(dpAe.mode), dpAe.hpdHigh ? 1u : 0u, dpAe.hpdIrq ? 1u : 0u);
    }
    sm8845_usbcon_printf("\r\n");
}

void queueCmd(uint32_t bits);

void onPmicState(void *, int up) {
    __atomic_store_n(&gUsb.glinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[usb] pmic-glink state=%s\r\n", up ? "UP" : "DOWN");
    if (up && gUsb.lock && gUsb.autoDockEnabled) {
        IOLockLock(gUsb.lock);
        const bool needUcsi = (gUsb.ucsi.state == kUcsiIdle || gUsb.ucsi.state == kUcsiFailed);
        const bool needAlt  = !gUsb.altEnabled;
        IOLockUnlock(gUsb.lock);
        const uint32_t bits = (needUcsi ? kCmdUcsiInit : 0u) | (needAlt ? kCmdAltEn : 0u);
        if (bits) queueCmd(bits);
    }
}

void onUcsiRx(void *, const uint8_t *data, uint32_t len) {
    if (!gUsb.lock || len < kPmicGlinkHdrBytes) return;
    const uint32_t op = getLe32(data + 8);
    bool needTick = false;
    bool wakeOtg  = false;

    IOLockLock(gUsb.lock);
    gUsb.ucsiRxCnt++;
    if (op == kUcsiOpNotify) {
        uint32_t cci = 0u;
        if (parseUcsiNotify(data, len, &cci)) { gUsb.ucsiNotifyCnt++; gUsb.ucsiLastNotifyCci = cci; }
    } else if (op == kUcsiOpWrite) {
        uint32_t rc = 0u;
        if (parseUcsiWriteAck(data, len, &rc)) gUsb.ucsiLastWriteRc = rc;
    } else if (op == kUcsiOpRead) {
        UcsiReadReply rep = {};
        if (parseUcsiReadReply(data, len, &rep)) { gUsb.lastRead = rep; gUsb.hasLastRead = true; }
    }
    if (gUsb.ucsi.state != kUcsiIdle && gUsb.ucsi.state != kUcsiFailed) {
        const uint32_t prevRaw = gUsb.ucsi.conn.rawStatus;
        const bool prevValid   = gUsb.ucsi.statusValid;
        const uint32_t outLen  = ucsiReceive(&gUsb.ucsi, data, len, gUsb.txBuf);
        if (outLen) sendUcsiPacket(outLen);
        needTick = gUsb.ucsi.polling;
        if (gUsb.ucsi.statusValid && (!prevValid || gUsb.ucsi.conn.rawStatus != prevRaw)) {
            sm8845_usbcon_printf("[usb] conn-chg: gen=%u present=%u partner=%s src=%u opmode=%u raw=0x%08x\r\n",
                                 gUsb.ucsi.generation, gUsb.ucsi.conn.connected ? 1u : 0u,
                                 partnerName(gUsb.ucsi.conn.partnerType),
                                 gUsb.ucsi.conn.powerSource ? 1u : 0u,
                                 gUsb.ucsi.conn.opMode, gUsb.ucsi.conn.rawStatus);
            if (gUsb.autoDockEnabled || gUsb.otgEnabled || __atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE)) {
                wakeOtg = true;
            }
        }
    }
    IOLockUnlock(gUsb.lock);
    if (needTick) armCallMs(gUsb.tickCall, 20u);
    if (wakeOtg)  armCallMs(gUsb.otgCall, 100u);
}

void onAltmodeRx(void *, const uint8_t *data, uint32_t len) {
    if (!gUsb.lock || len < kPmicGlinkHdrBytes) return;
    const uint32_t op = getLe32(data + 8);
    bool dispatchDp = false;
    AltmodeEvent dpEv = {};
    IOLockLock(gUsb.lock);
    gUsb.altRxCnt++;
    if ((op & 0xffu) == kAltmodeOpNotify) {
        AltmodeEvent ev = {};
        if (parseAltmodeNotify(data, len, &ev)) {
            if (ev.svid == kSvidDisplayPort) {
                gUsb.lastDpAlt    = ev;
                gUsb.hasLastDpAlt = true;
                gUsb.dpAltRxCnt++;
                dispatchDp = true;
                dpEv = ev;
            } else {
                gUsb.lastAlt    = ev;
                gUsb.hasLastAlt = true;
            }
            const uint32_t ackLen = buildAltmodePanAck(gUsb.altTxBuf, ev.portIndex);
            if (opd2515_pmic_glink_send(gUsb.altTxBuf, ackLen) == 0) gUsb.altAckCnt++;
        } else {
            gUsb.altDropCnt++;
        }
    } else if ((op & 0xffu) != kAltmodeOpCmd) {
        gUsb.altDropCnt++;
    }
    IOLockUnlock(gUsb.lock);
    if (dispatchDp) {
        sm8845_usbcon_printf("[usb] alt-dp: port=%u orient=%s mux=%u pin=%u mode=%u hpd=%u irq=%u\r\n",
                             dpEv.portIndex, orientName(dpEv.orientation), dpEv.mux, dpEv.pin,
                             static_cast<unsigned>(dpEv.mode), dpEv.hpdHigh ? 1u : 0u, dpEv.hpdIrq ? 1u : 0u);
        opd2515_dp_on_altmode(dpEv.portIndex, static_cast<uint8_t>(dpEv.orientation),
                              dpEv.mux, dpEv.pin, static_cast<uint8_t>(dpEv.mode),
                              dpEv.hpdHigh ? 1 : 0, dpEv.hpdIrq ? 1 : 0);
        if (gUsb.autoDockEnabled || gUsb.otgEnabled || __atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE)) {
            armCallMs(gUsb.otgCall, 100u);
        }
    }
}

void onTick(thread_call_param_t, thread_call_param_t) {
    if (!gUsb.lock) return;
    bool needTick = false;
    IOLockLock(gUsb.lock);
    const uint32_t outLen = ucsiTick(&gUsb.ucsi, gUsb.txBuf);
    if (outLen) sendUcsiPacket(outLen);
    needTick = gUsb.ucsi.polling;
    IOLockUnlock(gUsb.lock);
    if (needTick) armCallMs(gUsb.tickCall, 20u);
}

void onReturn(thread_call_param_t, thread_call_param_t) {
    leaveHostInternal("timeout");
}

void onDevon(thread_call_param_t, thread_call_param_t) {
    if (!__atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gUsb.hostBusy, __ATOMIC_ACQUIRE)) return;
    opd2515_xhci_devon();
    const uint64_t age = nowMs() - gUsb.hostEnterMs;
    armCallMs(gUsb.devonCall, (age < 10000ULL) ? 200u : 2000u);
}

bool isUsbconCableLive(const Opd2515BatteryTelemetry &tel) {
    const bool boostOn = __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) != 0u;
    return isUsbconCableLiveDecided(
        sm8845_usbcon_is_configured() != 0,
        tel.up != 0u, tel.usbOnline != 0u, boostOn, tel.vbusMv,
        gUsb.ucsi.statusValid, gUsb.ucsi.conn.connected, gUsb.ucsi.conn.partnerType);
}

bool isPeripheralActiveLocked(const Opd2515BatteryTelemetry &tel, bool inHost) {
    if (inHost || __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) != 0u) return true;
    const bool partnerDfp = gUsb.ucsi.statusValid && gUsb.ucsi.conn.connected &&
                            (gUsb.ucsi.conn.partnerType == kPartnerDfp);
    if (gUsb.ucsi.statusValid && gUsb.ucsi.conn.connected && !partnerDfp) return true;
    if (gUsb.cidValid && gUsb.cidVal == 1 && tel.usbOnline == 0u && !partnerDfp) return true;
    return false;
}

void queueCmd(uint32_t bits);
int setOtgModeInternal(int mode, const char *reason);

void onOtg(thread_call_param_t, thread_call_param_t) {
    if (!gUsb.lock) return;
    if (__atomic_load_n(&gUsb.hostBusy, __ATOMIC_ACQUIRE) != 0u) {
        armCallMs(gUsb.otgCall, 250u);
        return;
    }
    Opd2515BatteryTelemetry tel = {};
    opd2515_battery_get_telemetry(&tel);
    const bool cableLive = isUsbconCableLive(tel);
    const bool dpActive  = (opd2515_dp_is_active() != 0);
    const uint64_t now = nowMs();

    IOLockLock(gUsb.lock);
    const bool otgOn    = gUsb.otgEnabled;
    const bool autoDock = gUsb.autoDockEnabled;
    const bool inHost   = __atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE) != 0u;
    if (!otgOn && !autoDock && !inHost) { IOLockUnlock(gUsb.lock); return; }

    bool idleExpired = false;
    uint32_t idleTimeoutS = gUsb.otgIdleTimeoutSec;
    if (otgOn) {
        const bool periphActive = isPeripheralActiveLocked(tel, inHost);
        if (periphActive) {
            gUsb.otgIdleStartMs = now;
        } else if (gUsb.otgIdleManaged) {
            uint32_t rem = 0u;
            idleExpired = shouldOtgIdleAutoOff(true, false, gUsb.otgIdleStartMs, now, idleTimeoutS, &rem);
        }
    }

    const bool open = otgOn
        ? (!cableLive && !idleExpired &&
           hostGateOpen(gUsb.ucsi.statusValid, gUsb.ucsi.conn.connected,
                        gUsb.ucsi.conn.partnerType, gUsb.ucsi.conn.powerSource,
                        gUsb.otgAllowSink))
        : autoPoweredDockHostOpen(autoDock, gUsb.ucsi.statusValid, gUsb.ucsi.conn.connected,
                                  gUsb.ucsi.conn.partnerType, gUsb.ucsi.conn.powerSource,
                                  cableLive, dpActive);
    const bool useSs = otgOn ? gUsb.otgEnableSs : true;
    const int act = idleExpired ? 0 :
                    hostGateStep(&gUsb.gate, open, gUsb.ucsi.conn.connected,
                                 gUsb.ucsi.generation, inHost, now, 1000u);
    const bool keepPolling = otgOn || inHost || open || (act > 0);
    IOLockUnlock(gUsb.lock);

    if (idleExpired) {
        sm8845_usbcon_printf("[usb] otg: idle auto-off after %us (no peripheral)\r\n", idleTimeoutS);
        (void)setOtgModeInternal(kUsbOtgModeOff, "idle-timeout");
        return;
    }
    if (act > 0) (void)enterHostInternal(0u, useSs, true);
    else if (act < 0 && gUsb.hostByOtg) leaveHostInternal("cable");
    if (keepPolling) armCallMs(gUsb.otgCall, 250u);
}

int vbusSendGet(uint32_t prop) {
    uint8_t pkt[kBattmgrSoccpPktBytes];
    return opd2515_pmic_glink_send(pkt, buildBattmgrSoccpGet(pkt, prop));
}

int vbusSendSet(uint32_t prop, int32_t val) {
    uint8_t pkt[kBattmgrSoccpPktBytes];
    return opd2515_pmic_glink_send(pkt, buildBattmgrSoccpSet(pkt, prop, val));
}

uint32_t vbusBuildInputLocked(uint64_t now, const Opd2515BatteryTelemetry &tel,
                              bool haveOemTemp, int32_t oemCentiC, OtgVbusInput *in) {
    memset(in, 0, sizeof(*in));
    in->enabled          = gUsb.vbusEnabled;
    in->glinkUp          = __atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE) != 0u;
    in->haveTel          = (tel.up != 0u && (tel.valid != 0u || tel.vbatMv > 0));
    in->haveTemp         = haveOemTemp || (tel.tempValid != 0u);
    in->haveCid          = gUsb.cidValid;
    in->cidPresent       = gUsb.cidValid && (gUsb.cidVal == 1);
    in->usbOnline        = (tel.usbOnline != 0u);
    in->sourcing         = gUsb.vbusSourcing;
    in->partnerDfp       = gUsb.ucsi.statusValid && gUsb.ucsi.conn.connected &&
                           (gUsb.ucsi.conn.partnerType == kPartnerDfp);
    in->usbconConfigured = isUsbconCableLive(tel);
    in->refused          = gUsb.vbusRefused;
    in->overCurrentTripped = gUsb.vbusOcTripped;
    in->vbatMv           = tel.vbatMv;
    in->socPct           = tel.socPct;
    const int32_t cc     = haveOemTemp ? oemCentiC : tel.batCentiC;
    in->degC             = cc / 100;
    in->batDischgMa      = (tel.ibatMa < 0) ? -tel.ibatMa : 0;
    uint64_t ms          = gUsb.vbusOnMsAccum;
    if (__atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) && now > gUsb.vbusOnStartMs) {
        ms += (now - gUsb.vbusOnStartMs);
    }
    in->onSec            = static_cast<uint32_t>(ms / 1000ULL);
    in->limitSec         = gUsb.vbusLimitSec;
    return evaluateOtgVbus(*in);
}

__attribute__((noinline))
void dumpVbusStatus() {
    if (__atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE)) {
        (void)vbusSendGet(kSoccpPropOtgApEnable);
        (void)vbusSendGet(kSoccpPropOtgSwitch);
        (void)vbusSendGet(kSoccpPropCidStatus);
        (void)vbusSendGet(kSoccpPropTypecMode);
        IOSleep(60);
    }
    Opd2515BatteryTelemetry tel = {};
    opd2515_battery_get_telemetry(&tel);
    int32_t oemCc = 0;
    const bool haveOem = (opd2515_battery_get_soccp_temp(&oemCc) == 0);
    const uint64_t now = nowMs();

    OtgVbusInput in = {};
    IOLockLock(gUsb.lock);
    const uint32_t deny = vbusBuildInputLocked(now, tel, haveOem, oemCc, &in);
    const bool apV = gUsb.apEnValid, swV = gUsb.swValid, cidV = gUsb.cidValid, tcV = gUsb.tcModeValid;
    const int32_t ap = gUsb.apEnVal, sw = gUsb.swVal, cid = gUsb.cidVal, tc = gUsb.tcModeVal;
    const bool wantSw = gUsb.vbusWantSw, apSent = gUsb.vbusApSent;
    const uint32_t ma = gUsb.vbusMa, nmask = gUsb.vbusNotifMask, ncnt = gUsb.vbusNotifCnt, nlast = gUsb.vbusLastNotif;
    const uint32_t retries = gUsb.vbusRetries, sp = gUsb.lastSetProp, sc = gUsb.lastSetCnt;
    const int32_t sr = gUsb.lastSetRes;
    IOLockUnlock(gUsb.lock);

    sm8845_usbcon_printf("[usb] vbus: en=%u on=%u src=%u ref=%u deny=0x%x sw=%u apSent=%u ma=%u(eff=%u) t=%u/%us ret=%u\r\n",
                         in.enabled ? 1u : 0u, __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE),
                         in.sourcing ? 1u : 0u, in.refused ? 1u : 0u, deny,
                         wantSw ? 1u : 0u, apSent ? 1u : 0u,
                         ma, clampOtgBoostMa(ma, in.degC), in.onSec, in.limitSec, retries);
    sm8845_usbcon_printf("[usb] vbus: soccp(ap=%d/%u sw=%d/%u cid=%d/%u tc=%d/%u) notif(mask=0x%x cnt=%u last=0x%x) set(p=%u r=%d n=%u)\r\n",
                         ap, apV ? 1u : 0u, sw, swV ? 1u : 0u, cid, cidV ? 1u : 0u, tc, tcV ? 1u : 0u,
                         nmask, ncnt, nlast, sp, sr, sc);
    sm8845_usbcon_printf("[usb] vbus: bat(%dmV %d%% %dC have=%u/%u) usb(on=%u %dmV %dmA) dfp=%u con=%u\r\n",
                         in.vbatMv, in.socPct, in.degC, in.haveTel ? 1u : 0u, in.haveTemp ? 1u : 0u,
                         in.usbOnline ? 1u : 0u, tel.vbusMv, tel.ibusMa,
                         in.partnerDfp ? 1u : 0u, in.usbconConfigured ? 1u : 0u);
}

__attribute__((noinline))
void onVbus(thread_call_param_t, thread_call_param_t) {
    if (!gUsb.lock) return;
    if (!__atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE)) {
        if (gUsb.vbusEnabled) armCallMs(gUsb.vbusCall, kOtgVbusIdlePollMs);
        return;
    }

    const uint64_t now = nowMs();
    bool needAp = false, needSw = false, needCidPoll = false, enabled = false, wasOn = false;
    IOLockLock(gUsb.lock);
    enabled = gUsb.vbusEnabled;
    wasOn   = __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) != 0u;
    if (enabled && !gUsb.vbusApSent) {
        needAp = true;
        needSw = gUsb.vbusWantSw;
        gUsb.vbusApSent = true;
    }
    if (enabled && (!gUsb.cidValid || (now - gUsb.cidRxMs) >= 1000ULL)) {
        needCidPoll = true;
    }
    IOLockUnlock(gUsb.lock);

    if (!enabled) {
        if (wasOn) {
            (void)vbusSendSet(kSoccpPropOtgVbusEnable, 0);
            __atomic_store_n(&gUsb.vbusOn, 0u, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("[usb] vbus: DISABLED (disarmed)\r\n");
        }
        return;
    }

    if (needAp) {
        const int rc = vbusSendSet(kSoccpPropOtgApEnable, 1);
        sm8845_usbcon_printf("[usb] vbus: sent OTG_AP_ENABLE(12)=1 rc=%d\r\n", rc);
    }
    if (needSw) {
        const int rc = vbusSendSet(kSoccpPropOtgSwitch, 1);
        sm8845_usbcon_printf("[usb] vbus: sent OTG_SWITCH(13)=1 rc=%d\r\n", rc);
    }
    if (needCidPoll) {
        (void)vbusSendGet(kSoccpPropCidStatus);
        for (uint32_t i = 0u; i < 6u && !__atomic_load_n(&gUsb.cidValid, __ATOMIC_ACQUIRE); ++i) {
            IOSleep(20);
        }
    }

    Opd2515BatteryTelemetry tel = {};
    opd2515_battery_get_telemetry(&tel);
    int32_t oemCc = 0;
    const bool haveOem = (opd2515_battery_get_soccp_temp(&oemCc) == 0);
    const uint64_t tNow = nowMs();

    OtgVbusInput in = {};
    bool doEnable = false, doDisable = false, doRelease = false, doReleaseSw = false, doRetryAp = false;
    bool shouldLog = false;
    uint32_t effMa = kOtgVbusDefaultMa, deny = 0u, nmask = 0u;
    uint32_t nextMs = kOtgVbusIdlePollMs;

    IOLockLock(gUsb.lock);
    if (!gUsb.vbusEnabled) { IOLockUnlock(gUsb.lock); return; }
    wasOn = __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) != 0u;
    if (wasOn) {
        const int32_t cc = haveOem ? oemCc : tel.batCentiC;
        const int32_t dischgMa = (tel.ibatMa < 0) ? -tel.ibatMa : 0;
        const uint32_t curEffMa = clampOtgBoostMa(gUsb.vbusMa, cc / 100);
        (void)updateOtgOverCurrentLatch(
            &gUsb.vbusOcConsec, &gUsb.vbusOcTripped,
            isOtgOutputOrBatteryUnsafe(tel.ibusMa, curEffMa, dischgMa, cc / 100, tel.socPct));
    }
    deny  = vbusBuildInputLocked(tNow, tel, haveOem, oemCc, &in);
    effMa = clampOtgBoostMa(gUsb.vbusMa, in.degC);
    nmask = gUsb.vbusNotifMask;

    if (deny == kDenyNone) {
        if (!wasOn) {
            doEnable = true;
            gUsb.vbusOnStartMs = tNow;
            gUsb.vbusReleased  = false;
            __atomic_store_n(&gUsb.vbusOn, 1u, __ATOMIC_RELEASE);
            nextMs = 1000u; // re-check bus mV/mA 1 s after enabling boost
        } else {
            nextMs = kOtgVbusCidPollMs;
        }
    } else {
        if (wasOn) {
            doDisable = true;
            if (tNow > gUsb.vbusOnStartMs) gUsb.vbusOnMsAccum += (tNow - gUsb.vbusOnStartMs);
            __atomic_store_n(&gUsb.vbusOn, 0u, __ATOMIC_RELEASE);
        }
        if (!in.haveCid) {
            nextMs = 200u;
        } else if (!in.cidPresent) {
            // Keep vbusSourcing alive briefly after 0x50 in case SOCCP CID lags OTG_ENABLE.
            const bool pastGrace = !gUsb.vbusSourcing || (tNow - gUsb.vbusSourcingMs) >= 2000ULL;
            if (pastGrace) {
                gUsb.vbusSourcing  = false;
                gUsb.vbusRefused   = false;
                gUsb.vbusOcConsec  = 0u;
                gUsb.vbusOcTripped = false;
                gUsb.vbusOnMsAccum = 0ULL;
                gUsb.vbusRetries   = 0u;
                if (!gUsb.vbusReleased) {
                    doRelease         = true;
                    doReleaseSw       = !gUsb.vbusWantSw;
                    gUsb.vbusReleased = true;
                }
            } else {
                nextMs = 200u;
            }
        } else if (in.cidPresent && !in.usbOnline) {
            if (!in.sourcing && gUsb.vbusRetries < kOtgVbusMaxApRetries &&
                (gUsb.vbusLastRetryMs == 0ULL || (tNow - gUsb.vbusLastRetryMs) >= kOtgVbusApRetryMs)) {
                doRetryAp            = true;
                gUsb.vbusRetries++;
                gUsb.vbusLastRetryMs = tNow;
                nextMs               = kOtgVbusApRetryMs;
            } else {
                nextMs = kOtgVbusCidPollMs;
            }
        }
    }

    const uint32_t key = (__atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) << 31) |
                         ((nmask & 0x7u) << 28) | (deny & 0xffffu);
    if (!gUsb.vbusHasLogged || key != gUsb.vbusLastLogKey) {
        gUsb.vbusHasLogged  = true;
        gUsb.vbusLastLogKey = key;
        gUsb.vbusLastDeny   = deny;
        shouldLog           = true;
    }
    IOLockUnlock(gUsb.lock);

    if (doEnable) {
        const int rcMa = vbusSendSet(kSoccpPropOtgBoostMa, static_cast<int32_t>(effMa));
        const int rcEn = vbusSendSet(kSoccpPropOtgVbusEnable, 1);
        if (rcMa != 0 || rcEn != 0) {
            __atomic_store_n(&gUsb.vbusOn, 0u, __ATOMIC_RELEASE);
            (void)vbusSendSet(kSoccpPropOtgVbusEnable, 0);
        } else {
            opd2515_battery_refresh_now();
        }
        sm8845_usbcon_printf("[usb] vbus: ENABLED ma=%u rc(ma=%d en=%d) bat=%dmV/%d%%/%dC\r\n",
                             effMa, rcMa, rcEn, in.vbatMv, in.socPct, in.degC);
    } else if (doDisable) {
        const int rc = vbusSendSet(kSoccpPropOtgVbusEnable, 0);
        sm8845_usbcon_printf("[usb] vbus: DISABLED deny=0x%x rc=%d t=%u/%us bus=%dmV/%dmA batMa=%d\r\n",
                             deny, rc, in.onSec, in.limitSec, tel.vbusMv, tel.ibusMa, tel.ibatMa);
    }
    if (doRelease) {
        (void)vbusSendSet(kSoccpPropOtgVbusEnable, 0);
        if (doReleaseSw) (void)vbusSendSet(kSoccpPropOtgSwitch, 0);
        sm8845_usbcon_printf("[usb] vbus: released (no CID cable, sw=%u)\r\n", doReleaseSw ? 1u : 0u);
    }
    if (doRetryAp) {
        const int rc = vbusSendSet(kSoccpPropOtgApEnable, 1);
        sm8845_usbcon_printf("[usb] vbus: retry OTG_AP_ENABLE(12)=1 #%u rc=%d\r\n", gUsb.vbusRetries, rc);
    }
    if (shouldLog && !doEnable && !doDisable) {
        sm8845_usbcon_printf("[usb] vbus: on=%u cid=%u/%u usb=%u src=%u n=0x%x deny=0x%x %dmV %d%% %dC %u/%us bus=%dmV/%dmA\r\n",
                             __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE),
                             in.cidPresent ? 1u : 0u, in.haveCid ? 1u : 0u,
                             in.usbOnline ? 1u : 0u, in.sourcing ? 1u : 0u, nmask, deny,
                             in.vbatMv, in.socPct, in.degC, in.onSec, in.limitSec, tel.vbusMv, tel.ibusMa);
    }

    if (gUsb.vbusEnabled) armCallMs(gUsb.vbusCall, nextMs);
}

void onWork(thread_call_param_t, thread_call_param_t) {
    for (;;) {
        const uint32_t mask = __atomic_exchange_n(&gUsb.pendingCmd, 0u, __ATOMIC_ACQ_REL);
        if (mask == 0u) break;
        if (mask & kCmdRegs) dumpRegs();
        if (mask & kCmdSmmu) dumpSmmu();
        if (mask & kCmdRptr) dumpRptr();
        if (mask & kCmdPhy)  dumpPhy();
        if (mask & kCmdUcsiRead) {
            IOLockLock(gUsb.lock);
            sendUcsiPacket(buildUcsiReadReq(gUsb.txBuf));
            IOLockUnlock(gUsb.lock);
            sm8845_usbcon_printf("[usb] ucsi: sent RO READ_REQ (12 B)\r\n");
        }
        if (mask & kCmdUcsiInit) {
            IOLockLock(gUsb.lock);
            sendUcsiPacket(ucsiStart(&gUsb.ucsi, gUsb.txBuf));
            const bool tick = gUsb.ucsi.polling;
            IOLockUnlock(gUsb.lock);
            if (tick) armCallMs(gUsb.tickCall, 20u);
            sm8845_usbcon_printf("[usb] ucsi: started OPM state machine (READ_REQ 12 B)\r\n");
        }
        if (mask & kCmdAltEn) {
            IOLockLock(gUsb.lock);
            const int rc = opd2515_pmic_glink_send(gUsb.altTxBuf, buildAltmodePanEn(gUsb.altTxBuf));
            if (rc == 0) gUsb.altEnabled = true;
            IOLockUnlock(gUsb.lock);
            sm8845_usbcon_printf("[usb] alt:  sent PAN_EN (24 B) rc=%d\r\n", rc);
        }
        if (mask & kCmdHostEnter) {
            const uint32_t sec = __atomic_load_n(&gUsb.reqReturnSec, __ATOMIC_ACQUIRE);
            const bool ss = __atomic_load_n(&gUsb.reqEnableSs, __ATOMIC_ACQUIRE) != 0u;
            (void)enterHostInternal(sec, ss, false);
        }
        if (mask & kCmdHostLeave)  leaveHostInternal("cmd");
        if (mask & kCmdVbusDisarm) {
            IOLockLock(gUsb.lock);
            const bool stillOff = !gUsb.vbusEnabled;
            IOLockUnlock(gUsb.lock);
            if (stillOff) {
                if (__atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE)) {
                    (void)vbusSendSet(kSoccpPropOtgVbusEnable, 0);
                    (void)vbusSendSet(kSoccpPropOtgSwitch, 0);
                }
                __atomic_store_n(&gUsb.vbusOn, 0u, __ATOMIC_RELEASE);
            }
        }
        if (mask & kCmdHostStatus) opd2515_xhci_dump_status();
        if (mask & kCmdVbusStatus) dumpVbusStatus();
        if (mask & (kCmdStatus | kCmdAltStatus)) dumpStatus();
    }
}

void queueCmd(uint32_t bits) {
    __atomic_fetch_or(&gUsb.pendingCmd, bits, __ATOMIC_ACQ_REL);
    if (gUsb.workCall) thread_call_enter(gUsb.workCall);
}

__attribute__((noinline))
int setOtgModeInternal(int mode, const char *reason) {
    if (!gUsb.inited || !gUsb.lock) return -1;
    if (mode < kUsbOtgModeOff || mode > kUsbOtgModeUsb3) return -1;
    if (mode == kUsbOtgModeOff) {
        IOLockLock(gUsb.lock);
        const bool byOtg = gUsb.hostByOtg;
        gUsb.otgEnabled     = false;
        gUsb.otgIdleManaged = false;
        gUsb.vbusEnabled    = false;
        gUsb.vbusApSent     = false;
        gUsb.vbusWantSw     = false;
        gUsb.vbusSourcing   = false;
        gUsb.vbusRefused    = false;
        gUsb.vbusOcConsec   = 0u;
        gUsb.vbusOcTripped  = false;
        gUsb.vbusOnMsAccum  = 0ULL;
        gUsb.vbusHasLogged  = false;
        IOLockUnlock(gUsb.lock);
        if (gUsb.otgCall)  thread_call_cancel(gUsb.otgCall);
        if (gUsb.vbusCall) thread_call_cancel(gUsb.vbusCall);
        queueCmd(kCmdVbusDisarm | (byOtg ? kCmdHostLeave : 0u));
        sm8845_usbcon_printf("[usb] otg: mode=0 (%s)\r\n", reason ? reason : "-");
        return 0;
    }

    const uint64_t now = nowMs();
    IOLockLock(gUsb.lock);
    const bool wasArmed = gUsb.otgEnabled && gUsb.vbusEnabled && gUsb.vbusWantSw;
    gUsb.otgEnabled     = true;
    gUsb.otgAllowSink   = true;
    gUsb.otgEnableSs    = (mode == kUsbOtgModeUsb3);
    gUsb.otgIdleManaged = true;
    gUsb.otgIdleStartMs = now;
    gUsb.vbusEnabled    = true;
    gUsb.vbusWantSw     = true;
    gUsb.vbusRefused    = false;
    gUsb.vbusOcConsec   = 0u;
    gUsb.vbusOcTripped  = false;
    gUsb.vbusHasLogged  = false;
    gUsb.vbusRetries    = 0u;
    if (!wasArmed) gUsb.vbusApSent = false;
    const bool needUcsi = (gUsb.ucsi.state == kUcsiIdle || gUsb.ucsi.state == kUcsiFailed);
    const bool needAlt  = !gUsb.altEnabled;
    const uint32_t ma   = gUsb.vbusMa;
    const uint32_t idle = gUsb.otgIdleTimeoutSec;
    IOLockUnlock(gUsb.lock);

    const uint32_t initBits = (needUcsi ? kCmdUcsiInit : 0u) | (needAlt ? kCmdAltEn : 0u);
    if (initBits) queueCmd(initBits);
    armCallMs(gUsb.otgCall, 250u);
    armCallMs(gUsb.vbusCall, 100u);
    sm8845_usbcon_printf("[usb] otg: mode=%d (ss=%u ma=%u idle=%us %s)\r\n",
                         mode, (mode == kUsbOtgModeUsb3) ? 1u : 0u, ma, idle, reason ? reason : "-");
    return 0;
}

static inline uint32_t parseU32(const char *s, const char **endOut) {
    uint32_t v = 0u;
    while (s && *s >= '0' && *s <= '9') {
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    if (endOut) *endOut = s;
    return v;
}

int cmdUsb(const char *line) {
    if (!line || strncmp(line, "usb", 3) != 0) return 0;
    const char *arg = line + 3;
    if (*arg != '\0' && *arg != ' ') return 0;
    while (*arg == ' ') ++arg;

    if (*arg == '\0' || strcmp(arg, "status") == 0) queueCmd(kCmdStatus);
    else if (strcmp(arg, "regs") == 0) queueCmd(kCmdRegs);
    else if (strcmp(arg, "smmu") == 0) queueCmd(kCmdSmmu);
    else if (strcmp(arg, "rptr") == 0) queueCmd(kCmdRptr);
    else if (strcmp(arg, "phy") == 0) queueCmd(kCmdPhy);
    else if (strcmp(arg, "ucsi") == 0 || strcmp(arg, "ucsi read") == 0) queueCmd(kCmdUcsiRead);
    else if (strcmp(arg, "ucsi init") == 0) queueCmd(kCmdUcsiInit);
    else if (strcmp(arg, "altmode") == 0) queueCmd(kCmdAltStatus);
    else if (strcmp(arg, "altmode en") == 0) queueCmd(kCmdAltEn);
    else if (strcmp(arg, "all") == 0) queueCmd(kCmdStatus | kCmdRegs | kCmdSmmu | kCmdRptr | kCmdPhy | kCmdUcsiRead);
    else if (strncmp(arg, "host enter", 10) == 0) {
        const char *p = arg + 10;
        while (*p == ' ') ++p;
        uint32_t sec = 30u;
        uint32_t ss = 0u;
        if (*p >= '0' && *p <= '9') {
            const char *end = nullptr;
            sec = parseU32(p, &end);
            p = end ? end : p;
            while (*p == ' ') ++p;
            if (*p == '1' || strncmp(p, "ss", 2) == 0) ss = 1u;
        }
        __atomic_store_n(&gUsb.reqReturnSec, sec, __ATOMIC_RELEASE);
        __atomic_store_n(&gUsb.reqEnableSs, ss, __ATOMIC_RELEASE);
        queueCmd(kCmdHostEnter);
    } else if (strcmp(arg, "host leave") == 0) queueCmd(kCmdHostLeave);
    else if (strcmp(arg, "host status") == 0 || strcmp(arg, "host") == 0) queueCmd(kCmdHostStatus);
    else if (strcmp(arg, "otg on") == 0) {
        IOLockLock(gUsb.lock);
        gUsb.otgEnabled = true;
        const bool needUcsi = (gUsb.ucsi.state == kUcsiIdle || gUsb.ucsi.state == kUcsiFailed);
        const bool needAlt  = !gUsb.altEnabled;
        IOLockUnlock(gUsb.lock);
        if (needUcsi) queueCmd(kCmdUcsiInit);
        if (needAlt)  queueCmd(kCmdAltEn);
        armCallMs(gUsb.otgCall, 250u);
        sm8845_usbcon_printf("[usb] otg: ON (sink=%u)\r\n", gUsb.otgAllowSink ? 1u : 0u);
    } else if (strcmp(arg, "otg off") == 0) {
        IOLockLock(gUsb.lock);
        gUsb.otgEnabled = false;
        const bool byOtg = gUsb.hostByOtg;
        IOLockUnlock(gUsb.lock);
        if (gUsb.otgCall) thread_call_cancel(gUsb.otgCall);
        if (byOtg) queueCmd(kCmdHostLeave);
        sm8845_usbcon_printf("[usb] otg: OFF\r\n");
    } else if (strcmp(arg, "otg user off") == 0) {
        (void)setOtgModeInternal(kUsbOtgModeOff, "cli");
    } else if (strcmp(arg, "otg user on") == 0 || strcmp(arg, "otg user usb2") == 0) {
        (void)setOtgModeInternal(kUsbOtgModeUsb2, "cli");
    } else if (strcmp(arg, "otg user usb3") == 0 || strcmp(arg, "otg user ss") == 0) {
        (void)setOtgModeInternal(kUsbOtgModeUsb3, "cli");
    } else if (strncmp(arg, "otg idle ", 9) == 0) {
        const uint32_t sec = clampOtgIdleTimeoutSec(parseU32(arg + 9, nullptr));
        IOLockLock(gUsb.lock);
        gUsb.otgIdleTimeoutSec = sec;
        gUsb.otgIdleStartMs    = nowMs();
        IOLockUnlock(gUsb.lock);
        sm8845_usbcon_printf("[usb] otg: idle_timeout=%us (0=disabled)\r\n", sec);
    } else if (strcmp(arg, "otg sink on") == 0)  { gUsb.otgAllowSink = true;  sm8845_usbcon_printf("[usb] otg: sink=1\r\n"); }
    else if (strcmp(arg, "otg sink off") == 0)   { gUsb.otgAllowSink = false; sm8845_usbcon_printf("[usb] otg: sink=0\r\n"); }
    else if (strcmp(arg, "autodock on") == 0)    { gUsb.autoDockEnabled = true;  armCallMs(gUsb.otgCall, 100u); sm8845_usbcon_printf("[usb] autodock: ON\r\n"); }
    else if (strcmp(arg, "autodock off") == 0)   { gUsb.autoDockEnabled = false; sm8845_usbcon_printf("[usb] autodock: OFF\r\n"); }
    else if (strcmp(arg, "otg ss on") == 0)      { gUsb.otgEnableSs = true;   sm8845_usbcon_printf("[usb] otg: ss=1\r\n"); }
    else if (strcmp(arg, "otg ss off") == 0)     { gUsb.otgEnableSs = false;  sm8845_usbcon_printf("[usb] otg: ss=0\r\n"); }
    else if (strcmp(arg, "vbus") == 0 || strcmp(arg, "vbus status") == 0 || strcmp(arg, "otg vbus status") == 0) {
        queueCmd(kCmdVbusStatus);
    } else if (strcmp(arg, "vbus on") == 0 || strcmp(arg, "otg vbus on") == 0) {
        IOLockLock(gUsb.lock);
        gUsb.vbusEnabled   = true;
        gUsb.vbusApSent    = false;
        gUsb.vbusRefused   = false;
        gUsb.vbusHasLogged = false;
        gUsb.vbusRetries   = 0u;
        const bool needUcsi = (gUsb.ucsi.state == kUcsiIdle || gUsb.ucsi.state == kUcsiFailed);
        IOLockUnlock(gUsb.lock);
        if (needUcsi) queueCmd(kCmdUcsiInit);
        armCallMs(gUsb.vbusCall, 100u);
        sm8845_usbcon_printf("[usb] vbus: ARMED (guarded, default ma=%u limit=%us sw=%u; waits for 0x50 + no-DFP)\r\n",
                             gUsb.vbusMa, gUsb.vbusLimitSec, gUsb.vbusWantSw ? 1u : 0u);
    } else if (strcmp(arg, "vbus off") == 0 || strcmp(arg, "otg vbus off") == 0) {
        IOLockLock(gUsb.lock);
        gUsb.vbusEnabled   = false;
        gUsb.vbusApSent    = false;
        gUsb.vbusWantSw    = false;
        gUsb.vbusSourcing  = false;
        gUsb.vbusOnMsAccum = 0ULL;
        gUsb.vbusHasLogged = false;
        IOLockUnlock(gUsb.lock);
        if (gUsb.vbusCall) thread_call_cancel(gUsb.vbusCall);
        if (__atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE)) {
            (void)vbusSendSet(kSoccpPropOtgVbusEnable, 0);
            (void)vbusSendSet(kSoccpPropOtgSwitch, 0);
        }
        __atomic_store_n(&gUsb.vbusOn, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[usb] vbus: OFF\r\n");
    } else if (strcmp(arg, "vbus sw on") == 0) {
        gUsb.vbusWantSw = true;
        if (gUsb.vbusEnabled && __atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE)) (void)vbusSendSet(kSoccpPropOtgSwitch, 1);
        sm8845_usbcon_printf("[usb] vbus: sw=1 (prop 13)\r\n");
    } else if (strcmp(arg, "vbus sw off") == 0) {
        gUsb.vbusWantSw = false;
        if (__atomic_load_n(&gUsb.glinkUp, __ATOMIC_ACQUIRE)) (void)vbusSendSet(kSoccpPropOtgSwitch, 0);
        sm8845_usbcon_printf("[usb] vbus: sw=0 (prop 13)\r\n");
    } else if (strncmp(arg, "vbus ma ", 8) == 0) {
        const uint32_t ma = clampOtgBoostMa(parseU32(arg + 8, nullptr), 25);
        gUsb.vbusMa = ma;
        sm8845_usbcon_printf("[usb] vbus: ma=%u (clamped %u..%u)\r\n", ma, kOtgVbusMinMa, kOtgVbusMaxMa);
    } else if (strncmp(arg, "vbus limit ", 11) == 0) {
        const uint32_t sec = clampOtgLimitSec(parseU32(arg + 11, nullptr));
        gUsb.vbusLimitSec = sec;
        sm8845_usbcon_printf("[usb] vbus: limit=%us (0=unlimited, or %u..%u)\r\n", sec, kOtgVbusMinLimitS, kOtgVbusMaxLimitS);
    } else {
        sm8845_usbcon_printf("[usb] usage: usb <status|regs|smmu|rptr|phy|ucsi|ucsi init|altmode|altmode en|all|host enter [sec] [ss]|host leave|host status|otg on|off|otg user off|usb2|usb3|otg idle S|otg sink on|off|otg ss on|off|vbus [status|on|off|sw on|off|ma N|limit S]>\r\n");
    }
    return 1;
}

} // namespace

extern "C" void opd2515_usb_init(void) {
    if (gUsb.inited) return;
    gUsb.inited            = true;
    gUsb.rptrApid          = -1;
    gUsb.autoDockEnabled   = true;
    gUsb.otgAllowSink      = true;
    gUsb.otgIdleTimeoutSec = kOtgIdleTimeoutDefaultS;
    gUsb.vbusMa            = kOtgVbusDefaultMa;
    gUsb.vbusLimitSec      = kOtgVbusDefaultLimitS;
    gUsb.lock         = IOLockAlloc();
    gUsb.workCall     = thread_call_allocate(onWork, nullptr);
    gUsb.tickCall     = thread_call_allocate(onTick, nullptr);
    gUsb.returnCall   = thread_call_allocate(onReturn, nullptr);
    gUsb.devonCall    = thread_call_allocate(onDevon, nullptr);
    gUsb.otgCall      = thread_call_allocate(onOtg, nullptr);
    gUsb.vbusCall     = thread_call_allocate(onVbus, nullptr);
    if (!gUsb.lock || !gUsb.workCall || !gUsb.tickCall || !gUsb.returnCall || !gUsb.devonCall || !gUsb.otgCall || !gUsb.vbusCall) return;

    const int rcU = opd2515_pmic_glink_register_owner(kOwnerUcsi, onPmicState, onUcsiRx, nullptr);
    const int rcA = opd2515_pmic_glink_register_owner(kOwnerAltmode, nullptr, onAltmodeRx, nullptr);
    if (rcU == 1 || rcA == 1 || opd2515_pmic_glink_is_up()) {
        __atomic_store_n(&gUsb.glinkUp, 1u, __ATOMIC_RELEASE);
        if (gUsb.autoDockEnabled) queueCmd(kCmdUcsiInit | kCmdAltEn);
    }
    sm8845_usbcon_register_reset_hook(usbResetHook);
    sm8845_usbcon_register_cmd(cmdUsb);
}

extern "C" int opd2515_usb_is_host_active(void) {
    return __atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE) ? 1 : 0;
}

extern "C" int opd2515_usb_is_own_bus(void) {
    if (!gUsb.inited) return 0;
    return isOwnBusOrVbus(gUsb.ucsi.statusValid, gUsb.ucsi.conn.connected, gUsb.ucsi.conn.powerSource,
                          __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) != 0u) ? 1 : 0;
}

extern "C" int opd2515_usb_is_ufp_or_dp_active(void) {
    if (!gUsb.inited) return 0;
    const bool ufp = gUsb.ucsi.statusValid && gUsb.ucsi.conn.connected &&
                     (gUsb.ucsi.conn.partnerType == kPartnerUfp ||
                      gUsb.ucsi.conn.partnerType == kPartnerCableUfp);
    const bool dp = gUsb.hasLastDpAlt && gUsb.lastDpAlt.pin != 0u &&
                    gUsb.lastDpAlt.orientation != kOrientNone;
    return (ufp || dp) ? 1 : 0;
}

extern "C" int opd2515_usb_is_ss_host_active(void) {
    if (!gUsb.inited) return 0;
    return (__atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE) != 0u && gUsb.hostSsActive) ? 1 : 0;
}

extern "C" void opd2515_usb_on_battmgr_notif(uint32_t code) {
    if (!gUsb.inited || !gUsb.lock) return;
    bool kick = false;
    uint32_t delayMs = 0u;
    IOLockLock(gUsb.lock);
    gUsb.vbusNotifCnt++;
    gUsb.vbusLastNotif = code;
    if (code == kBattmgrNotifOtgEnable) {
        gUsb.vbusNotifMask |= 1u;
        gUsb.vbusSourcing   = true;
        gUsb.vbusSourcingMs = nowMs();
        __atomic_store_n(&gUsb.cidValid, false, __ATOMIC_RELEASE);
        kick                = gUsb.vbusEnabled;
        delayMs             = 0u;
    } else if (code == kBattmgrNotifOtgDisable) {
        gUsb.vbusNotifMask |= 2u;
        gUsb.vbusSourcing   = false;
        __atomic_store_n(&gUsb.cidValid, false, __ATOMIC_RELEASE);
        const bool isOn     = __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) != 0u;
        kick                = isOn || gUsb.vbusEnabled;
        delayMs             = isOn ? 0u : kOtgVbusGraceMs;
    } else if (code == kBattmgrNotifCidChange) {
        gUsb.vbusNotifMask |= 4u;
        __atomic_store_n(&gUsb.cidValid, false, __ATOMIC_RELEASE);
        kick                = gUsb.vbusEnabled;
        delayMs             = 100u;
    }
    IOLockUnlock(gUsb.lock);
    if (code == kBattmgrNotifOtgEnable || code == kBattmgrNotifOtgDisable || code == kBattmgrNotifCidChange) {
        sm8845_usbcon_printf("[usb] vbus: battmgr notif 0x%x\r\n", code);
    }
    if (kick) armCallMs(gUsb.vbusCall, delayMs);
}

extern "C" void opd2515_usb_on_battmgr_soccp(uint32_t op, uint32_t prop, int32_t val, int32_t res) {
    if (!gUsb.inited || !gUsb.lock) return;
    bool kick = false, refusedNow = false;
    IOLockLock(gUsb.lock);
    if (op == kBattmgrOpSoccpGet) {
        if (prop == kSoccpPropOtgApEnable) { gUsb.apEnValid = (res == 0); gUsb.apEnVal = val; }
        else if (prop == kSoccpPropOtgSwitch) { gUsb.swValid = (res == 0); gUsb.swVal = val; }
        else if (prop == kSoccpPropTypecMode) { gUsb.tcModeValid = (res == 0); gUsb.tcModeVal = val; }
        else if (prop == kSoccpPropCidStatus) {
            const bool changed = (!gUsb.cidValid || gUsb.cidVal != val);
            gUsb.cidVal   = val;
            gUsb.cidRxMs  = nowMs();
            __atomic_store_n(&gUsb.cidValid, (res == 0), __ATOMIC_RELEASE);
            if (gUsb.vbusEnabled && changed) kick = true;
        }
    } else if (op == kBattmgrOpSoccpSet) {
        gUsb.lastSetProp = prop;
        gUsb.lastSetRes  = res;
        gUsb.lastSetCnt++;
        if ((prop == kSoccpPropOtgVbusEnable || prop == kSoccpPropOtgBoostMa) && res != 0) {
            gUsb.vbusRefused = true;
            refusedNow       = true;
            kick             = true;
        }
    }
    IOLockUnlock(gUsb.lock);
    if (refusedNow) {
        sm8845_usbcon_printf("[usb] vbus: SOCCP REFUSED prop=%u res=%d\r\n", prop, res);
    }
    if (kick) armCallMs(gUsb.vbusCall, 50u);
}

extern "C" int opd2515_usb_enter_host(uint32_t returnSec, int enableSs) {
    return enterHostInternal(returnSec, enableSs != 0, false);
}

extern "C" void opd2515_usb_leave_host(const char *reason) {
    leaveHostInternal(reason);
}

extern "C" int opd2515_usb_get_otg_mode(void) {
    if (!gUsb.inited || !gUsb.lock) return kUsbOtgModeOff;
    IOLockLock(gUsb.lock);
    const int mode = gUsb.otgEnabled ? (gUsb.otgEnableSs ? kUsbOtgModeUsb3 : kUsbOtgModeUsb2) : kUsbOtgModeOff;
    IOLockUnlock(gUsb.lock);
    return mode;
}

extern "C" int opd2515_usb_set_otg_mode(int mode) {
    return setOtgModeInternal(mode, "sysctl");
}

extern "C" uint32_t opd2515_usb_get_idle_timeout_sec(void) {
    if (!gUsb.inited || !gUsb.lock) return kOtgIdleTimeoutDefaultS;
    IOLockLock(gUsb.lock);
    const uint32_t sec = gUsb.otgIdleTimeoutSec;
    IOLockUnlock(gUsb.lock);
    return sec;
}

extern "C" int opd2515_usb_set_idle_timeout_sec(uint32_t sec) {
    if (!gUsb.inited || !gUsb.lock) return -1;
    const uint32_t clamped = clampOtgIdleTimeoutSec(sec);
    IOLockLock(gUsb.lock);
    gUsb.otgIdleTimeoutSec = clamped;
    gUsb.otgIdleStartMs    = nowMs();
    IOLockUnlock(gUsb.lock);
    sm8845_usbcon_printf("[usb] otg: idle_timeout=%us (sysctl)\r\n", clamped);
    return 0;
}

extern "C" uint32_t opd2515_usb_get_vbus_ma(void) {
    if (!gUsb.inited || !gUsb.lock) return kOtgVbusDefaultMa;
    IOLockLock(gUsb.lock);
    const uint32_t ma = gUsb.vbusMa;
    IOLockUnlock(gUsb.lock);
    return ma;
}

extern "C" int opd2515_usb_set_vbus_ma(uint32_t ma) {
    if (!gUsb.inited || !gUsb.lock) return -1;
    const uint32_t clamped = clampOtgBoostMa(ma, 25);
    IOLockLock(gUsb.lock);
    gUsb.vbusMa = clamped;
    IOLockUnlock(gUsb.lock);
    sm8845_usbcon_printf("[usb] vbus: ma=%u (sysctl)\r\n", clamped);
    return 0;
}

extern "C" __attribute__((noinline)) void opd2515_usb_format_status(char *buf, uint32_t bufSize) {
    if (!buf || bufSize == 0u) return;
    if (!gUsb.inited || !gUsb.lock) {
        snprintf(buf, bufSize, "mode=0 host=0 ready=0");
        return;
    }
    Opd2515BatteryTelemetry tel = {};
    opd2515_battery_get_telemetry(&tel);
    const bool cableLive = isUsbconCableLive(tel);
    const uint64_t now = nowMs();

    IOLockLock(gUsb.lock);
    const bool otgOn      = gUsb.otgEnabled;
    const bool otgSs      = gUsb.otgEnableSs;
    const int mode        = otgOn ? (otgSs ? kUsbOtgModeUsb3 : kUsbOtgModeUsb2) : kUsbOtgModeOff;
    const bool inHost     = __atomic_load_n(&gUsb.hostActive, __ATOMIC_ACQUIRE) != 0u;
    const bool vbusOn     = __atomic_load_n(&gUsb.vbusOn, __ATOMIC_ACQUIRE) != 0u;
    const uint32_t vbusMa = gUsb.vbusMa;
    const uint32_t idleS  = gUsb.otgIdleTimeoutSec;
    const bool periph     = isPeripheralActiveLocked(tel, inHost);
    uint32_t idleRem      = 0u;
    if (otgOn && gUsb.otgIdleManaged) {
        (void)shouldOtgIdleAutoOff(true, periph, gUsb.otgIdleStartMs, now, idleS, &idleRem);
    }
    const int32_t cid     = gUsb.cidValid ? gUsb.cidVal : -1;
    const uint8_t partner = (gUsb.ucsi.statusValid && gUsb.ucsi.conn.connected) ? gUsb.ucsi.conn.partnerType : 0u;
    const bool dfp        = (partner == kPartnerDfp);
    const uint32_t deny   = gUsb.vbusLastDeny;
    const bool hasDp      = gUsb.hasLastDpAlt;
    const uint8_t dpO     = hasDp ? static_cast<uint8_t>(gUsb.lastDpAlt.orientation) : 0u;
    const uint8_t dpP     = hasDp ? gUsb.lastDpAlt.pin : 0u;
    const uint8_t dpH     = (hasDp && gUsb.lastDpAlt.hpdHigh) ? 1u : 0u;
    IOLockUnlock(gUsb.lock);

    const uint32_t devs = inHost ? opd2515_xhci_get_dev_count() : 0u;
    snprintf(buf, bufSize,
             "mode=%d host=%u ss=%u devs=%u vbus=%u vbus_mv=%d ibus_ma=%d vbus_ma=%u "
             "idle_s=%u idle_rem=%u cid=%d partner=%s dfp=%u con=%u deny=0x%x dp=%u/%u/%u",
             mode, inHost ? 1u : 0u, otgSs ? 1u : 0u, devs, vbusOn ? 1u : 0u,
             tel.vbusMv, tel.ibusMa, vbusMa, idleS, idleRem,
             cid, partnerName(partner), dfp ? 1u : 0u, cableLive ? 1u : 0u, deny,
             dpO, dpP, dpH);
}
