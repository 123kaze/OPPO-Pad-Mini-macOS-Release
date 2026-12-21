// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): DisplayPort Alt-Mode Driver
//   - S1 (enable=1): Read-only census + HPD + WAS4783 SBU arbitration + QMP Combo PHY v8 AUX + DPCD + EDID
//   - S2a (enable=2): 3nm DP PLL + DISPCC link/pixel0 + Mainlink Link Training (RBR/HBR/HBR2/HBR3) + DP TPG
//   - S2b (enable=3): S2a + DPU 13.0 CTL_1/DMA_0/LM_4/INTF_0 RAM 8-color-bar scanout
//   - S3  (enable=4): S2a + DPU 13.0 + Native macOS 27.3 dual display (`NativeLegacyDisplay`)
//
// Safety invariants (AGENTS.md):
//   - Default OFF at boot (enableMode=0); strictly ZERO boot-time MMIO or I2C writes.
//   - NEVER writes any DP interrupt enable mask (MDSS hwirq 12 is shared with built-in OLED).
//   - NEVER touches built-in BOE OLED (INTF_1 / CTL_0 / VIG_0..1) or resets USB3 SS when active.
//   - Uses shared mutex-protected bit-masked WAS4783 arbiter (mask 0x60) so USB 2.0 never drops.
//   - Gunyah EL2 ISV=1 safe MMIO + Gate A <= 512 B single-function stack budget (all large structs static).
#include "Opd2515Dp.h"
#include "Opd2515DpProto.h"
#include "Opd2515FastChg.h"
#include "Opd2515Rproc.h"
#include "Opd2515Usb.h"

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
void opd2515_audio_dp_set_present(int present, const char *name);
}

using namespace opd2515_dp;

namespace {

// ---- Gunyah EL2 ISV=1 Safe MMIO ----
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0u;
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(a) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(a) : "memory");
}

struct MmioWin {
    IOMemoryMap *map;
    volatile uint8_t *va;
    bool open(uint64_t phys, uint32_t size) {
        if (va) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
    }
};

enum DpCmdMask : uint32_t {
    kDpCmdStatus    = 1u << 0,
    kDpCmdRegs      = 1u << 1,
    kDpCmdSbuRead   = 1u << 2,
    kDpCmdSbuNorm   = 1u << 3,
    kDpCmdSbuRev    = 1u << 4,
    kDpCmdSbuOff    = 1u << 5,
    kDpCmdReconcile = 1u << 6,
    kDpCmdSetMode   = 1u << 7,
    kDpCmdRetrain   = 1u << 8,
    kDpCmdAudioUp   = 1u << 9,
};

struct DpState {
    bool              inited;
    IOLock           *lock;
    IOLock           *streamLock;
    thread_call_t     workCall;
    volatile uint32_t pendingCmd;
    volatile int32_t  enableMode;   // 0=OFF, 1=S1, 2=S2a(TPG), 3=S2b(DPU bars), 4=S3(macOS)
    volatile uint32_t screenOff;    // 1 while display sleep active (Opd2515Buttons)
    volatile uint32_t s1Active;
    volatile uint32_t s2Active;
    volatile uint32_t dpuStreamOn;
    volatile uint32_t audioActive;
    uint32_t          prevAudioCfg;
    uint32_t          prevAudioSdp;
    uint32_t          prevAudioSdp2;
    uint32_t          prevAudioAcr;
    uint32_t          prevAudioLevels;

    // Latest AltMode PAN (SVID 0xff01) state
    uint8_t           panPort;
    uint8_t           panOrient;    // 0=NONE, 1=NORMAL, 2=REVERSE
    uint8_t           panMux;       // 0=NONE, 1=USB, 2=DP4L, 3=USB+DP2L
    uint8_t           panPin;
    uint8_t           panMode;      // 0=USB, 1=DP4L, 2=USB+DP2L
    bool              panHpd;
    bool              panIrq;
    uint32_t          panRxCnt;
    uint64_t          lastLinkChangeMs;

    // Saved hardware values for clean S1 undo
    bool              savedDispAuxClk;
    uint32_t          prevDispAuxCbcr;
    uint32_t          prevDispAuxRcgCfg;
    bool              savedGccAux;
    uint32_t          prevGccAuxCbcr;
    uint32_t          prevGccComAuxCbcr;
    uint32_t          prevTcsrClkref;
    bool              savedQmpCom;
    uint32_t          prevComMode;
    uint32_t          prevComPd;
    uint32_t          prevComTypec;
    uint32_t          prevComOvrd;
    bool              savedAuxCtrl;
    uint32_t          prevAuxCtrl;
    uint32_t          prevAuxTimeout;
    uint32_t          prevAuxLimits;
    bool              sbuEnabled;
    bool              sbuReverse;

    // Saved S2 clock/PHY/stream state
    bool              linkClkOn;
    bool              pixelClkOn;
    uint32_t          prevLinkCbcr;
    uint32_t          prevLinkIntfCbcr;
    uint32_t          prevLinkRcgCfg;
    uint32_t          prevPixelCbcr;
    uint32_t          prevPixelRcgCfg;

    // Active S2 link & mode state
    int               trainedRateIdx; // 0=RBR, 1=HBR, 2=HBR2, 3=HBR3
    uint8_t           trainedLanes;
    uint8_t           trainSwing;
    uint8_t           trainPre;
    uint8_t           trainTps;
    uint8_t           trainTries;
    bool              pllLocked;
    bool              tpgOn;
    uint32_t          tmdsMaxKhz;
    int               chosenEdidIdx;
    volatile int32_t  pendingEdidMode; // -1 = none
    uint32_t          linkSeq;

    // Published link contract (seqcount-protected by lkGen; odd = write in progress)
    volatile uint32_t lkGen;
    uint8_t           linkMap[OPD2515_DP_LINK_MODES];
    Opd2515DpLink     lk;

    // MMIO windows (opened lazily on first command / bringup)
    MmioWin           wDispcc;
    MmioWin           wQmp;
    MmioWin           wDp;
    MmioWin           wGccDisp;
    MmioWin           wGccUsb3;
    MmioWin           wGccPhy;
    MmioWin           wTcsr;

    // Live S1 results (static buffers to keep stack < 512 B)
    uint32_t          auxXfers;
    uint32_t          auxLastErr;
    uint32_t          auxLastIntr;
    uint32_t          auxLastPhyInt;
    uint8_t           wasSt1;
    uint8_t           dpcdRaw[16];
    uint8_t           dpcdExt[16];
    uint8_t           dpcdLinkSt[8];
    uint8_t           dpcdBranch[16];
    bool              haveExtCaps;
    bool              haveLinkSt;
    DpcdCaps          dpcd;
    uint8_t           edidBuf[256];
    uint32_t          edidLen;
    EdidSummary       edid;
    char              lastStage[32];
    char              statusTmp[320];
};

DpState gDp;

__attribute__((noinline))
uint64_t dpNowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

__attribute__((noinline))
bool ensureWindows() {
    bool ok = gDp.wDispcc.open(kDispccPhys, kDispccSize);
    ok = ok && gDp.wQmp.open(kQmpBasePhys, kQmpFullSize);
    ok = ok && gDp.wDp.open(kDpCtrlPhys, kDpCtrlSize);
    ok = ok && gDp.wGccDisp.open(kGccDispAhbCbcr & ~0xfffULL, 0x1000u);
    ok = ok && gDp.wGccUsb3.open(kGccUsb3AuxCbcr & ~0xfffULL, 0x1000u);
    ok = ok && gDp.wGccPhy.open(kGccUsb3PhyBcr & ~0xfffULL, 0x1000u);
    ok = ok && gDp.wTcsr.open(kTcsrUsb3Clkref & ~0xfffULL, 0x1000u);
    return ok;
}

__attribute__((noinline))
bool waitBits(volatile uint8_t *base, uint32_t off, uint32_t mask, uint32_t want,
              uint32_t limitUs, uint32_t stepUs) {
    for (uint32_t t = 0u; ; t += stepUs) {
        if ((mmioRd32(base, off) & mask) == want) return true;
        if (t >= limitUs) return false;
        IODelay(stepUs);
    }
}

__attribute__((noinline))
bool waitCbcrOn(volatile uint8_t *base, uint32_t off) {
    return waitBits(base, off, kCbcrClkOffBit, 0u, 4000u, 20u);
}

__attribute__((noinline))
void setStage(const char *s) {
    if (!s) s = "-";
    size_t i = 0u;
    for (; i + 1u < sizeof(gDp.lastStage) && s[i]; ++i) gDp.lastStage[i] = s[i];
    gDp.lastStage[i] = '\0';
}

// ---- Pure Read-Only Gated Census (`dp regs`) ----
__attribute__((noinline))
void dumpRegsRo() {
    if (!ensureWindows()) {
        sm8845_usbcon_printf("[dp] regs: MMIO map failed\r\n");
        return;
    }
    const uint32_t gccDispAhb = mmioRd32(gDp.wGccDisp.va, static_cast<uint32_t>(kGccDispAhbCbcr & 0xfffu));
    const uint32_t gccAux     = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu));
    const uint32_t gccComAux  = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu));
    const uint32_t gccPipe    = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3PipeCbcr & 0xfffu));
    const uint32_t phyGdsc    = mmioRd32(gDp.wGccPhy.va,  static_cast<uint32_t>(kGccUsb3PhyGdsc & 0xfffu));
    const uint32_t tcsrRef    = mmioRd32(gDp.wTcsr.va,    static_cast<uint32_t>(kTcsrUsb3Clkref & 0xfffu));
    sm8845_usbcon_printf("[dp] gcc:    disp_ahb=0x%08x phy_gdsc=0x%08x(on=%u) aux=0x%08x com_aux=0x%08x pipe=0x%08x tcsr=0x%08x\r\n",
                         gccDispAhb, phyGdsc, (phyGdsc & kGdscPwrOnBit) ? 1u : 0u,
                         gccAux, gccComAux, gccPipe, tcsrRef);

    const uint32_t mdssGdsc = mmioRd32(gDp.wDispcc.va, kCcMdssGdsc);
    const uint32_t ccAhb    = mmioRd32(gDp.wDispcc.va, kCcAhbCbcr);
    const uint32_t ccMdp    = mmioRd32(gDp.wDispcc.va, kCcMdpCbcr);
    const uint32_t ccAux    = mmioRd32(gDp.wDispcc.va, kCcDptx0AuxCbcr);
    const uint32_t ccLink   = mmioRd32(gDp.wDispcc.va, kCcDptx0LinkCbcr);
    const uint32_t ccLIntf  = mmioRd32(gDp.wDispcc.va, kCcDptx0LinkIntfCbcr);
    const uint32_t ccPix0   = mmioRd32(gDp.wDispcc.va, kCcDptx0Pixel0Cbcr);
    sm8845_usbcon_printf("[dp] dispcc: mdss_gdsc=0x%08x(on=%u) ahb=0x%08x mdp=0x%08x aux=0x%08x link=0x%08x lintf=0x%08x pix0=0x%08x\r\n",
                         mdssGdsc, (mdssGdsc & kGdscPwrOnBit) ? 1u : 0u,
                         ccAhb, ccMdp, ccAux, ccLink, ccLIntf, ccPix0);

    if (phyGdsc & kGdscPwrOnBit) {
        const uint32_t mode  = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComPhyModeCtrl);
        const uint32_t pd    = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComPwrDownCtrl);
        const uint32_t tc    = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComTypecCtrl);
        const uint32_t ovrd  = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl);
        const uint32_t pPd   = mmioRd32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl);
        const uint32_t pMode = mmioRd32(gDp.wQmp.va, kQmpOffDpPhy + kPhyMode);
        const uint32_t pSt   = mmioRd32(gDp.wQmp.va, kQmpOffDpPhy + kPhyStatus);
        const uint32_t cmn   = mmioRd32(gDp.wQmp.va, kQmpOffDpPll + kSerdesCmnStatus);
        const uint32_t crdy  = mmioRd32(gDp.wQmp.va, kQmpOffDpPll + kSerdesCReadyStatus);
        sm8845_usbcon_printf("[dp] qmp:    com(mode=0x%x pd=0x%x tc=0x%x ovrd=0x%x) phy(pd=0x%x mode=0x%x st=0x%x cmn=0x%x crdy=0x%x)\r\n",
                             mode, pd, tc, ovrd, pPd, pMode, pSt, cmn & 0xffu, crdy & 0xffu);
    } else {
        sm8845_usbcon_printf("[dp] qmp:    not clocked (phy_gdsc OFF)\r\n");
    }

    if ((mdssGdsc & kGdscPwrOnBit) && ((ccAhb & kCbcrClkOffBit) == 0u) && ((ccAux & kCbcrClkOffBit) == 0u)) {
        const uint32_t hwv  = mmioRd32(gDp.wDp.va, kDpOffAhb + kDpHwVersion);
        const uint32_t intr = mmioRd32(gDp.wDp.va, kDpOffAhb + kDpIntrStatus);
        const uint32_t intr2 = mmioRd32(gDp.wDp.va, kDpOffAhb + kDpIntrStatus2);
        const uint32_t actl = mmioRd32(gDp.wDp.va, kDpOffAux + kAuxCtrl);
        sm8845_usbcon_printf("[dp] ctrl:   hwver=0x%08x intr=0x%08x intr2=0x%08x aux_ctrl=0x%x\r\n",
                             hwv, intr, intr2, actl);
        if ((ccLink & kCbcrClkOffBit) == 0u && (ccLIntf & kCbcrClkOffBit) == 0u) {
            sm8845_usbcon_printf("[dp] link:   ml_ctrl=0x%08x state=0x%08x cfg=0x%08x ready=0x%08x tu=0x%x vb=0x%08x\r\n",
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkConfigCtrl),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkReady),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkTu),
                                 mmioRd32(gDp.wDp.va, kDpOffLink + kLinkValidBoundary));
        }
        if ((ccPix0 & kCbcrClkOffBit) == 0u) {
            sm8845_usbcon_printf("[dp] p0:     bist=0x%x te=0x%x intf_cfg=0x%x tpg=0x%x\r\n",
                                 mmioRd32(gDp.wDp.va, kDpOffP0 + kP0BistEn),
                                 mmioRd32(gDp.wDp.va, kDpOffP0 + kP0TimingEngineEn),
                                 mmioRd32(gDp.wDp.va, kDpOffP0 + kP0IntfConfig),
                                 mmioRd32(gDp.wDp.va, kDpOffP0 + kP0TpgMainCtrl));
        }
    } else {
        sm8845_usbcon_printf("[dp] ctrl:   not clocked (dptx0_aux OFF)\r\n");
    }

    uint8_t r00 = 0, r04 = 0, r05 = 0, r06 = 0, r07 = 0;
    const int wrc = opd2515_was4783_read_regs(&r00, &r04, &r05, &r06, &r07);
    sm8845_usbcon_printf("[dp] was4783: rc=%d id=0x%02x en=0x%02x sel=0x%02x st0=0x%02x st1=0x%02x\r\n",
                         wrc, r00, r04, r05, r06, r07);
}

// ---- Polled DP AUX Transfer (zero interrupt-enable writes) ----
__attribute__((noinline))
uint32_t auxXferRaw(bool native, bool read, bool noStop, uint32_t addr, uint8_t *buf, uint32_t len) {
    volatile uint8_t *dp = gDp.wDp.va;
    volatile uint8_t *qmp = gDp.wQmp.va;
    if (!dp || !qmp || len == 0u || len > 16u) return 1u << 31;

    uint32_t st = mmioRd32(dp, kDpOffAhb + kDpIntrStatus);
    if (st & kDpIntrStatus1Mask) {
        mmioWr32(dp, kDpOffAhb + kDpIntrStatus, ((st & kDpIntrStatus1Mask) << 1) | (st & kDpIntrEnables1Mask));
    }

    gDp.auxXfers++;
    const uint8_t h0 = static_cast<uint8_t>(((addr >> 16) & 0x0fu) | (read ? 0x10u : 0x00u));
    const uint8_t h1 = static_cast<uint8_t>((addr >> 8) & 0xffu);
    const uint8_t h2 = static_cast<uint8_t>(addr & 0xffu);
    const uint8_t h3 = static_cast<uint8_t>(len - 1u);
    const uint8_t hdr[4] = { h0, h1, h2, h3 };
    const uint32_t total = 4u + (read ? 0u : len);

    for (uint32_t i = 0u; i < total; ++i) {
        const uint8_t byteVal = (i < 4u) ? hdr[i] : buf[i - 4u];
        const uint32_t word = (static_cast<uint32_t>(byteVal) << 8) | ((i == 0u) ? 0x80000000u : 0u);
        mmioWr32(dp, kDpOffAux + kAuxData, word);
    }

    mmioWr32(dp, kDpOffAux + kAuxTransCtrl, 0u);
    (void)mmioRd32(dp, kDpOffAux + kAuxPhyIntStatus);
    mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x1fu);
    mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x9fu);
    mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x00u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x1fu);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x9fu);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x00u);

    mmioWr32(dp, kDpOffAux + kAuxTransCtrl, buildDpAuxTransCtrl(native, read, noStop));

    uint32_t raw = 0u;
    st = 0u;
    for (uint32_t t = 0u; t < 5000u; ++t) { // up to 50 ms in 10 us steps
        raw = mmioRd32(dp, kDpOffAhb + kDpIntrStatus);
        st = raw & kDpIntrStatus1Mask;
        if (st != 0u) break;
        IODelay(10);
    }
    gDp.auxLastIntr   = raw;
    gDp.auxLastPhyInt = mmioRd32(qmp, kQmpOffDpPhy + kPhyAuxIntStatus);
    if (st != 0u) {
        mmioWr32(dp, kDpOffAhb + kDpIntrStatus, (st << 1) | (raw & kDpIntrEnables1Mask));
    }
    if (st & kDpIntrAuxError) {
        (void)mmioRd32(dp, kDpOffAux + kAuxPhyIntStatus);
        mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x1fu);
        mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x9fu);
        mmioWr32(dp, kDpOffAux + kAuxPhyIntClear, 0x00u);
        mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x1fu);
        mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x9fu);
        mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxIntClear, 0x00u);
    }
    if (st == 0u || (st & ~kDpIntrAuxDone) != 0u) {
        gDp.auxLastErr = st ? st : (1u << 31);
        return gDp.auxLastErr;
    }

    if (read) {
        mmioWr32(dp, kDpOffAux + kAuxTransCtrl, mmioRd32(dp, kDpOffAux + kAuxTransCtrl) & ~kAuxTransGo);
        mmioWr32(dp, kDpOffAux + kAuxData, 0x80000001u);
        (void)mmioRd32(dp, kDpOffAux + kAuxData); // discard reply command byte
        for (uint32_t i = 0u; i < len; ++i) {
            const uint32_t v = mmioRd32(dp, kDpOffAux + kAuxData);
            buf[i] = static_cast<uint8_t>((v >> 8) & 0xffu);
            if (((v >> 16) & 0xffu) != i) {
                gDp.auxLastErr = 1u << 30;
                return gDp.auxLastErr;
            }
        }
    }
    gDp.auxLastErr = 0u;
    return 0u;
}

__attribute__((noinline))
uint32_t auxTry(bool native, bool read, bool noStop, uint32_t addr, uint8_t *buf, uint32_t len, uint32_t tries) {
    uint32_t rc = 0u;
    for (uint32_t i = 0u; i < tries; ++i) {
        rc = auxXferRaw(native, read, noStop, addr, buf, len);
        if (rc == 0u) return 0u;
        if ((rc & (kDpIntrRetryMask | (1u << 31))) == 0u) return rc;
        IODelay(600);
    }
    return rc;
}

__attribute__((noinline))
uint32_t dpcdWriteBytes(uint32_t addr, const uint8_t *data, uint32_t len) {
    uint8_t tmp[16];
    if (!data || len == 0u || len > 16u) return 1u << 31;
    memcpy(tmp, data, len);
    return auxTry(true, false, false, addr, tmp, len, 8u);
}

__attribute__((noinline))
uint32_t dpcdWrite1(uint32_t addr, uint8_t val) {
    return dpcdWriteBytes(addr, &val, 1u);
}

__attribute__((noinline))
bool waitIntr2Bit(uint32_t bit, uint32_t msLimit) {
    volatile uint8_t *dp = gDp.wDp.va;
    if (!dp) return false;
    for (uint32_t t = 0u; t <= msLimit; ++t) {
        const uint32_t v = mmioRd32(dp, kDpOffAhb + kDpIntrStatus2);
        if (v & bit) {
            mmioWr32(dp, kDpOffAhb + kDpIntrStatus2, (bit << 1) | (v & kDpIntr2EnablesMask));
            return true;
        }
        IOSleep(1);
    }
    return false;
}

// ---- Link Contract Publication (seqcount protected) ----
__attribute__((noinline))
void publishLinkLocked(bool up, const char *why) {
    __atomic_fetch_add(&gDp.lkGen, 1u, __ATOMIC_ACQ_REL); // odd = writing
    memset(&gDp.lk, 0, sizeof(gDp.lk));
    gDp.linkSeq++;
    gDp.lk.seq = gDp.linkSeq;
    gDp.lk.hpd = (gDp.panOrient != 0u && gDp.panPin != 0u && gDp.panHpd) ? 1u : 0u;

    if (up && gDp.s2Active && gDp.trainedRateIdx >= 0 && gDp.trainedRateIdx < 4 &&
        gDp.chosenEdidIdx >= 0 && static_cast<uint32_t>(gDp.chosenEdidIdx) < gDp.edid.modeCount) {
        const DpPllRateCfg &rc = kDpPllRates[gDp.trainedRateIdx];
        const uint32_t maxW = opd2515_dpout_max_width();
        gDp.lk.up      = 1u;
        gDp.lk.wideBus = 0u;
        gDp.lk.lanes   = gDp.trainedLanes;
        gDp.lk.rateKhz = rc.linkKhz;
        const uint64_t linkMaxPclk = (static_cast<uint64_t>(rc.linkKhz) * gDp.trainedLanes * 8ULL * 994ULL) / 24000ULL;
        gDp.lk.maxPclkKhz = static_cast<uint32_t>(linkMaxPclk);
        if (gDp.tmdsMaxKhz && gDp.tmdsMaxKhz < gDp.lk.maxPclkKhz) gDp.lk.maxPclkKhz = gDp.tmdsMaxKhz;

        // Collect all fitting modes (against max trainable link & DPU width), chosen first or ordered by score
        uint32_t n = 0u;
        uint32_t chosenOut = 0u;
        const int maxRi = findDpPllRateIndex(gDp.dpcd.maxBwCode);
        const uint8_t capBw = (maxRi >= 0 && maxRi < 4) ? kDpPllRates[maxRi].bwCode : rc.bwCode;
        const uint8_t capLn = (gDp.panMode == 1u) ? gDp.dpcd.maxLanes
                                                  : ((gDp.dpcd.maxLanes > 2u) ? 2u : gDp.dpcd.maxLanes);

        for (uint32_t i = 0u; i < gDp.edid.modeCount && n < OPD2515_DP_LINK_MODES; ++i) {
            const DpTimingMode &em = gDp.edid.modes[i];
            if (!dpModeFitsAll(em, gDp.edid, capBw, capLn, maxW, gDp.tmdsMaxKhz)) continue;
            Opd2515DpMode &dm = gDp.lk.modes[n];
            dm.pclkKhz     = em.pclkKhz;
            dm.vrefreshMhz = em.vrefreshMhz;
            dm.hdisplay    = em.hdisplay;
            dm.hfp         = em.hfp;
            dm.hsync       = em.hsync;
            dm.hbp         = em.hbp;
            dm.vdisplay    = em.vdisplay;
            dm.vfp         = em.vfp;
            dm.vsync       = em.vsync;
            dm.vbp         = em.vbp;
            dm.hsyncNeg    = em.hsyncNeg;
            dm.vsyncNeg    = em.vsyncNeg;
            dm.preferred   = em.preferred;
            dm.interlaced  = em.interlaced;
            gDp.linkMap[n] = static_cast<uint8_t>(i);
            if (static_cast<int>(i) == gDp.chosenEdidIdx) chosenOut = n;
            n++;
        }
        gDp.lk.nModes  = n;
        gDp.lk.chosen  = chosenOut;
        gDp.lk.edidLen = (gDp.edidLen <= 256u) ? gDp.edidLen : 256u;
        if (gDp.lk.edidLen) memcpy(gDp.lk.edid, gDp.edidBuf, gDp.lk.edidLen);
    }

    __atomic_fetch_add(&gDp.lkGen, 1u, __ATOMIC_ACQ_REL); // even = ready
    sm8845_usbcon_printf("[dp] link publish: up=%u seq=%u modes=%u chosen=%u (%s)\r\n",
                         gDp.lk.up, gDp.lk.seq, gDp.lk.nModes, gDp.lk.chosen, why ? why : "-");
}

// ---- A6.2 DP Audio SDP / InfoFrame / ACR + ADSP DISPLAY_PORT-RX-0 + CoreAudio Device ----
__attribute__((noinline))
void s2AudioOffLocked(const char *why) {
    if (__atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE) == 0u) return;
    // Strict shutdown order (AGENTS / A6.2):
    //   1. Stop & close ADSP DISPLAY_PORT-RX-0 graphs
    //   2. Stop IO & terminate macOS DisplayPort IOAudio2Device (falls back to built-in Speakers)
    //   3. Disable DP controller AUDIO_CFG bit 0 & restore SDP/ACR/levels regs
    opd2515_rproc_dp_audio_allow(0);
    opd2515_audio_dp_set_present(0, nullptr);
    if (gDp.wDp.va && gDp.linkClkOn) {
        volatile uint8_t *dp = gDp.wDp.va;
        mmioWr32(dp, kDpOffLink + kLinkAudioCfg, mmioRd32(dp, kDpOffLink + kLinkAudioCfg) & ~1u);
        mmioWr32(dp, kDpOffLink + kLinkAudioSdp, gDp.prevAudioSdp);
        mmioWr32(dp, kDpOffLink + kLinkAudioSdp2, gDp.prevAudioSdp2);
        mmioWr32(dp, kDpOffLink + kLinkAudioAcr, gDp.prevAudioAcr);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkLevels, gDp.prevAudioLevels);
    }
    __atomic_store_n(&gDp.audioActive, 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dp] audio: OFF (%s)\r\n", why ? why : "-");
}

__attribute__((noinline))
void s2AudioOnLocked(const char *why) {
    if (__atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE) != 0u) return;
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u ||
        __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) == 0u ||
        !gDp.linkClkOn || !gDp.pixelClkOn || !gDp.wDp.va) {
        return;
    }
    if (!gDp.edid.basicAudio) {
        sm8845_usbcon_printf("[dp] audio: skipped (sink EDID basicAudio=0)\r\n");
        return;
    }
    volatile uint8_t *dp = gDp.wDp.va;
    const uint32_t curSdp    = mmioRd32(dp, kDpOffLink + kLinkAudioSdp);
    const uint32_t curSdp2   = mmioRd32(dp, kDpOffLink + kLinkAudioSdp2);
    const uint32_t curAcr    = mmioRd32(dp, kDpOffLink + kLinkAudioAcr);
    const uint32_t curLevels = mmioRd32(dp, kDpOffLink + kLinkMainlinkLevels);
    const uint32_t curCfg    = mmioRd32(dp, kDpOffLink + kLinkAudioCfg);
    const bool isrcZero      = (((mmioRd32(dp, kDpOffLink + kLinkAudioIsrc0 + 4u) >> 16) & 0xffu) == 0u);
    gDp.prevAudioCfg    = curCfg;
    gDp.prevAudioSdp    = curSdp;
    gDp.prevAudioSdp2   = curSdp2;
    gDp.prevAudioAcr    = curAcr;
    gDp.prevAudioLevels = curLevels;

    const uint32_t acrVal = dpAudioAcrReg(gDp.trainedRateIdx);
    const uint32_t sfe    = dpAudioSafeToExitLevel(gDp.trainedLanes);
    // msm_dp_audio_prepare order: SDP_CFG -> headers -> ACR -> safe-to-exit -> AUDIO_CFG bit 0
    mmioWr32(dp, kDpOffLink + kLinkAudioSdp,  dpAudioSdpCfgVal(curSdp, isrcZero));
    mmioWr32(dp, kDpOffLink + kLinkAudioSdp2, curSdp2 & ~3u);
    mmioWr32(dp, kDpOffLink + kLinkAudioSt0,      kDpAudioHdrSt0);
    mmioWr32(dp, kDpOffLink + kLinkAudioSt0 + 4u, kDpAudioHdrSt1);
    mmioWr32(dp, kDpOffLink + kLinkAudioTs0,      kDpAudioHdrTs0);
    mmioWr32(dp, kDpOffLink + kLinkAudioTs0 + 4u, kDpAudioHdrTs1);
    mmioWr32(dp, kDpOffLink + kLinkAudioIf0,      kDpAudioHdrIf0);
    mmioWr32(dp, kDpOffLink + kLinkAudioIf0 + 4u, kDpAudioHdrIf1);
    mmioWr32(dp, kDpOffLink + kLinkAudioCm0,      kDpAudioHdrCm0);
    mmioWr32(dp, kDpOffLink + kLinkAudioCm0 + 4u, kDpAudioHdrCm1);
    if (isrcZero) {
        mmioWr32(dp, kDpOffLink + kLinkAudioIsrc0,      kDpAudioHdrIsrc0);
        mmioWr32(dp, kDpOffLink + kLinkAudioIsrc0 + 4u, kDpAudioHdrIsrc1);
    }
    mmioWr32(dp, kDpOffLink + kLinkAudioAcr,       acrVal);
    mmioWr32(dp, kDpOffLink + kLinkMainlinkLevels, (curLevels & 0xfe0u) | sfe);
    mmioWr32(dp, kDpOffLink + kLinkAudioCfg,       curCfg | 1u);
    __atomic_store_n(&gDp.audioActive, 1u, __ATOMIC_RELEASE);

    char nm[32];
    dpAudioSanitizeName(gDp.edid.name, nm, sizeof(nm));
    opd2515_rproc_dp_audio_allow(1);
    opd2515_audio_dp_set_present(1, nm);
    sm8845_usbcon_printf("[dp] audio: ON (%s) '%s' cfg=0x%08x st=0x%08x acr=0x%08x sfe=%u isrc=%u\r\n",
                         why ? why : "-", nm,
                         mmioRd32(dp, kDpOffLink + kLinkAudioCfg),
                         mmioRd32(dp, kDpOffLink + kLinkAudioStatus),
                         acrVal, sfe, isrcZero ? 1u : 0u);
}

__attribute__((noinline))
void stopDpuAndWaitLocked(const char *why) {
    s2AudioOffLocked(why);
    opd2515_dpout_set_want(0u);
    if (gDp.lk.up) publishLinkLocked(false, why);
    for (uint32_t i = 0u; i < 60u; ++i) {
        if (!opd2515_dpout_is_hw_on() && __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(10);
    }
}

// ---- S2a: 3nm DP PLL + DISPCC Clocks + Mainlink Training + Stream/TPG ----
__attribute__((noinline))
void s2WriteSwingPre(uint8_t bwCode, uint8_t swing, uint8_t pre) {
    uint8_t vx = 0u, px = 0u;
    if (!lookupTxSwingPre(bwCode, swing, pre, &vx, &px)) return;
    volatile uint8_t *qmp = gDp.wQmp.va;
    mmioWr32(qmp, kQmpOffDpTx0 + kTxDrvLvl,     vx);
    mmioWr32(qmp, kQmpOffDpTx0 + kTxEmpPost1Lvl, px);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxDrvLvl,     vx);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxEmpPost1Lvl, px);
}

__attribute__((noinline))
bool s2PhyPowerOnLocked(int rateIdx, uint8_t lanes, bool reverseOrient) {
    volatile uint8_t *qmp = gDp.wQmp.va;
    const DpPllRateCfg &rc = kDpPllRates[rateIdx];

    // 1. SERDES COM common + rate-specific table
    for (size_t i = 0u; i < sizeof(kSerdesComCommon) / sizeof(kSerdesComCommon[0]); ++i) {
        mmioWr32(qmp, kQmpOffDpPll + kSerdesComCommon[i].off, kSerdesComCommon[i].val);
    }
    mmioWr32(qmp, kQmpOffDpPll + 0x03cu, rc.hsclkSel1);
    mmioWr32(qmp, kQmpOffDpPll + 0x088u, rc.decStart);
    mmioWr32(qmp, kQmpOffDpPll + 0x090u, rc.frac1);
    mmioWr32(qmp, kQmpOffDpPll + 0x094u, rc.frac2);
    mmioWr32(qmp, kQmpOffDpPll + 0x098u, rc.frac3);
    mmioWr32(qmp, kQmpOffDpPll + 0x080u, rc.lockCmp1);
    mmioWr32(qmp, kQmpOffDpPll + 0x084u, rc.lockCmp2);
    mmioWr32(qmp, kQmpOffDpPll + 0x120u, rc.lockCmpEn);
    mmioWr32(qmp, kQmpOffDpPll + 0x058u, rc.vcocal1);
    mmioWr32(qmp, kQmpOffDpPll + 0x05cu, rc.vcocal2);

    // 2. TX0 & TX1 init + baseline swing/pre (0, 0)
    for (uint32_t tx = 0u; tx < 2u; ++tx) {
        const uint32_t base = (tx == 0u) ? kQmpOffDpTx0 : kQmpOffDpTx1;
        for (size_t i = 0u; i < sizeof(kDpTxInitTbl) / sizeof(kDpTxInitTbl[0]); ++i) {
            mmioWr32(qmp, base + kDpTxInitTbl[i].off, kDpTxInitTbl[i].val);
        }
        mmioWr32(qmp, base + kTxDrvLvl,     0x2au);
        mmioWr32(qmp, base + kTxEmpPost1Lvl, 0x20u);
    }
    s2WriteSwingPre(rc.bwCode, 0u, 0u);

    // 3. DP_PHY config & PLL lock sequence
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg1,       0x0fu);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyPdCtl,      dpPhyPdCtl(lanes, reverseOrient));
    mmioWr32(qmp, kQmpOffDpPhy + kPhyMode,       dpPhyModeReg(reverseOrient));
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxCfg0 + 4u, 0x13u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyAuxCfg0 + 8u, 0xa4u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyTx01LaneCtl, 0x05u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyTx23LaneCtl, 0x05u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyVcoDiv,     rc.phyVcoDiv);
    mmioWr32(qmp, kQmpOffDpPhy + kPhySpare0,     dpPhySpare0(lanes, reverseOrient));

    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x01u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x05u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x01u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x09u);
    mmioWr32(qmp, kQmpOffDpPll + kSerdesResetsmCtrl, 0x20u);

    const bool k0 = waitBits(qmp, kQmpOffDpPll + kSerdesCReadyStatus, 1u, 1u, 10000u, 200u);
    const bool k1 = waitBits(qmp, kQmpOffDpPll + kSerdesCmnStatus,    3u, 3u, 10000u, 200u);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x19u);
    const bool k2 = waitBits(qmp, kQmpOffDpPhy + kPhyStatus,          3u, 3u, 10000u, 200u);

    // 4. Late PHY lane bias & driver enables (`dp_catalog_ctrl_late_phy_init`)
    uint8_t b0 = 0u, b1 = 0u, d0 = 0u, d1 = 0u;
    dpTxLaneBiasAndDrvr(lanes, reverseOrient, &b0, &b1, &d0, &d1);
    mmioWr32(qmp, kQmpOffDpTx0 + kTxHighzDrvrEn,     d0);
    mmioWr32(qmp, kQmpOffDpTx0 + kTxTransceiverBias, b0);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxHighzDrvrEn,     d1);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxTransceiverBias, b1);

    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x18u);
    IODelay(2000);
    mmioWr32(qmp, kQmpOffDpPhy + kPhyCfg, 0x19u);
    const bool k3 = waitBits(qmp, kQmpOffDpPhy + kPhyStatus, 2u, 2u, 10000u, 200u);

    mmioWr32(qmp, kQmpOffDpTx0 + kTxLanePol, 0x0au);
    mmioWr32(qmp, kQmpOffDpTx1 + kTxLanePol, 0x0au);
    s2WriteSwingPre(rc.bwCode, 0u, 0u);

    gDp.pllLocked = (k0 && k1 && k2 && k3);
    sm8845_usbcon_printf("[dp] s2 phy: %uMbps x%u rev=%u -> lock=%u (crdy=%u cmn=%u phy=%u late=%u, raw crdy=0x%02x cmn=0x%02x st=0x%02x)\r\n",
                         rc.linkKhz / 100u, lanes, reverseOrient ? 1u : 0u,
                         gDp.pllLocked ? 1u : 0u, k0 ? 1u : 0u, k1 ? 1u : 0u, k2 ? 1u : 0u, k3 ? 1u : 0u,
                         mmioRd32(qmp, kQmpOffDpPll + kSerdesCReadyStatus) & 0xffu,
                         mmioRd32(qmp, kQmpOffDpPll + kSerdesCmnStatus) & 0xffu,
                         mmioRd32(qmp, kQmpOffDpPhy + kPhyStatus) & 0xffu);
    return gDp.pllLocked;
}

__attribute__((noinline))
bool s2LinkClksOnLocked() {
    volatile uint8_t *cc = gDp.wDispcc.va;
    if (!gDp.linkClkOn) {
        gDp.prevLinkCbcr     = mmioRd32(cc, kCcDptx0LinkCbcr);
        gDp.prevLinkIntfCbcr = mmioRd32(cc, kCcDptx0LinkIntfCbcr);
        gDp.prevLinkRcgCfg   = mmioRd32(cc, kCcDptx0LinkRcg + 4u);
    }
    const uint32_t cfg = (mmioRd32(cc, kCcDptx0LinkRcg + 4u) & ~0x371fu) | (1u << 8) | 1u;
    mmioWr32(cc, kCcDptx0LinkRcg + 4u, cfg);
    mmioWr32(cc, kCcDptx0LinkRcg, mmioRd32(cc, kCcDptx0LinkRcg) | kRcgCmdUpdate);
    (void)waitBits(cc, kCcDptx0LinkRcg, kRcgCmdUpdate, 0u, 1000u, 10u);

    mmioWr32(cc, kCcDptx0LinkCbcr,     mmioRd32(cc, kCcDptx0LinkCbcr)     | kCbcrEnableBit);
    mmioWr32(cc, kCcDptx0LinkIntfCbcr, mmioRd32(cc, kCcDptx0LinkIntfCbcr) | kCbcrEnableBit);
    const bool a = waitCbcrOn(cc, kCcDptx0LinkCbcr);
    const bool b = waitCbcrOn(cc, kCcDptx0LinkIntfCbcr);
    const bool u = waitBits(cc, kCcDptx0LinkRcg, kRcgCmdUpdate, 0u, 2000u, 10u);
    gDp.linkClkOn = (a && b);
    if (!gDp.linkClkOn || !u) {
        sm8845_usbcon_printf("[dp] s2 clk: link FAILED (a=%u b=%u u=%u rcg=0x%08x link=0x%08x lintf=0x%08x)\r\n",
                             a ? 1u : 0u, b ? 1u : 0u, u ? 1u : 0u,
                             mmioRd32(cc, kCcDptx0LinkRcg),
                             mmioRd32(cc, kCcDptx0LinkCbcr),
                             mmioRd32(cc, kCcDptx0LinkIntfCbcr));
    }
    return gDp.linkClkOn && u;
}

__attribute__((noinline))
void s2LinkClksOffLocked() {
    if (!gDp.linkClkOn || !gDp.wDispcc.va) return;
    mmioWr32(gDp.wDispcc.va, kCcDptx0LinkIntfCbcr, gDp.prevLinkIntfCbcr & ~kCbcrEnableBit);
    mmioWr32(gDp.wDispcc.va, kCcDptx0LinkCbcr,     gDp.prevLinkCbcr & ~kCbcrEnableBit);
    gDp.linkClkOn = false;
}

__attribute__((noinline))
bool s2PixelClkOnLocked(int rateIdx, uint32_t pclkKhz, Pixel0Mnd *outMnd) {
    volatile uint8_t *cc = gDp.wDispcc.va;
    const DpPllRateCfg &rc = kDpPllRates[rateIdx];
    const Pixel0Mnd mnd = solvePixel0Mnd(pclkKhz, rc.vcoDivKhz);
    if (outMnd) *outMnd = mnd;

    if (!gDp.pixelClkOn) {
        gDp.prevPixelCbcr   = mmioRd32(cc, kCcDptx0Pixel0Cbcr);
        gDp.prevPixelRcgCfg = mmioRd32(cc, kCcDptx0Pixel0Rcg + 4u);
    }
    if (mnd.useMnd) {
        mmioWr32(cc, kCcDptx0Pixel0Rcg + 0x08u, (mmioRd32(cc, kCcDptx0Pixel0Rcg + 0x08u) & ~0xffffu) | mnd.mReg);
        mmioWr32(cc, kCcDptx0Pixel0Rcg + 0x0cu, (mmioRd32(cc, kCcDptx0Pixel0Rcg + 0x0cu) & ~0xffffu) | mnd.nReg);
        mmioWr32(cc, kCcDptx0Pixel0Rcg + 0x10u, (mmioRd32(cc, kCcDptx0Pixel0Rcg + 0x10u) & ~0xffffu) | mnd.dReg);
    }
    const uint32_t cfg = (mmioRd32(cc, kCcDptx0Pixel0Rcg + 4u) & ~0x3700u) | (2u << 8) | (mnd.useMnd ? 0x2000u : 0u);
    mmioWr32(cc, kCcDptx0Pixel0Rcg + 4u, cfg);
    mmioWr32(cc, kCcDptx0Pixel0Rcg, mmioRd32(cc, kCcDptx0Pixel0Rcg) | kRcgCmdUpdate);
    (void)waitBits(cc, kCcDptx0Pixel0Rcg, kRcgCmdUpdate, 0u, 1000u, 10u);

    mmioWr32(cc, kCcDptx0Pixel0Cbcr, mmioRd32(cc, kCcDptx0Pixel0Cbcr) | kCbcrEnableBit);
    const bool b = waitCbcrOn(cc, kCcDptx0Pixel0Cbcr);
    const bool u = waitBits(cc, kCcDptx0Pixel0Rcg, kRcgCmdUpdate, 0u, 2000u, 10u);
    gDp.pixelClkOn = b;
    sm8845_usbcon_printf("[dp] s2 clk: pixel0=%ukHz (%ukHz * %u/%u) -> ok=%u u=%u cbcr=0x%08x\r\n",
                         pclkKhz, rc.vcoDivKhz, mnd.m, mnd.n, b ? 1u : 0u, u ? 1u : 0u,
                         mmioRd32(cc, kCcDptx0Pixel0Cbcr));
    return b && u;
}

__attribute__((noinline))
void s2PixelClkOffLocked() {
    if (!gDp.pixelClkOn || !gDp.wDispcc.va) return;
    mmioWr32(gDp.wDispcc.va, kCcDptx0Pixel0Cbcr, gDp.prevPixelCbcr & ~kCbcrEnableBit);
    gDp.pixelClkOn = false;
}

__attribute__((noinline))
bool s2SetTrainState(uint32_t bit) {
    volatile uint8_t *dp = gDp.wDp.va;
    mmioWr32(dp, kDpOffLink + kLinkStateCtrl, bit ? (1u << (bit - 1u)) : 0u);
    if (bit == 0u) return true;
    return waitBits(dp, kDpOffLink + kLinkMainlinkReady, 1u << (bit + 2u), 1u << (bit + 2u), 10000u, 200u);
}

__attribute__((noinline))
uint32_t s2ApplyTrainLevels(uint8_t bwCode, uint8_t lanes) {
    s2WriteSwingPre(bwCode, gDp.trainSwing, gDp.trainPre);
    uint8_t b[4] = {};
    const uint8_t enc = dpEncodeTrainLaneByte(gDp.trainSwing, gDp.trainPre);
    for (uint8_t i = 0u; i < lanes && i < 4u; ++i) b[i] = enc;
    return dpcdWriteBytes(0x00103u, b, lanes);
}

// Returns 0 = trained, 1 = CR failed, 2 = EQ failed
__attribute__((noinline))
int s2TrainOnceLocked(int rateIdx, uint8_t lanes, uint8_t statusOut[6]) {
    const DpPllRateCfg &rc = kDpPllRates[rateIdx];
    const uint8_t rdInt = gDp.dpcd.raw[14] & 0x7fu;
    const uint32_t crUs = 100u;
    const uint32_t eqMs = (rdInt == 0u) ? 1u : (rdInt == 1u) ? 4u : (rdInt == 2u) ? 8u : (rdInt == 3u) ? 12u : 16u;

    // 1. Clock Recovery (TPS1)
    mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0u);
    if (!s2SetTrainState(1u)) {
        sm8845_usbcon_printf("[dp] s2 train: TPS1 mainlink_ready timeout (0x%08x)\r\n",
                             mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkReady));
        return 1;
    }
    (void)dpcdWrite1(0x00102u, 0x21u); // TPS1 | disable scrambling
    gDp.trainSwing = 0u;
    gDp.trainPre   = 0u;
    (void)s2ApplyTrainLevels(rc.bwCode, lanes);

    uint8_t prevSwing = 0u;
    uint32_t sameTries = 0u;
    bool crPassed = false;
    for (uint32_t iter = 0u; iter < 16u; ++iter) {
        IODelay(crUs);
        if (auxTry(true, true, false, 0x00202u, statusOut, 6u, 8u) != 0u) return 1;
        if (dpCrOk(statusOut, lanes)) {
            crPassed = true;
            break;
        }
        if (gDp.trainSwing >= 3u) return 1;
        dpAdjustLevels(statusOut, lanes, &gDp.trainSwing, &gDp.trainPre);
        if (gDp.trainSwing != prevSwing) {
            prevSwing = gDp.trainSwing;
            sameTries = 0u;
        } else if (++sameTries >= 4u) {
            return 1;
        }
        (void)s2ApplyTrainLevels(rc.bwCode, lanes);
    }
    if (!crPassed) return 1;

    // 2. Channel Equalization (TPS4 / TPS3 / TPS2)
    const uint32_t tps = gDp.dpcd.tps4Supported ? 4u : (gDp.dpcd.tps3Supported ? 3u : 2u);
    const uint8_t pat  = (tps == 4u) ? 0x07u : (tps == 3u) ? 0x23u : 0x22u;
    mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0u);
    if (!s2SetTrainState(tps)) {
        sm8845_usbcon_printf("[dp] s2 train: TPS%u mainlink_ready timeout (0x%08x)\r\n",
                             tps, mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkReady));
        return 2;
    }
    (void)dpcdWrite1(0x00102u, pat);
    for (uint32_t iter = 0u; iter < 6u; ++iter) {
        IOSleep(eqMs);
        if (auxTry(true, true, false, 0x00202u, statusOut, 6u, 8u) != 0u) return 2;
        if (dpEqOk(statusOut, lanes)) {
            gDp.trainTps = static_cast<uint8_t>(tps);
            return 0;
        }
        dpAdjustLevels(statusOut, lanes, &gDp.trainSwing, &gDp.trainPre);
        (void)s2ApplyTrainLevels(rc.bwCode, lanes);
    }
    return 2;
}

__attribute__((noinline))
bool s2TrainLinkLocked(int startRateIdx, int maxRateIdx, uint8_t startLanes, bool reverseOrient) {
    int ri = startRateIdx;
    uint8_t ln = startLanes;
    uint8_t st[6] = {};

    // Wake sink to D0 active
    (void)dpcdWrite1(0x00600u, 0x01u);

    for (uint8_t attempt = 1u; attempt <= 4u; ++attempt) {
        if (attempt > 1u) {
            mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl,
                     mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl) & ~1u);
            s2LinkClksOffLocked();
            mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl, 0x02u);
            IOSleep(20);
        }
        if (!gDp.panHpd) return false;

        (void)s2PhyPowerOnLocked(ri, ln, reverseOrient);
        if (!s2LinkClksOnLocked()) return false;

        // Enable mainlink & configure link registers (explicitly clear FLUSH_MODE bits [24:23] & STATE_CTRL!)
        volatile uint8_t *dp = gDp.wDp.va;
        mmioWr32(dp, kDpOffLink + kLinkStateCtrl, 0u);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl, 0u);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl, 2u); // MAINLINK_RESET
        IODelay(100);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl, 0u);
        mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl, 1u | 0x02000000u); // ENABLE | FB_BOUNDARY_SEL
        mmioWr32(dp, kDpOffLink + kLinkMainlinkLevels, 0x0a08u);
        const uint32_t cfg = (2u << 13) | (static_cast<uint32_t>(ln - 1u) << 4) | 0x107u |
                             (gDp.dpcd.enhancedFrame ? 0x40u : 0u) |
                             ((gDp.dpcd.raw[13] & 1u) ? 0x400u : 0u);
        mmioWr32(dp, kDpOffLink + kLinkConfigCtrl, cfg);
        mmioWr32(dp, kDpOffLink + kLinkLaneMap, 0xe4u);

        // Configure sink DPCD link parameters
        const DpPllRateCfg &rc = kDpPllRates[ri];
        (void)dpcdWrite1(0x00101u, static_cast<uint8_t>(ln | (gDp.dpcd.enhancedFrame ? 0x80u : 0u)));
        (void)dpcdWrite1(0x00100u, rc.bwCode);
        uint8_t cfg107[2] = { static_cast<uint8_t>(gDp.dpcd.downspread ? 0x10u : 0x00u), 0x01u };
        (void)dpcdWriteBytes(0x00107u, cfg107, 2u);
        if (gDp.dpcd.raw[13] & 1u) (void)dpcdWrite1(0x0010au, 0x01u);

        memset(st, 0, sizeof(st));
        const int tr = s2TrainOnceLocked(ri, ln, st);
        mmioWr32(dp, kDpOffLink + kLinkStateCtrl, 0u);
        (void)dpcdWrite1(0x00102u, 0x00u);

        if (tr == 0) {
            gDp.trainedRateIdx = ri;
            gDp.trainedLanes   = ln;
            gDp.trainTries     = attempt;
            sm8845_usbcon_printf("[dp] s2 train: PASS try=%u %uMbps x%u TPS%u v=%u p=%u (202-207=%02x %02x %02x %02x %02x %02x)\r\n",
                                 attempt, rc.linkKhz / 100u, ln, gDp.trainTps, gDp.trainSwing, gDp.trainPre,
                                 st[0], st[1], st[2], st[3], st[4], st[5]);
            return true;
        }
        sm8845_usbcon_printf("[dp] s2 train: FAIL try=%u stage=%s %uMbps x%u (202-207=%02x %02x %02x %02x %02x %02x)\r\n",
                             attempt, (tr == 1) ? "CR" : "EQ", rc.linkKhz / 100u, ln,
                             st[0], st[1], st[2], st[3], st[4], st[5]);
        if (!dpTrainFallback(tr == 2, st, &ri, maxRateIdx, &ln)) {
            return false;
        }
        IOSleep(2);
    }
    return false;
}

__attribute__((noinline))
bool s2ConfigureStreamLocked(int edidIdx, bool enableTpg) {
    if (edidIdx < 0 || static_cast<uint32_t>(edidIdx) >= gDp.edid.modeCount) return false;
    const DpTimingMode &m = gDp.edid.modes[edidIdx];
    const DpPllRateCfg &rc = kDpPllRates[gDp.trainedRateIdx];

    Pixel0Mnd mnd = {};
    if (!s2PixelClkOnLocked(gDp.trainedRateIdx, m.pclkKhz, &mnd)) return false;

    const DpTuResult tu = calcDpTu(m, rc.bwCode, gDp.trainedLanes);
    uint32_t mvid = 0u, nvid = 0u;
    computeDpMvidNvid(mnd.m, mnd.n, rc.bwCode, false, &mvid, &nvid);

    const uint32_t htot = static_cast<uint32_t>(m.hdisplay) + m.hfp + m.hsync + m.hbp;
    const uint32_t vtot = static_cast<uint32_t>(m.vdisplay) + m.vfp + m.vsync + m.vbp;
    const uint32_t hss  = static_cast<uint32_t>(m.hdisplay) + m.hfp;
    const uint32_t vss  = static_cast<uint32_t>(m.vdisplay) + m.vfp;

    volatile uint8_t *dp = gDp.wDp.va;
    mmioWr32(dp, kDpOffLink + kLinkMainlinkCtrl,
             mmioRd32(dp, kDpOffLink + kLinkMainlinkCtrl) | (3u << 23));
    mmioWr32(dp, kDpOffLink + kLinkMisc0,
             (mmioRd32(dp, kDpOffLink + kLinkMisc0) & ~0xe0u) | 0x21u); // 8 bpc, legacy RGB, sync clock
    mmioWr32(dp, kDpOffLink + kLinkTotalHorVer,  (vtot << 16) | htot);
    mmioWr32(dp, kDpOffLink + kLinkStartHorVer,  ((vtot - vss) << 16) | (htot - hss));
    mmioWr32(dp, kDpOffLink + kLinkSyncWidthPol,
             (m.vsyncNeg ? (1u << 31) : 0u) | (static_cast<uint32_t>(m.vsync) << 16) |
             (m.hsyncNeg ? (1u << 15) : 0u) | static_cast<uint32_t>(m.hsync));
    mmioWr32(dp, kDpOffLink + kLinkActiveHorVer, (static_cast<uint32_t>(m.vdisplay) << 16) | m.hdisplay);
    mmioWr32(dp, kDpOffP0 + kP0IntfConfig, mmioRd32(dp, kDpOffP0 + kP0IntfConfig) & ~0x10u); // widebus=0
    mmioWr32(dp, kDpOffLink + kLinkMvid, mvid);
    mmioWr32(dp, kDpOffLink + kLinkNvid, nvid);
    mmioWr32(dp, kDpOffP0 + kP0CompressionDto, 0u);
    mmioWr32(dp, kDpOffLink + kLinkValidBoundary,  tu.validBoundary);
    mmioWr32(dp, kDpOffLink + kLinkTu,             tu.tuReg);
    mmioWr32(dp, kDpOffLink + kLinkValidBoundary2, tu.validBoundary2);

    if (enableTpg) {
        const uint32_t vstart = (vtot - vss) * htot + (htot - hss);
        const uint32_t vend   = (vtot - (vss - m.vdisplay)) * htot - 1u - (hss - m.hdisplay);
        mmioWr32(dp, kDpOffP0 + kP0HsyncCtl,        (htot << 16) | m.hsync);
        mmioWr32(dp, kDpOffP0 + kP0VsyncPeriodF0,   vtot * htot);
        mmioWr32(dp, kDpOffP0 + kP0VsyncPulseF0,    static_cast<uint32_t>(m.vsync) * htot);
        mmioWr32(dp, kDpOffP0 + kP0VsyncPeriodF1,   0u);
        mmioWr32(dp, kDpOffP0 + kP0VsyncPulseF1,    0u);
        mmioWr32(dp, kDpOffP0 + kP0DisplayHctl,     ((htot - (hss - m.hdisplay) - 1u) << 16) | (htot - hss));
        mmioWr32(dp, kDpOffP0 + kP0ActiveHctl,      0u);
        mmioWr32(dp, kDpOffP0 + kP0DisplayVStartF0, vstart);
        mmioWr32(dp, kDpOffP0 + kP0DisplayVEndF0,   vend);
        for (uint32_t o = 0x30u; o <= 0x48u; o += 4u) {
            if (o != kP0DisplayVEndF0) mmioWr32(dp, kDpOffP0 + o, 0u);
        }
        mmioWr32(dp, kDpOffP0 + kP0HsyncSkew,       0u);
        mmioWr32(dp, kDpOffP0 + kP0TpgMainCtrl,     0x100u); // checkered rectangles
        mmioWr32(dp, kDpOffP0 + kP0TpgCfgCtrl,      0x05u);  // 8bpc RGB
        mmioWr32(dp, kDpOffP0 + kP0BistEn,          1u);
        mmioWr32(dp, kDpOffP0 + kP0TimingEngineEn,  1u);
        gDp.tpgOn = true;
    } else {
        mmioWr32(dp, kDpOffP0 + kP0TpgMainCtrl,    0u);
        mmioWr32(dp, kDpOffP0 + kP0BistEn,         0u);
        mmioWr32(dp, kDpOffP0 + kP0TimingEngineEn, 0u);
        gDp.tpgOn = false;
    }

    mmioWr32(dp, kDpOffLink + kLinkStateCtrl, 0x80u); // SEND_VIDEO
    const bool rdy = waitIntr2Bit(kDpIntr2ReadyVideo, 200u);
    const bool mlRdy = waitBits(dp, kDpOffLink + kLinkMainlinkReady, 1u, 1u, 10000u, 200u);

    gDp.chosenEdidIdx = edidIdx;
    gDp.lastLinkChangeMs = dpNowMs();
    __atomic_store_n(&gDp.s2Active, 1u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dp] s2 stream: %ux%u@%u.%03u pclk=%ukHz mvid=0x%x nvid=0x%x tu=0x%x vb=0x%08x vb2=0x%08x tpg=%u rdy=%u ml=0x%08x\r\n",
                         m.hdisplay, m.vdisplay, m.vrefreshMhz / 1000u, m.vrefreshMhz % 1000u, m.pclkKhz,
                         mvid, nvid, tu.tuReg, tu.validBoundary, tu.validBoundary2,
                         enableTpg ? 1u : 0u, rdy ? 1u : 0u,
                         mmioRd32(dp, kDpOffLink + kLinkMainlinkReady));
    (void)mlRdy;
    return true;
}

__attribute__((noinline))
void s2TeardownLocked(const char *reason) {
    s2AudioOffLocked(reason);
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u && !gDp.linkClkOn && !gDp.pixelClkOn) {
        return;
    }
    if (gDp.wDp.va && gDp.linkClkOn) {
        if (gDp.pixelClkOn) {
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TpgMainCtrl,    0u);
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0BistEn,         0u);
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TimingEngineEn, 0u);
        }
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0x100u); // PUSH_IDLE
        (void)waitIntr2Bit(kDpIntr2IdleSent, 30u);
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0u);
        // Clear ENABLE + FLUSH_MODE_SDE_PERIPH_UPDATE (bits [24:23]) and pulse DP_SW_RESET
        // while link_clk is still running (`msm_dp_ctrl_off_link`), then restore AUX if S1 stays up.
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl, 0u);
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl, 2u);
        IODelay(200);
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl, 0u);
        mmioWr32(gDp.wDp.va, kDpOffAhb + kDpSwReset, 1u);
        IOSleep(1);
        mmioWr32(gDp.wDp.va, kDpOffAhb + kDpSwReset, 0u);
        if (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) {
            mmioWr32(gDp.wDp.va, kDpOffAux + kAuxTimeoutCount, 0xffffu);
            mmioWr32(gDp.wDp.va, kDpOffAux + kAuxLimits, 0xffffu);
            mmioWr32(gDp.wDp.va, kDpOffAux + kAuxCtrl, (gDp.prevAuxCtrl & ~kAuxCtrlReset) | kAuxCtrlEnable);
        }
    }
    s2PixelClkOffLocked();
    s2LinkClksOffLocked();
    if (gDp.wQmp.va) {
        // Keep AUX powered (0x67) if S1 remains active, else S1 teardown powers PHY down (0x02)
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl,
                 (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) ? 0x67u : 0x02u);
    }
    gDp.tpgOn = false;
    gDp.pllLocked = false;
    __atomic_store_n(&gDp.dpuStreamOn, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDp.s2Active, 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dp] s2: teardown (%s)\r\n", reason ? reason : "-");
}

__attribute__((noinline))
bool s2BringupLocked(const char *why) {
    if (!gDp.dpcd.valid || !gDp.edid.valid || gDp.edid.modeCount == 0u) {
        setStage("s2-no-edid");
        return false;
    }
    // Check optional branch downstream TMDS clock cap (DPCD 0x080)
    gDp.tmdsMaxKhz = 0u;
    if (gDp.dpcd.raw[5] & 0x01u) {
        memset(gDp.dpcdBranch, 0, sizeof(gDp.dpcdBranch));
        if (auxTry(true, true, false, 0x00080u, gDp.dpcdBranch, 4u, 6u) == 0u) {
            const uint8_t dt = gDp.dpcdBranch[0] & 0x07u;
            if ((gDp.dpcd.raw[5] & 0x10u) && (dt == 2u || dt == 3u) && gDp.dpcdBranch[1] != 0u) {
                gDp.tmdsMaxKhz = static_cast<uint32_t>(gDp.dpcdBranch[1]) * 2500u;
            }
        }
    }

    int maxRi = findDpPllRateIndex(gDp.dpcd.maxBwCode);
    if (maxRi < 0) maxRi = 1; // fallback HBR
    uint8_t maxLanes = gDp.dpcd.maxLanes;
    if (gDp.panMode != 1u && maxLanes > 2u) maxLanes = 2u; // Pin D / USB3+DP 2-lane combo
    if (maxLanes == 0u) maxLanes = 2u;

    const uint32_t maxW = opd2515_dpout_max_width();
    const int bestIdx = pickBestDpMode(gDp.edid, kDpPllRates[maxRi].bwCode, maxLanes, maxW, gDp.tmdsMaxKhz);
    if (bestIdx < 0) {
        setStage("s2-no-mode");
        sm8845_usbcon_printf("[dp] s2: no fitting mode (maxW=%u maxBw=0x%02x ln=%u tmds=%u)\r\n",
                             maxW, kDpPllRates[maxRi].bwCode, maxLanes, gDp.tmdsMaxKhz);
        return false;
    }

    const int startRi = pickMinRateIdxForMode(gDp.edid.modes[bestIdx].pclkKhz, maxRi, maxLanes);
    const bool rev = (gDp.panOrient == 2u);
    sm8845_usbcon_printf("[dp] s2: start (%s) mode=%ux%u@%u startRi=%d maxRi=%d ln=%u rev=%u tmds=%u\r\n",
                         why ? why : "-",
                         gDp.edid.modes[bestIdx].hdisplay, gDp.edid.modes[bestIdx].vdisplay,
                         gDp.edid.modes[bestIdx].vrefreshMhz / 1000u,
                         startRi, maxRi, maxLanes, rev ? 1u : 0u, gDp.tmdsMaxKhz);

    if (!s2TrainLinkLocked(startRi, maxRi, maxLanes, rev)) {
        setStage("s2-train-fail");
        s2TeardownLocked("train-fail");
        return false;
    }

    // Re-pick mode in case training fell back to a lower rate or lane count
    int useIdx = bestIdx;
    const DpPllRateCfg &trainedRc = kDpPllRates[gDp.trainedRateIdx];
    if (!dpModeFitsAll(gDp.edid.modes[useIdx], gDp.edid, trainedRc.bwCode, gDp.trainedLanes, maxW, gDp.tmdsMaxKhz)) {
        useIdx = pickBestDpMode(gDp.edid, trainedRc.bwCode, gDp.trainedLanes, maxW, gDp.tmdsMaxKhz);
        if (useIdx < 0) {
            setStage("s2-fallback-nomode");
            s2TeardownLocked("fallback-nomode");
            return false;
        }
    }

    if (!s2ConfigureStreamLocked(useIdx, true)) {
        setStage("s2-stream-fail");
        s2TeardownLocked("stream-fail");
        return false;
    }
    setStage("s2-tpg-ok");
    publishLinkLocked(true, "s2-up");
    return true;
}

// ---- S1 Teardown / Undo (restores saved clocks/PHY/WAS4783 SBU bits cleanly) ----
__attribute__((noinline))
void s1TeardownLocked(const char *reason) {
    const bool wasActive = (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) ||
                           gDp.sbuEnabled || gDp.savedAuxCtrl || gDp.savedQmpCom ||
                           gDp.savedGccAux || gDp.savedDispAuxClk;
    if (!wasActive) return;

    if (gDp.savedAuxCtrl && gDp.wDp.va) {
        mmioWr32(gDp.wDp.va, kDpOffAux + kAuxCtrl, gDp.prevAuxCtrl & ~kAuxCtrlEnable);
        mmioWr32(gDp.wDp.va, kDpOffAux + kAuxTimeoutCount, gDp.prevAuxTimeout);
        mmioWr32(gDp.wDp.va, kDpOffAux + kAuxLimits, gDp.prevAuxLimits);
        gDp.savedAuxCtrl = false;
    }
    if (gDp.wQmp.va && gDp.savedQmpCom) {
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntMask, 0x00u);
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl, 0x02u);
        if (!opd2515_usb_is_ss_host_active()) {
            mmioWr32(gDp.wQmp.va, kQmpOffCom + kComPhyModeCtrl, gDp.prevComMode);
            mmioWr32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl, gDp.prevComOvrd);
        }
        gDp.savedQmpCom = false;
    }
    if (gDp.sbuEnabled) {
        uint8_t st1 = 0u;
        (void)opd2515_was4783_set_dp_aux(0, 0, &st1);
        gDp.sbuEnabled = false;
        gDp.wasSt1 = st1;
    }
    if (gDp.savedDispAuxClk && gDp.wDispcc.va) {
        if ((gDp.prevDispAuxCbcr & kCbcrEnableBit) == 0u) {
            mmioWr32(gDp.wDispcc.va, kCcDptx0AuxCbcr, gDp.prevDispAuxCbcr);
        }
        gDp.savedDispAuxClk = false;
    }
    if (gDp.savedGccAux && gDp.wGccUsb3.va && gDp.wTcsr.va) {
        if (!opd2515_usb_is_ss_host_active()) {
            if ((gDp.prevGccAuxCbcr & kCbcrEnableBit) == 0u) {
                mmioWr32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu), gDp.prevGccAuxCbcr);
            }
            if ((gDp.prevGccComAuxCbcr & kCbcrEnableBit) == 0u) {
                mmioWr32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu), gDp.prevGccComAuxCbcr);
            }
        }
        gDp.savedGccAux = false;
    }
    __atomic_store_n(&gDp.s1Active, 0u, __ATOMIC_RELEASE);
    setStage(reason ? reason : "teardown");
    sm8845_usbcon_printf("[dp] s1: teardown (%s)\r\n", reason ? reason : "-");
}

// ---- S1 Bringup: Clocks -> QMP COM -> WAS4783 SBU -> DP AUX Init -> DPCD + EDID ----
__attribute__((noinline))
bool s1RunProbeLocked(bool reverseOrient, bool comboTwoLane, const char *why) {
    if (!ensureWindows()) {
        setStage("mmap-fail");
        sm8845_usbcon_printf("[dp] s1: MMIO map failed\r\n");
        return false;
    }

    memset(gDp.dpcdRaw, 0, sizeof(gDp.dpcdRaw));
    memset(gDp.dpcdExt, 0, sizeof(gDp.dpcdExt));
    memset(gDp.dpcdLinkSt, 0, sizeof(gDp.dpcdLinkSt));
    memset(gDp.edidBuf, 0, sizeof(gDp.edidBuf));
    gDp.dpcd = {};
    memset(&gDp.edid, 0, sizeof(gDp.edid));
    gDp.edidLen = 0u;
    gDp.haveExtCaps = false;
    gDp.haveLinkSt = false;

    const uint32_t mdssGdsc = mmioRd32(gDp.wDispcc.va, kCcMdssGdsc);
    const uint32_t ccAhb    = mmioRd32(gDp.wDispcc.va, kCcAhbCbcr);
    if ((mdssGdsc & kGdscPwrOnBit) == 0u || (ccAhb & kCbcrClkOffBit) != 0u) {
        setStage("mdss-off");
        sm8845_usbcon_printf("[dp] s1: refused (mdss_gdsc=0x%08x ahb=0x%08x)\r\n", mdssGdsc, ccAhb);
        return false;
    }
    if (!gDp.savedDispAuxClk) {
        gDp.prevDispAuxCbcr   = mmioRd32(gDp.wDispcc.va, kCcDptx0AuxCbcr);
        gDp.prevDispAuxRcgCfg = mmioRd32(gDp.wDispcc.va, kCcDptx0AuxRcg + 4u);
        gDp.savedDispAuxClk   = true;
    }
    if ((gDp.prevDispAuxRcgCfg & 0x700u) != 0u) {
        mmioWr32(gDp.wDispcc.va, kCcDptx0AuxRcg + 4u, 0u);
        mmioWr32(gDp.wDispcc.va, kCcDptx0AuxRcg, kRcgCmdUpdate);
        (void)waitBits(gDp.wDispcc.va, kCcDptx0AuxRcg, kRcgCmdUpdate, 0u, 1000u, 10u);
    }
    mmioWr32(gDp.wDispcc.va, kCcDptx0AuxCbcr, mmioRd32(gDp.wDispcc.va, kCcDptx0AuxCbcr) | kCbcrEnableBit);
    if (!waitCbcrOn(gDp.wDispcc.va, kCcDptx0AuxCbcr)) {
        setStage("aux-clk-off");
        s1TeardownLocked("aux-clk-fail");
        return false;
    }

    const uint32_t phyGdsc = mmioRd32(gDp.wGccPhy.va, static_cast<uint32_t>(kGccUsb3PhyGdsc & 0xfffu));
    if ((phyGdsc & kGdscPwrOnBit) == 0u) {
        setStage("phy-gdsc-off");
        s1TeardownLocked("phy-gdsc-off");
        return false;
    }
    if (!gDp.savedGccAux) {
        gDp.prevGccAuxCbcr    = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu));
        gDp.prevGccComAuxCbcr = mmioRd32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu));
        gDp.prevTcsrClkref    = mmioRd32(gDp.wTcsr.va, static_cast<uint32_t>(kTcsrUsb3Clkref & 0xfffu));
        gDp.savedGccAux       = true;
    }
    mmioWr32(gDp.wTcsr.va, static_cast<uint32_t>(kTcsrUsb3Clkref & 0xfffu), gDp.prevTcsrClkref | 1u);
    mmioWr32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu), gDp.prevGccAuxCbcr | kCbcrEnableBit);
    mmioWr32(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu), gDp.prevGccComAuxCbcr | kCbcrEnableBit);
    (void)waitCbcrOn(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3AuxCbcr & 0xfffu));
    (void)waitCbcrOn(gDp.wGccUsb3.va, static_cast<uint32_t>(kGccUsb3ComAuxCbcr & 0xfffu));

    if (!gDp.savedQmpCom) {
        gDp.prevComMode  = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComPhyModeCtrl);
        gDp.prevComPd    = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComPwrDownCtrl);
        gDp.prevComTypec = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComTypecCtrl);
        gDp.prevComOvrd  = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl);
        gDp.savedQmpCom  = true;
    }
    const bool usb3Live = (opd2515_usb_is_ss_host_active() != 0);
    const QmpComPlan cplan = planQmpComForDp(gDp.prevComMode, comboTwoLane, reverseOrient, usb3Live);
    mmioWr32(gDp.wQmp.va, kQmpOffCom + kComPwrDownCtrl, 0x01u);
    if (cplan.needComReset) {
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl, 0x0au);
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComPhyModeCtrl, cplan.modeCtrl);
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComSwReset, 0x01u);
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComTypecCtrl, cplan.typecCtrl);
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComSwiCtrl, 0x00u);
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComSwReset, 0x00u);
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl, 0x00u);
    } else {
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComTypecCtrl, cplan.typecCtrl);
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComPhyModeCtrl, cplan.modeCtrl);
        const uint32_t curOvrd = mmioRd32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl);
        mmioWr32(gDp.wQmp.va, kQmpOffCom + kComResetOvrdCtrl, curOvrd & ~cplan.resetOvrdMaskClear);
    }

    uint8_t st1 = 0u;
    const int sbuRc = opd2515_was4783_set_dp_aux(1, reverseOrient ? 1 : 0, &st1);
    gDp.wasSt1 = st1;
    if (sbuRc != 0) {
        setStage("sbu-fail");
        sm8845_usbcon_printf("[dp] s1: WAS4783 SBU enable failed rc=%d st1=0x%02x (rev=%u)\r\n",
                             sbuRc, st1, reverseOrient ? 1u : 0u);
        s1TeardownLocked("sbu-fail");
        return false;
    }
    gDp.sbuEnabled = true;
    gDp.sbuReverse = reverseOrient;

    if (!gDp.savedAuxCtrl) {
        gDp.prevAuxCtrl    = mmioRd32(gDp.wDp.va, kDpOffAux + kAuxCtrl);
        gDp.prevAuxTimeout = mmioRd32(gDp.wDp.va, kDpOffAux + kAuxTimeoutCount);
        gDp.prevAuxLimits  = mmioRd32(gDp.wDp.va, kDpOffAux + kAuxLimits);
        gDp.savedAuxCtrl   = true;
    }
    mmioWr32(gDp.wDp.va, kDpOffAhb + kDpSwReset, 1u);
    IODelay(1000);
    mmioWr32(gDp.wDp.va, kDpOffAhb + kDpSwReset, 0u);
    mmioWr32(gDp.wDp.va, kDpOffAux + kAuxTimeoutCount, 0xffffu);
    mmioWr32(gDp.wDp.va, kDpOffAux + kAuxLimits, 0xffffu);
    mmioWr32(gDp.wDp.va, kDpOffAux + kAuxCtrl, (gDp.prevAuxCtrl & ~kAuxCtrlReset) | kAuxCtrlEnable);

    mmioWr32(gDp.wDp.va, kDpOffAhb + kDpPhyCtrl, 0x05u);
    IODelay(1000);
    mmioWr32(gDp.wDp.va, kDpOffAhb + kDpPhyCtrl, 0x00u);

    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl, 0x67u);
    mmioWr32(gDp.wQmp.va, kQmpOffDpPll + kSerdesBiasEn, 0x17u);
    for (uint32_t i = 0u; i < 10u; ++i) {
        mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxCfg0 + i * 4u, kAuxCfgSettings[i]);
    }
    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntMask, 0x1fu);
    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntClear, 0x1fu);
    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntClear, 0x9fu);
    mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntClear, 0x00u);
    IOSleep(2);

    __atomic_store_n(&gDp.s1Active, 1u, __ATOMIC_RELEASE);
    const uint32_t hwv = mmioRd32(gDp.wDp.va, kDpOffAhb + kDpHwVersion);
    sm8845_usbcon_printf("[dp] s1: AUX ready (%s rev=%u combo=%u usb3=%u st1=0x%02x hwver=0x%08x)\r\n",
                         why ? why : "-", reverseOrient ? 1u : 0u, comboTwoLane ? 1u : 0u,
                         usb3Live ? 1u : 0u, st1, hwv);

    uint8_t probe1 = 0u;
    (void)auxTry(true, true, false, 0x00102u, &probe1, 1u, 16u);
    const uint32_t rcCap = auxTry(true, true, false, 0x00000u, gDp.dpcdRaw, 16u, 16u);
    if (rcCap != 0u) {
        setStage("dpcd-fail");
        sm8845_usbcon_printf("[dp] s1: DPCD 0x000 read FAILED rc=0x%08x intr=0x%08x phyInt=0x%x\r\n",
                             rcCap, gDp.auxLastIntr, gDp.auxLastPhyInt);
        return false;
    }
    gDp.dpcd = parseDpcdCaps(gDp.dpcdRaw);
    if (gDp.dpcd.extCapsPresent) {
        if (auxTry(true, true, false, 0x02200u, gDp.dpcdExt, 16u, 8u) == 0u) {
            gDp.haveExtCaps = true;
            const DpcdCaps ext = parseDpcdCaps(gDp.dpcdExt);
            if (ext.valid) gDp.dpcd = ext;
        }
    }
    if (auxTry(true, true, false, 0x00200u, gDp.dpcdLinkSt, 8u, 8u) == 0u) {
        gDp.haveLinkSt = true;
    }
    sm8845_usbcon_printf("[dp] s1: DPCD OK rev=0x%02x maxBw=0x%02x maxLn=%u enh=%u tps3=%u tps4=%u ext=%u sinkCnt=0x%02x\r\n",
                         gDp.dpcd.rev, gDp.dpcd.maxBwCode, gDp.dpcd.maxLanes,
                         gDp.dpcd.enhancedFrame ? 1u : 0u, gDp.dpcd.tps3Supported ? 1u : 0u,
                         gDp.dpcd.tps4Supported ? 1u : 0u, gDp.haveExtCaps ? 1u : 0u,
                         gDp.haveLinkSt ? gDp.dpcdLinkSt[0] : 0u);

    uint8_t offByte = 0x00u;
    bool edidOk = (auxTry(false, false, true, 0x50u, &offByte, 1u, 8u) == 0u);
    for (uint32_t blk = 0u; edidOk && blk < 8u; ++blk) {
        if (auxTry(false, true, blk < 7u, 0x50u, gDp.edidBuf + blk * 16u, 16u, 8u) != 0u) edidOk = false;
    }
    if (edidOk) {
        gDp.edidLen = 128u;
        if (gDp.edidBuf[126] >= 1u) {
            offByte = 0x80u;
            bool extOk = (auxTry(false, false, true, 0x50u, &offByte, 1u, 8u) == 0u);
            for (uint32_t blk = 0u; extOk && blk < 8u; ++blk) {
                if (auxTry(false, true, blk < 7u, 0x50u, gDp.edidBuf + 128u + blk * 16u, 16u, 8u) != 0u) extOk = false;
            }
            if (extOk) gDp.edidLen = 256u;
        }
    }
    parseEdidInto(gDp.edidBuf, gDp.edidLen, &gDp.edid);
    if (gDp.edid.valid) {
        setStage("edid-ok");
        const uint32_t pw = gDp.edid.modeCount ? gDp.edid.modes[0].hdisplay : 0u;
        const uint32_t ph = gDp.edid.modeCount ? gDp.edid.modes[0].vdisplay : 0u;
        const uint32_t hz = gDp.edid.modeCount ? (gDp.edid.modes[0].vrefreshMhz / 1000u) : 0u;
        sm8845_usbcon_printf("[dp] s1: EDID OK (%uB) mfg=%s prod=0x%04x name='%s' %ux%umm ext=%u(%u) audio=%u modes=%u pref=%ux%u@%uHz\r\n",
                             gDp.edidLen, gDp.edid.mfg, gDp.edid.productCode, gDp.edid.name,
                             gDp.edid.widthMm, gDp.edid.heightMm, gDp.edid.extCount,
                             gDp.edid.extValid ? 1u : 0u, gDp.edid.basicAudio ? 1u : 0u,
                             gDp.edid.modeCount, pw, ph, hz);
        return true;
    }
    setStage("edid-fail");
    sm8845_usbcon_printf("[dp] s1: EDID FAILED len=%u rc=0x%08x\r\n", gDp.edidLen, gDp.auxLastErr);
    return false;
}

// ---- Unified Reconcile State Machine (0=OFF, 1=S1, 2=S2a TPG, 3=S2b DPU bars, 4=S3 macOS) ----
__attribute__((noinline))
void reconcileLocked(const char *why) {
    const int32_t mode   = __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
    const bool asleep    = (__atomic_load_n(&gDp.screenOff, __ATOMIC_ACQUIRE) != 0u);
    const bool plugged   = (gDp.panOrient != 0u && gDp.panPin != 0u && gDp.panHpd);
    const bool rev       = (gDp.panOrient == 2u);
    const bool combo     = (gDp.panMode != 1u);

    if (mode <= 0 || asleep || !plugged) {
        // Transient HPD bounce guard during/right after our own link/stream change
        if (mode > 0 && !asleep && gDp.panOrient != 0u && gDp.panPin != 0u && !gDp.panHpd &&
            __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u) {
            const uint64_t now = dpNowMs();
            if (now >= gDp.lastLinkChangeMs && (now - gDp.lastLinkChangeMs) < 2500ULL) {
                IOLockUnlock(gDp.lock);
                IOSleep(300);
                IOLockLock(gDp.lock);
                if (gDp.panHpd) {
                    sm8845_usbcon_printf("[dp] transient HPD low debounced\r\n");
                    return;
                }
            }
        }
        stopDpuAndWaitLocked(asleep ? "sleep" : why);
        s2TeardownLocked(asleep ? "sleep" : why);
        if (!asleep) s1TeardownLocked(why);
        else         setStage("sleep");
        return;
    }

    // If orientation changed while active, do a clean full rebuild
    if (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u && gDp.sbuReverse != rev) {
        stopDpuAndWaitLocked("orient-chg");
        s2TeardownLocked("orient-chg");
        s1TeardownLocked("orient-chg");
    }

    // Step 1: Ensure S1 (AUX + DPCD + EDID)
    if (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) == 0u || !gDp.edid.valid) {
        if (!s1RunProbeLocked(rev, combo, why)) return;
    }
    if (mode == 1) {
        stopDpuAndWaitLocked("mode=1");
        s2TeardownLocked("mode=1");
        setStage("edid-ok");
        return;
    }

    // Step 2: Ensure S2a (PLL + Link Training + Stream)
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u) {
        if (!s2BringupLocked(why)) return;
    }

    // Step 3: Route stream to TPG (mode=2), DPU RAM bars (mode=3), or macOS dual display (mode=4)
    if (mode == 2) {
        if (opd2515_dpout_is_hw_on() || __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) != 0u) {
            stopDpuAndWaitLocked("mode=2");
            (void)s2ConfigureStreamLocked(gDp.chosenEdidIdx, true);
            publishLinkLocked(true, "mode=2-tpg");
        } else {
            opd2515_dpout_set_want(0u);
        }
        setStage("s2-tpg-ok");
    } else if (mode == 3) {
        opd2515_dpout_set_want(2u); // DPU RAM 8-color-bar test pattern
        if (!gDp.lk.up) publishLinkLocked(true, "mode=3");
        setStage("s2b-dpu-bars");
    } else if (mode >= 4) {
        opd2515_dpout_set_want(1u); // Native macOS 27.3 dual display
        if (!gDp.lk.up) publishLinkLocked(true, "mode=4");
        setStage("s3-macos");
    }
}

__attribute__((noinline))
void applyPendingModeSwitchLocked() {
    const int32_t req = __atomic_exchange_n(&gDp.pendingEdidMode, -1, __ATOMIC_ACQ_REL);
    if (req < 0 || static_cast<uint32_t>(req) >= gDp.edid.modeCount) return;
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) == 0u) return;
    if (req == gDp.chosenEdidIdx) return;

    sm8845_usbcon_printf("[dp] mode switch: %d -> %d (%ux%u@%u)\r\n",
                         gDp.chosenEdidIdx, req,
                         gDp.edid.modes[req].hdisplay, gDp.edid.modes[req].vdisplay,
                         gDp.edid.modes[req].vrefreshMhz / 1000u);

    // Unpublish first so DP audio + DPU tear down cleanly BEFORE mode/rate switch
    s2AudioOffLocked("mode-switch");
    publishLinkLocked(false, "mode-switch");
    for (uint32_t i = 0u; i < 60u; ++i) {
        if (!opd2515_dpout_is_hw_on() && __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) == 0u) break;
        IOSleep(10);
    }

    const DpTimingMode &nm = gDp.edid.modes[req];
    const DpPllRateCfg &curRc = kDpPllRates[gDp.trainedRateIdx];
    if (!dpModeFitsLink(nm.pclkKhz, curRc.bwCode, gDp.trainedLanes, 24u)) {
        int maxRi = findDpPllRateIndex(gDp.dpcd.maxBwCode);
        if (maxRi < 0) maxRi = 1;
        const int needRi = pickMinRateIdxForMode(nm.pclkKhz, maxRi, gDp.trainedLanes);
        s2TeardownLocked("retrain-mode");
        if (!s2TrainLinkLocked(needRi, maxRi, gDp.trainedLanes, gDp.panOrient == 2u)) {
            setStage("s2-retrain-fail");
            return;
        }
    }
    if (s2ConfigureStreamLocked(req, true)) {
        publishLinkLocked(true, "mode-switched");
    }
}

__attribute__((noinline))
void dumpStatus() {
    opd2515_dp_format_status(gDp.statusTmp, static_cast<uint32_t>(sizeof(gDp.statusTmp)));
    sm8845_usbcon_printf("[dp] %s\r\n", gDp.statusTmp);
}

void onDpWork(thread_call_param_t, thread_call_param_t) {
    for (;;) {
        const uint32_t mask = __atomic_exchange_n(&gDp.pendingCmd, 0u, __ATOMIC_ACQ_REL);
        if (mask == 0u) break;
        if (mask & kDpCmdRegs) dumpRegsRo();
        if (mask & kDpCmdSbuRead) {
            uint8_t r00 = 0, r04 = 0, r05 = 0, r06 = 0, r07 = 0;
            const int rc = opd2515_was4783_read_regs(&r00, &r04, &r05, &r06, &r07);
            sm8845_usbcon_printf("[dp] sbu: rc=%d id=0x%02x en=0x%02x sel=0x%02x st0=0x%02x st1=0x%02x\r\n",
                                 rc, r00, r04, r05, r06, r07);
        }
        if (mask & (kDpCmdSbuNorm | kDpCmdSbuRev | kDpCmdSbuOff)) {
            const int en  = (mask & kDpCmdSbuOff) ? 0 : 1;
            const int rev = (mask & kDpCmdSbuRev) ? 1 : 0;
            uint8_t st1 = 0u;
            const int rc = opd2515_was4783_set_dp_aux(en, rev, &st1);
            sm8845_usbcon_printf("[dp] sbu: set en=%d rev=%d -> rc=%d st1=0x%02x\r\n", en, rev, rc, st1);
        }
        if (mask & kDpCmdRetrain) {
            IOLockLock(gDp.lock);
            stopDpuAndWaitLocked("retrain");
            s2TeardownLocked("retrain");
            s1TeardownLocked("retrain");
            reconcileLocked("retrain");
            IOLockUnlock(gDp.lock);
        } else if (mask & kDpCmdReconcile) {
            IOLockLock(gDp.lock);
            reconcileLocked("reconcile");
            IOLockUnlock(gDp.lock);
        }
        if (mask & kDpCmdSetMode) {
            IOLockLock(gDp.lock);
            applyPendingModeSwitchLocked();
            IOLockUnlock(gDp.lock);
        }
        if (mask & kDpCmdAudioUp) {
            IOLockLock(gDp.lock);
            s2AudioOnLocked("stream-on");
            IOLockUnlock(gDp.lock);
        }
        if (mask & kDpCmdStatus) dumpStatus();
    }
}

void queueDpCmd(uint32_t bits) {
    __atomic_fetch_or(&gDp.pendingCmd, bits, __ATOMIC_ACQ_REL);
    if (gDp.workCall) thread_call_enter(gDp.workCall);
}

void dpResetHook(void) {
    if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u && gDp.wDp.va) {
        if (gDp.pixelClkOn) {
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TpgMainCtrl,    0u);
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0BistEn,         0u);
            mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TimingEngineEn, 0u);
        }
        if (gDp.linkClkOn) {
            mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0x100u);
            mmioWr32(gDp.wDp.va, kDpOffLink + kLinkMainlinkCtrl, 0u);
        }
        __atomic_store_n(&gDp.s2Active, 0u, __ATOMIC_RELEASE);
    }
    if (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) {
        if (gDp.wDp.va) mmioWr32(gDp.wDp.va, kDpOffAux + kAuxCtrl, 0u);
        if (gDp.wQmp.va) {
            mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyAuxIntMask, 0x00u);
            mmioWr32(gDp.wQmp.va, kQmpOffDpPhy + kPhyPdCtl, 0x02u);
        }
        __atomic_store_n(&gDp.s1Active, 0u, __ATOMIC_RELEASE);
    }
}

int cmdDp(const char *line) {
    if (!line || strncmp(line, "dp", 2) != 0) return 0;
    const char *arg = line + 2;
    if (*arg != '\0' && *arg != ' ') return 0;
    while (*arg == ' ') ++arg;

    if (*arg == '\0' || strcmp(arg, "status") == 0) queueDpCmd(kDpCmdStatus);
    else if (strcmp(arg, "regs") == 0) queueDpCmd(kDpCmdRegs);
    else if (strcmp(arg, "sbu") == 0 || strcmp(arg, "sbu status") == 0) queueDpCmd(kDpCmdSbuRead);
    else if (strcmp(arg, "sbu norm") == 0) queueDpCmd(kDpCmdSbuNorm);
    else if (strcmp(arg, "sbu rev") == 0) queueDpCmd(kDpCmdSbuRev);
    else if (strcmp(arg, "sbu off") == 0) queueDpCmd(kDpCmdSbuOff);
    else if (strcmp(arg, "aux") == 0 || strcmp(arg, "edid") == 0 || strcmp(arg, "retrain") == 0) {
        queueDpCmd(kDpCmdRetrain);
    } else if (strcmp(arg, "off") == 0 || strcmp(arg, "enable 0") == 0 || strcmp(arg, "enable off") == 0) {
        (void)opd2515_dp_set_enable_mode(0);
    } else if (strcmp(arg, "enable 1") == 0 || strcmp(arg, "s1") == 0) {
        (void)opd2515_dp_set_enable_mode(1);
    } else if (strcmp(arg, "enable 2") == 0 || strcmp(arg, "tpg") == 0 || strcmp(arg, "s2") == 0) {
        (void)opd2515_dp_set_enable_mode(2);
    } else if (strcmp(arg, "enable 3") == 0 || strcmp(arg, "bars") == 0) {
        (void)opd2515_dp_set_enable_mode(3);
    } else if (strcmp(arg, "enable 4") == 0 || strcmp(arg, "on") == 0 || strcmp(arg, "s3") == 0) {
        (void)opd2515_dp_set_enable_mode(4);
    } else {
        sm8845_usbcon_printf("[dp] usage: dp <status|regs|sbu [status|norm|rev|off]|retrain|enable <0..4>>\r\n");
    }
    return 1;
}

} // namespace

extern "C" void opd2515_dp_init(void) {
    if (gDp.inited) return;
    gDp.inited = true;
    gDp.enableMode = 4; // Plug-and-play S3 native macOS dual display (0 boot MMIO/I2C writes until PAN HPD=1)
    gDp.trainedRateIdx = -1;
    gDp.chosenEdidIdx = -1;
    gDp.pendingEdidMode = -1;
    setStage("idle");
    gDp.lock = IOLockAlloc();
    gDp.streamLock = IOLockAlloc();
    gDp.workCall = thread_call_allocate(onDpWork, nullptr);
    if (!gDp.lock || !gDp.streamLock || !gDp.workCall) return;
    sm8845_usbcon_register_reset_hook(dpResetHook);
    sm8845_usbcon_register_cmd(cmdDp);
}

extern "C" void opd2515_dp_on_altmode(uint8_t portIndex, uint8_t orient, uint8_t mux,
                                      uint8_t pin, uint8_t mode, int hpdHigh, int hpdIrq) {
    if (!gDp.inited || !gDp.lock) return;
    IOLockLock(gDp.lock);
    const bool prevHpd    = gDp.panHpd;
    const uint8_t prevPin = gDp.panPin;
    const uint8_t prevOri = gDp.panOrient;
    gDp.panPort   = portIndex;
    gDp.panOrient = orient;
    gDp.panMux    = mux;
    gDp.panPin    = pin;
    gDp.panMode   = mode;
    gDp.panHpd    = (hpdHigh != 0);
    gDp.panIrq    = (hpdIrq != 0);
    gDp.panRxCnt++;
    const int32_t enMode = __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
    const bool isActive  = (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u);
    const bool s2Up      = (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u);
    IOLockUnlock(gDp.lock);

    if (enMode <= 0) return;

    if (orient == 0u || pin == 0u || hpdHigh == 0) {
        if (isActive || prevHpd) queueDpCmd(kDpCmdReconcile);
    } else if (!isActive || (enMode >= 2 && !s2Up) || !prevHpd || pin != prevPin || orient != prevOri) {
        queueDpCmd(kDpCmdReconcile);
    }
}

extern "C" int opd2515_dp_is_active(void) {
    if (!gDp.inited) return 0;
    return (__atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE) != 0u) ||
           (gDp.panPin != 0u && gDp.panOrient != 0u) ? 1 : 0;
}

extern "C" int opd2515_dp_wants_4lane(void) {
    if (!gDp.inited) return 0;
    return (gDp.panPin != 0u && gDp.panMode == 1u) ? 1 : 0;
}

extern "C" int opd2515_dp_get_enable_mode(void) {
    return __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
}

extern "C" int opd2515_dp_set_enable_mode(int mode) {
    if (!gDp.inited || !gDp.lock) return -1;
    if (mode < 0 || mode > 4) return -1;
    __atomic_store_n(&gDp.enableMode, mode, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[dp] enable=%d\r\n", mode);
    queueDpCmd(kDpCmdReconcile);
    return 0;
}

extern "C" void opd2515_dp_set_screen_off(int off) {
    if (!gDp.inited || !gDp.lock) return;
    const uint32_t want = off ? 1u : 0u;
    const uint32_t prev = __atomic_exchange_n(&gDp.screenOff, want, __ATOMIC_ACQ_REL);
    if (prev == want) return;
    if (want) {
        if (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE) != 0u) {
            queueDpCmd(kDpCmdReconcile);
        }
    } else if (__atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE) > 0 &&
               gDp.panOrient != 0u && gDp.panPin != 0u && gDp.panHpd) {
        queueDpCmd(kDpCmdReconcile);
    }
}

extern "C" bool opd2515_dp_get_link(struct Opd2515DpLink *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!gDp.inited) return false;
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint32_t g0 = __atomic_load_n(&gDp.lkGen, __ATOMIC_ACQUIRE);
        if (g0 & 1u) { IODelay(10); continue; }
        memcpy(out, &gDp.lk, sizeof(*out));
        __asm__ volatile("dmb ish" ::: "memory");
        if (__atomic_load_n(&gDp.lkGen, __ATOMIC_ACQUIRE) == g0) return true;
    }
    memset(out, 0, sizeof(*out));
    return false;
}

extern "C" int opd2515_dp_set_mode(uint32_t index) {
    if (!gDp.inited) return -1;
    uint32_t up = 0u, n = 0u;
    uint8_t edidIdx = 0xffu;
    for (uint32_t i = 0u; i < 64u; ++i) {
        const uint32_t g0 = __atomic_load_n(&gDp.lkGen, __ATOMIC_ACQUIRE);
        if (g0 & 1u) { IODelay(10); continue; }
        up = gDp.lk.up;
        n  = gDp.lk.nModes;
        if (index < n && index < OPD2515_DP_LINK_MODES) edidIdx = gDp.linkMap[index];
        __asm__ volatile("dmb ish" ::: "memory");
        if (__atomic_load_n(&gDp.lkGen, __ATOMIC_ACQUIRE) == g0) break;
        up = 0u;
    }
    if (!up || edidIdx == 0xffu) return -1;
    __atomic_store_n(&gDp.pendingEdidMode, static_cast<int32_t>(edidIdx), __ATOMIC_RELEASE);
    queueDpCmd(kDpCmdSetMode);
    return 0;
}

extern "C" void opd2515_dp_stream(bool on) {
    if (!gDp.inited || !gDp.streamLock || !gDp.wDp.va) return;
    IOLockLock(gDp.streamLock);
    gDp.lastLinkChangeMs = dpNowMs();
    const bool active = (__atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE) != 0u) && gDp.linkClkOn && gDp.pixelClkOn;
    if (on && active) {
        mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TpgMainCtrl,    0u);
        mmioWr32(gDp.wDp.va, kDpOffP0 + kP0BistEn,         0u);
        mmioWr32(gDp.wDp.va, kDpOffP0 + kP0TimingEngineEn, 0u);
        gDp.tpgOn = false;
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl,  0x80u); // SEND_VIDEO (INTF_0 live!)
        const bool rdy = waitIntr2Bit(kDpIntr2ReadyVideo, 100u);
        __atomic_store_n(&gDp.dpuStreamOn, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[dp] stream ON: TPG off -> INTF_0 live (rdy=%u ml=0x%08x)\r\n",
                             rdy ? 1u : 0u, mmioRd32(gDp.wDp.va, kDpOffLink + kLinkMainlinkReady));
        queueDpCmd(kDpCmdAudioUp);
    } else if (!on && __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE) != 0u && active) {
        mmioWr32(gDp.wDp.va, kDpOffLink + kLinkStateCtrl, 0x100u); // PUSH_IDLE
        const bool ok = waitIntr2Bit(kDpIntr2IdleSent, 30u);
        __atomic_store_n(&gDp.dpuStreamOn, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[dp] stream OFF: PUSH_IDLE (%s)\r\n", ok ? "ok" : "timeout");
    } else if (!on) {
        __atomic_store_n(&gDp.dpuStreamOn, 0u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gDp.streamLock);
}

extern "C" __attribute__((noinline)) void opd2515_dp_format_status(char *buf, uint32_t bufSize) {
    if (!buf || bufSize == 0u) return;
    if (!gDp.inited || !gDp.lock) {
        snprintf(buf, bufSize, "en=0 s1=0 s2=0 ready=0");
        return;
    }
    IOLockLock(gDp.lock);
    const int32_t en     = __atomic_load_n(&gDp.enableMode, __ATOMIC_ACQUIRE);
    const uint32_t s1    = __atomic_load_n(&gDp.s1Active, __ATOMIC_ACQUIRE);
    const uint32_t s2    = __atomic_load_n(&gDp.s2Active, __ATOMIC_ACQUIRE);
    const uint32_t dpu   = __atomic_load_n(&gDp.dpuStreamOn, __ATOMIC_ACQUIRE);
    const uint32_t aud   = __atomic_load_n(&gDp.audioActive, __ATOMIC_ACQUIRE);
    const uint8_t orient = gDp.panOrient, mux = gDp.panMux, pin = gDp.panPin, mode = gDp.panMode;
    const bool hpd       = gDp.panHpd, irq = gDp.panIrq;
    const uint32_t rx    = gDp.panRxCnt;
    const uint8_t st1    = gDp.wasSt1;
    const bool dOk       = gDp.dpcd.valid;
    const uint8_t dRev   = gDp.dpcd.rev, dBw = gDp.dpcd.maxBwCode, dLn = gDp.dpcd.maxLanes;
    const bool eOk       = gDp.edid.valid;
    const uint32_t eModes = gDp.edid.modeCount;
    const int cIdx       = (gDp.chosenEdidIdx >= 0 && static_cast<uint32_t>(gDp.chosenEdidIdx) < eModes)
                             ? gDp.chosenEdidIdx : 0;
    const uint32_t cw    = eModes ? gDp.edid.modes[cIdx].hdisplay : 0u;
    const uint32_t ch    = eModes ? gDp.edid.modes[cIdx].vdisplay : 0u;
    const uint32_t chz   = eModes ? ((gDp.edid.modes[cIdx].vrefreshMhz + 500u) / 1000u) : 0u;
    const uint32_t trMbps = (s2 && gDp.trainedRateIdx >= 0 && gDp.trainedRateIdx < 4)
                              ? (kDpPllRates[gDp.trainedRateIdx].linkKhz / 100u) : 0u;
    const uint8_t trLn   = s2 ? gDp.trainedLanes : 0u;
    char name[16];
    char stage[32];
    memcpy(name, gDp.edid.name, sizeof(name));
    name[15] = '\0';
    memcpy(stage, gDp.lastStage, sizeof(stage));
    stage[31] = '\0';
    const uint32_t err   = gDp.auxLastErr;
    const uint32_t xfers = gDp.auxXfers;
    IOLockUnlock(gDp.lock);

    snprintf(buf, bufSize,
             "en=%d s1=%u s2=%u dpu=%u aud=%u st=%s pan(rx=%u o=%u mux=%u pin=%u m=%u hpd=%u irq=%u) "
             "st1=0x%02x xfer=%u err=0x%x link(%uMbpsx%u) dpcd(%u rev=0x%02x bw=0x%02x ln=%u) "
             "edid(%u '%s' modes=%u cur=%ux%u@%u)",
             en, s1, s2, dpu, aud, stage, rx, orient, mux, pin, mode, hpd ? 1u : 0u, irq ? 1u : 0u,
             st1, xfers, err, trMbps, trLn, dOk ? 1u : 0u, dRev, dBw, dLn,
             eOk ? 1u : 0u, name, eModes, cw, ch, chz);
}
