// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Front (SC820CS 8MP) & Rear (SC1320CS 13MP) Camera Driver.
//
// Phase 2 (E3 Hardware Verified):
//   - Front 8MP (SC820CS, 0x3107=0xd154): 7-bit I2C 0x10 (GPIO0/1 eGPIO), RESET=GPIO3 (eGPIO),
//       MCLK4=GPIO93 (cambistmclkcc 0x4070/4074/4088 + 0x40e0 + TITAN_TOP_GDSC), CSIPHY2@0x09527000.
//   - Rear 13MP (SC1320CS, 0x3107=0xc658): 7-bit I2C 0x36 (GPIO113/114), RESET=GPIO90,
//       MCLK2=GPIO91 (cambistmclkcc 0x4038/403c/4050 + 0x40e0 + TITAN_TOP_GDSC), CSIPHY0@0x09523000.
// Phase 3 (Zero-Firmware RAW10 Streaming):
//   - CSIPHY2/0 -> CSID0@0x09253000 -> TFE0@0x09151000 WM[23] (0x2c00) -> apps-smmu@0x15000000
//     (SID 0x1c00, ACTLR=0x01, dynamic CB in [10..77] & SMR in [16..127]) -> 4x4 MiB shared ring
//     (IOBufferMemoryDescriptor mapped zero-copy RO to Phase 4 CMIOExtension via clientMemoryForType(0)).
//   - 100% lazy OFF at boot: zero power draw until explicitly started; full reverse teardown on stop.

#include "Opd2515CameraProto.h"
#include "Opd2515CameraSensorTables.h"
#include "Opd2515HwMon.h"
#include "Opd2515Rproc.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "Opd2515Camera.h"
#include <sys/systm.h>
extern volatile uint32_t opd2515_touch_rotation;
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
}

using namespace opd2515_cam;

namespace {

// ---- SPMI v8 & TLMM constants ----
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
constexpr uint32_t kTlmmOeBit     = 1u << 9;

// ---- CAMCC (camcc-alor.ko verified) ----
constexpr uint32_t kCamCcPll0         = 0x0000u;
constexpr uint32_t kCamCcPll3         = 0x3000u;
constexpr uint32_t kPllMode           = 0x00u;
constexpr uint32_t kPllOpmode         = 0x04u;
constexpr uint32_t kPllL              = 0x10u;
constexpr uint32_t kPllAlpha          = 0x14u;
constexpr uint32_t kPllUser           = 0x18u;
constexpr uint32_t kPllUserU          = 0x1cu;
constexpr uint32_t kPllConfig         = 0x20u;
constexpr uint32_t kPllOutctrl        = 1u << 0;
constexpr uint32_t kPllResetN         = 1u << 2;
constexpr uint32_t kPllVoteRun        = 1u << 25;
constexpr uint32_t kPllLock           = 1u << 31;

constexpr uint32_t kCamCcTfe0GdscOff  = 0x21004u;
constexpr uint32_t kCamCcTitanGdscOff = 0x21334u;
constexpr uint32_t kGdscCollapseBit   = 1u << 0;
constexpr uint32_t kGdscRetainBit     = 1u << 11;
constexpr uint32_t kGdscWaitsMask     = (0xfu << 20) | (0xfu << 16) | (0xfu << 12);
constexpr uint32_t kGdscWaitsVal      = (2u << 20) | (2u << 16) | (0xfu << 12);
constexpr uint32_t kGdscCfgUpBit      = 1u << 16;
constexpr uint32_t kGdscCfgDownBit    = 1u << 15;

// ---- CSID0 (csid1080) & TFE0 (mc_tfe1080) & CSIPHY (v2.4.1 / ivyfront) ----
constexpr uint32_t kCsidRstCfg        = 0x108u;
constexpr uint32_t kCsidRstCmd        = 0x10cu;
constexpr uint32_t kCsidIrqCmd        = 0x110u;
constexpr uint32_t kCsidRupCmd        = 0x114u;
constexpr uint32_t kCsidAupCmd        = 0x118u;
constexpr uint32_t kCsidRupAupCmd     = 0x11cu;
constexpr uint32_t kCsidTopStatus     = 0x180u;
constexpr uint32_t kCsidTopMask       = 0x184u;
constexpr uint32_t kCsidTopClear      = 0x188u;
constexpr uint32_t kCsidBufStatus     = 0x1a0u;
constexpr uint32_t kCsidBufMask       = 0x1a4u;
constexpr uint32_t kCsidBufClear      = 0x1a8u;
constexpr uint32_t kCsidRxStatus      = 0x1b0u;
constexpr uint32_t kCsidRxMask        = 0x1b4u;
constexpr uint32_t kCsidRxClear       = 0x1b8u;
constexpr uint32_t kCsidRdiStatus     = 0x224u;
constexpr uint32_t kCsidRdiMask       = 0x228u;
constexpr uint32_t kCsidRdiClear      = 0x22cu;
constexpr uint32_t kCsidRxCfg0        = 0x880u;
constexpr uint32_t kCsidRxCfg1        = 0x884u;
constexpr uint32_t kCsidRdiCfg0       = 0x5480u;
constexpr uint32_t kCsidRdiCtrl       = 0x5488u;
constexpr uint32_t kCsidRdiCfg1       = 0x5494u;
constexpr uint32_t kCsidRdiPixStore   = 0x5498u;
constexpr uint32_t kRdi0Bit           = 1u << 8;
constexpr uint32_t kBufDoneRdi0       = 1u << 16;
constexpr uint32_t kRdiSof            = 1u << 12;
constexpr uint32_t kRdiEof            = 1u << 9;
constexpr uint32_t kRdiRupDone        = 1u << 23;

constexpr uint32_t kVfeCgc            = 0x1008u;
constexpr uint32_t kVfeTestBus        = 0x1128u;
constexpr uint32_t kVfeWm23           = 0x2c00u;

constexpr uint32_t kPhyCtrlBase       = 0x1000u;
constexpr uint32_t kPhyStatusBase     = 0x1138u;

constexpr uint64_t kAppsSmmuSize      = 0x100000ULL;
constexpr uint32_t kSmmuCbarOurs      = (1u << 16) | (3u << 8) | (0xfu << 12);
constexpr uint32_t kSmmuTblPages      = 10u; // 1 L1 + 1 L2 + 8 L3 = 40 KiB (covers 16 MiB ring)

// Gunyah EL2 ISV=1 single-instruction 32-bit MMIO helpers.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t v = 0u;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v) {
    volatile uint8_t *addr = base + off;
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(addr) : "memory");
}

__attribute__((noinline))
void cacheCleanInv(const void *va, size_t size) {
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~static_cast<uintptr_t>(63u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(va) + size;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint64_t nowNs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static inline uint32_t currentDisplayRotDeg() {
    return (__atomic_load_n(&opd2515_touch_rotation, __ATOMIC_ACQUIRE) & 3u) * 90u;
}

struct MmioWin {
    IOMemoryMap      *map;
    volatile uint8_t *va;

    bool open(uint64_t phys, uint64_t size, bool ro = false) {
        if (va) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
        if (!mem) return false;
        IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache;
        if (ro) opts |= kIOMapReadOnly;
        map = mem->map(opts);
        mem->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
    }
};

struct TlmmPin {
    MmioWin  w;
    uint32_t gpio;
    uint32_t savedCfg;
    uint32_t savedIo;
    bool     saved;

    bool open(uint32_t g) {
        gpio = g;
        return w.open(kTlmmActivePa + static_cast<uint64_t>(g) * kTlmmStride, 0x1000ULL);
    }
    void saveOnce() {
        if (!w.va || saved) return;
        savedCfg = mmioRd32(w.va, 0x00u);
        savedIo  = mmioRd32(w.va, 0x04u);
        saved    = true;
    }
    void restore() {
        if (!w.va || !saved) return;
        mmioWr32(w.va, 0x04u, savedIo);
        mmioWr32(w.va, 0x00u, savedCfg);
        saved = false;
    }
    void setOutput(bool high, uint32_t pull = 0u) {
        if (!w.va) return;
        saveOnce();
        mmioWr32(w.va, 0x04u, high ? 2u : 0u);
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | (pull & 3u) | kTlmmOeBit;
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    void setFunc(uint32_t func, uint32_t pull = 0u) {
        if (!w.va) return;
        saveOnce();
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | (pull & 3u) | ((func & 0xfu) << 2);
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    void odRelease() {
        if (!w.va) return;
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | 3u;
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    void odDriveLow() {
        if (!w.va) return;
        mmioWr32(w.va, 0x04u, 0u);
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | 3u | kTlmmOeBit;
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    uint32_t readIn() const {
        return w.va ? (mmioRd32(w.va, 0x04u) & 1u) : 1u;
    }
};

// Open-drain TLMM Bit-Bang I2C (~160 kHz, 3 us half-period) with 9-clock unwedge.
struct BitBangI2c {
    TlmmPin *sda;
    TlmmPin *scl;

    static inline void halfDelay() { IODelay(3); }

    void initBus() {
        sda->saveOnce();
        scl->saveOnce();
        sda->odRelease();
        scl->odRelease();
        halfDelay();
        if (sda->readIn() == 0u) {
            for (int i = 0; i < 9; ++i) {
                scl->odDriveLow(); halfDelay();
                scl->odRelease();  halfDelay();
                if (sda->readIn() != 0u) break;
            }
            stop();
        }
    }
    void start() {
        sda->odRelease(); scl->odRelease(); halfDelay();
        sda->odDriveLow(); halfDelay();
        scl->odDriveLow(); halfDelay();
    }
    void stop() {
        sda->odDriveLow(); halfDelay();
        scl->odRelease();  halfDelay();
        sda->odRelease();  halfDelay();
    }
    bool writeByte(uint8_t b) {
        for (int bit = 7; bit >= 0; --bit) {
            if ((b >> bit) & 1u) sda->odRelease();
            else                 sda->odDriveLow();
            halfDelay();
            scl->odRelease();
            for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(3);
            halfDelay();
            scl->odDriveLow();
        }
        sda->odRelease();
        halfDelay();
        scl->odRelease();
        for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(3);
        halfDelay();
        const bool ack = (sda->readIn() == 0u);
        scl->odDriveLow();
        halfDelay();
        return ack;
    }
    uint8_t readByte(bool sendAck) {
        uint8_t b = 0u;
        sda->odRelease();
        for (int bit = 7; bit >= 0; --bit) {
            halfDelay();
            scl->odRelease();
            for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(3);
            halfDelay();
            if (sda->readIn()) b |= static_cast<uint8_t>(1u << bit);
            scl->odDriveLow();
        }
        if (sendAck) sda->odDriveLow();
        else         sda->odRelease();
        halfDelay();
        scl->odRelease();
        halfDelay();
        scl->odDriveLow();
        sda->odRelease();
        return b;
    }

    bool readReg16(uint8_t addr7, uint16_t reg, uint8_t *buf, uint32_t len) {
        start();
        if (!writeByte(static_cast<uint8_t>((addr7 << 1) | 0u))) { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg >> 8)))          { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg & 0xffu)))       { stop(); return false; }
        start();
        if (!writeByte(static_cast<uint8_t>((addr7 << 1) | 1u))) { stop(); return false; }
        for (uint32_t i = 0u; i < len; ++i) buf[i] = readByte(i + 1u < len);
        stop();
        return true;
    }

    bool writeReg8(uint8_t addr7, uint16_t reg, uint8_t val) {
        start();
        if (!writeByte(static_cast<uint8_t>((addr7 << 1) | 0u))) { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg >> 8)))          { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg & 0xffu)))       { stop(); return false; }
        if (!writeByte(val))                                     { stop(); return false; }
        stop();
        return true;
    }

    bool ping(uint8_t addr7) {
        start();
        const bool ok = writeByte(static_cast<uint8_t>((addr7 << 1) | 0u));
        stop();
        return ok;
    }
};

struct StreamState {
    bool      active;
    bool      stopReq;
    bool      threadRunning;
    bool      patternMode;
    CamId     cam;
    uint32_t  clientRefCnt;
    uint32_t  width;
    uint32_t  height;
    uint32_t  stride;
    uint32_t  vts;
    uint32_t  blackLevel;
    uint32_t  expLines;
    uint32_t  gainQ10;

    // Teardown tracking flags
    bool      csiLdoOn;
    bool      bcmOn;
    bool      gccAxiOn;
    bool      aoCbcrOn;
    bool      rcgOn;
    bool      tfeGdscOn;
    bool      pll0Ours;
    bool      pll3Ours;
    bool      branchesOn;
    bool      smmuOn;
    bool      wmOn;
    bool      csidOn;
    bool      phyOn;
    bool      sensorStreaming;

    uint32_t  tfeGdscSaved;
    uint32_t  savedGccHfAxi;
    uint32_t  savedGccSfAxi;
    uint32_t  savedGccHfAxiClone;
    uint32_t  savedAoCbcr[4];
    uint32_t  rcgCmdOffs[5];
    uint32_t  savedRcgCfg[5];
    uint32_t  savedBranches[16];
    uint32_t  branchCount;
    uint32_t  branchOffs[16];

    // SMMU dynamic allocation
    uint32_t  smmuBank;
    uint32_t  smmuSmr;
    uint32_t  smmuAsid;
    uint32_t  smmuPage;
    uint32_t  smmuNpage;
    uint32_t  smmuSavedSmr;
    uint32_t  smmuSavedS2cr;
    uint32_t  smmuLastFsr;

    // Ring & telemetry
    uint32_t  queued;
    uint32_t  expectSlot;
    uint32_t  latestSlot;
    bool      slotFresh[kCamRingSlots];
    uint64_t  slotSeq[kCamRingSlots];
    uint64_t  frameSeq;
    uint64_t  lastFrameNs;
    uint32_t  sofCnt;
    uint32_t  eofCnt;
    uint32_t  rupCnt;
    uint32_t  rxBits;
    uint32_t  rdiBits;
    uint32_t  drops;
    uint32_t  rearmCnt;
    uint32_t  catchupCnt;
    uint32_t  tornCnt;
    uint64_t  streamStartNs;
    uint32_t  waitToken;
};

struct CamState {
    IOLock   *lock;
    bool      inited;
    bool      spmiProbed;
    bool      vanaWrOk;
    int32_t   vanaApid;
    uint32_t  vanaOwner;
    MmioWin   vanaObs;
    MmioWin   vanaChn;
    MmioWin   mclkCc;
    MmioWin   gcc;
    MmioWin   camCc;
    MmioWin   csid0;
    MmioWin   tfe0;
    MmioWin   csiphy0;
    MmioWin   csiphy2;
    MmioWin   smmu;

    TlmmPin   fSda, fScl, fRst, fMclk;
    TlmmPin   rSda, rScl, rRst, rMclk;

    uint32_t  pwrMask; // bit 0 = front, bit 1 = rear
    bool      titanGdscOn;
    uint32_t  titanGdscSaved;
    uint16_t  frontChipId;
    uint16_t  rearChipId;
    uint8_t   frontAddr7Found;
    uint8_t   rearAddr7Found;
    uint32_t  probeCount;
    int32_t   phyExitOverride; // -1 = default (vp.resetExitVal = 0x02), else override value
    int32_t   phySelOverride;  // -1 = default (phyIdx + 1), else override value
    int32_t   vtsOverride;     // -1 = default (kFrontBinVts30 / kRearBinVts30), else override value

    IOBufferMemoryDescriptor *shmDesc;
    uint8_t                  *shmBase;
    IOBufferMemoryDescriptor *smmuTblDesc;
    uint64_t                 *smmuTblBase;

    StreamState st;
};

static CamState      gC = {};
static CamBayerStats gBayStats = {};
static char          gThumbLine[52] = {};

// ---- SPMI helpers ----
__attribute__((noinline))
int spmiRead8(volatile uint8_t *obsVa, uint8_t reg, uint8_t *outVal) {
    if (!obsVa || !outVal) return -1;
    const uint32_t cmd = (kOpExtReadl << 27) | (static_cast<uint32_t>(reg) << 4) | 0u;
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
int spmiWrite8(volatile uint8_t *chnVa, uint8_t reg, uint8_t val) {
    if (!chnVa) return -1;
    mmioWr32(chnVa, 0x10u, static_cast<uint32_t>(val));
    const uint32_t cmd = (static_cast<uint32_t>(reg) << 4) | 0u;
    mmioWr32(chnVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(chnVa, 0x08u);
        if (st & kStatusDone) return (st & kStatusErrMask) ? -3 : 0;
    }
    return -4;
}

__attribute__((noinline))
bool ensureVanaSpmiLocked() {
    if (gC.spmiProbed) return gC.vanaWrOk;
    gC.spmiProbed = true;
    gC.vanaApid = -1;

    MmioWin mCore = {}, mMap = {}, mOwn = {};
    if (!mCore.open(kSpmiCorePhys, 0x1000u, true) ||
        !mMap.open(kSpmiMapPhys, 0x8000u, true) ||
        !mOwn.open(kSpmiOwnerPhys, 0x8000u, true)) {
        mCore.close(); mMap.close(); mOwn.close();
        return false;
    }
    const uint32_t ver  = mmioRd32(mCore.va, 0x0000u);
    const uint32_t feat = mmioRd32(mCore.va, 0x0004u);
    const bool v8 = ((ver >> 28) & 0xfu) >= 8u;
    uint32_t maxApids = v8 ? (feat & 0x1fffu) : (feat & 0x7ffu);
    if (maxApids == 0u || maxApids > 4096u) maxApids = 2048u;

    for (uint32_t apid = 0u; apid < maxApids; ++apid) {
        const uint32_t m = mmioRd32(mMap.va, apid * 4u);
        if (m == 0u || m == 0xffffffffu) continue;
        const uint32_t ppid = v8 ? (m & 0xfffu) : ((m >> 8) & 0xfffu);
        if (ppid == kVanaGpioPpid) {
            const uint32_t o = mmioRd32(mOwn.va, apid * 4u);
            const uint32_t ee = o & 7u;
            if (gC.vanaApid < 0 || (ee == 0u && !gC.vanaWrOk)) {
                gC.vanaApid = static_cast<int32_t>(apid);
                gC.vanaOwner = o;
                gC.vanaWrOk = (ee == 0u);
            }
        }
    }
    mCore.close(); mMap.close(); mOwn.close();

    if (gC.vanaApid < 0) return false;
    (void)gC.vanaObs.open(kSpmiObsPhys + static_cast<uint64_t>(gC.vanaApid) * kObsStrideV8, 0x20u);
    if (gC.vanaWrOk) {
        if (!gC.vanaChn.open(kSpmiChnPhys + static_cast<uint64_t>(gC.vanaApid) * kChnStrideV8, 0x200u)) {
            gC.vanaWrOk = false;
        }
    }
    return gC.vanaWrOk;
}

__attribute__((noinline))
int setVanaGpioLocked(bool on) {
    if (!ensureVanaSpmiLocked()) return -1;
    int rc = 0;
    if (on) {
        rc |= spmiWrite8(gC.vanaChn.va, 0x41u, 0x01u); // DIG_VIN = VIN-1
        rc |= spmiWrite8(gC.vanaChn.va, 0x42u, 0x05u); // DIG_PULL = NO_PULL
        rc |= spmiWrite8(gC.vanaChn.va, 0x45u, 0x01u); // push-pull high
        rc |= spmiWrite8(gC.vanaChn.va, 0x40u, 0x01u); // MODE_CTL = OUTPUT
        rc |= spmiWrite8(gC.vanaChn.va, 0x44u, 0x80u); // OUT_INVERT = HIGH
        rc |= spmiWrite8(gC.vanaChn.va, 0x46u, 0x80u); // EN_CTL = ENABLE
    } else {
        rc |= spmiWrite8(gC.vanaChn.va, 0x44u, 0x00u); // OUT_INVERT = LOW
    }
    return rc;
}

// ---- GDSC / PLL / RCG / MCLK helpers ----
__attribute__((noinline))
bool waitMask(volatile uint8_t *base, uint32_t off, uint32_t mask, uint32_t want, uint32_t maxUs) {
    for (uint32_t t = 0u; t <= maxUs; t += 10u) {
        if ((mmioRd32(base, off) & mask) == want) return true;
        IODelay(10);
    }
    return (mmioRd32(base, off) & mask) == want;
}

__attribute__((noinline))
bool gdscSetLocked(uint32_t off, bool on, bool *flag, uint32_t *saved) {
    if (!gC.camCc.open(kCamCcPa, 0x30000u)) return false;
    if (on) {
        if (*flag) return true;
        *saved = mmioRd32(gC.camCc.va, off);
        uint32_t v = (*saved & ~(kGdscWaitsMask | 6u)) | kGdscWaitsVal;
        mmioWr32(gC.camCc.va, off, v);
        mmioWr32(gC.camCc.va, off, v & ~kGdscCollapseBit);
        if (!waitMask(gC.camCc.va, off + 4u, kGdscCfgUpBit, kGdscCfgUpBit, 4000u)) {
            sm8845_usbcon_printf("[cam] gdsc 0x%x ON timeout: cr=0x%x cfg=0x%x\r\n",
                                 off, mmioRd32(gC.camCc.va, off), mmioRd32(gC.camCc.va, off + 4u));
            return false;
        }
        IODelay(2);
        mmioWr32(gC.camCc.va, off, mmioRd32(gC.camCc.va, off) | kGdscRetainBit);
        *flag = true;
        return true;
    } else {
        if (!*flag) return true;
        mmioWr32(gC.camCc.va, off, mmioRd32(gC.camCc.va, off) | kGdscCollapseBit);
        if (!waitMask(gC.camCc.va, off + 4u, kGdscCfgDownBit, kGdscCfgDownBit, 4000u)) {
            sm8845_usbcon_printf("[cam] gdsc 0x%x OFF timeout: cr=0x%x cfg=0x%x\r\n",
                                 off, mmioRd32(gC.camCc.va, off), mmioRd32(gC.camCc.va, off + 4u));
        }
        const uint32_t restoreMask = kGdscWaitsMask | kGdscRetainBit | 6u;
        const uint32_t cur = mmioRd32(gC.camCc.va, off);
        mmioWr32(gC.camCc.va, off, (cur & ~restoreMask) | (*saved & restoreMask));
        *flag = false;
        return true;
    }
}

__attribute__((noinline))
bool setTitanTopGdscLocked(bool on) {
    if (on && !gC.titanGdscOn) {
        uint32_t a = 0u, idx = 0u;
        (void)opd2515_rpmh_arc_vote("mxc.lvl",  320u, &a, &idx);
        (void)opd2515_rpmh_arc_vote("mmcx.lvl", 320u, &a, &idx);
        (void)opd2515_rpmh_arc_vote("mx.lvl",   320u, &a, &idx);
    }
    return gdscSetLocked(kCamCcTitanGdscOff, on, &gC.titanGdscOn, &gC.titanGdscSaved);
}

// Verified against camcc-alor.ko (cam_cc_pll0_config & cam_cc_pll3_config: config_ctl_hi = 0x0a8060e0).
__attribute__((noinline))
bool camPllOnLocked(uint32_t base, uint32_t lVal, uint32_t alphaVal, uint32_t userVal, bool *oursFlag) {
    if (mmioRd32(gC.camCc.va, base + kPllUser) & kPllVoteRun) return false;
    if ((mmioRd32(gC.camCc.va, base + kPllOpmode) & 1u) && (mmioRd32(gC.camCc.va, base + kPllMode) & kPllOutctrl)) {
        return ((mmioRd32(gC.camCc.va, base + kPllL) & 0xffffu) == lVal);
    }
    *oursFlag = true;
    mmioWr32(gC.camCc.va, base + kPllL,          lVal | (0x48u << 16));
    mmioWr32(gC.camCc.va, base + kPllAlpha,      alphaVal);
    mmioWr32(gC.camCc.va, base + kPllConfig,     0x25c400e7u);
    mmioWr32(gC.camCc.va, base + kPllConfig + 4, 0x0a8060e0u); // camcc-alor.ko verified!
    mmioWr32(gC.camCc.va, base + kPllConfig + 8, 0xf51dea20u);
    mmioWr32(gC.camCc.va, base + kPllUser,       userVal);
    mmioWr32(gC.camCc.va, base + kPllUserU,      2u);
    mmioWr32(gC.camCc.va, base + kPllMode,       mmioRd32(gC.camCc.va, base + kPllMode) & ~kPllOutctrl);
    mmioWr32(gC.camCc.va, base + kPllOpmode,     0u);
    mmioWr32(gC.camCc.va, base + kPllMode,       mmioRd32(gC.camCc.va, base + kPllMode) | kPllResetN);
    mmioWr32(gC.camCc.va, base + kPllOpmode,     1u);
    if (!waitMask(gC.camCc.va, base + kPllMode, kPllLock, kPllLock, 1500u)) return false;
    mmioWr32(gC.camCc.va, base + kPllUser,       mmioRd32(gC.camCc.va, base + kPllUser) | 7u);
    mmioWr32(gC.camCc.va, base + kPllMode,       mmioRd32(gC.camCc.va, base + kPllMode) | kPllOutctrl);
    return true;
}

__attribute__((noinline))
void camPllOffLocked(uint32_t base, bool *oursFlag) {
    if (!*oursFlag || !gC.camCc.va) return;
    mmioWr32(gC.camCc.va, base + kPllMode,   mmioRd32(gC.camCc.va, base + kPllMode) & ~kPllOutctrl);
    mmioWr32(gC.camCc.va, base + kPllUser,   mmioRd32(gC.camCc.va, base + kPllUser) & ~7u);
    mmioWr32(gC.camCc.va, base + kPllOpmode, 0u);
    *oursFlag = false;
}

__attribute__((noinline))
bool camRcgSetLocked(uint32_t cmdOff, uint32_t cfgVal) {
    mmioWr32(gC.camCc.va, cmdOff, mmioRd32(gC.camCc.va, cmdOff) | 2u);
    if (!waitMask(gC.camCc.va, cmdOff, 1u << 31, 0u, 500u)) {
        mmioWr32(gC.camCc.va, cmdOff, mmioRd32(gC.camCc.va, cmdOff) & ~2u);
        return false;
    }
    mmioWr32(gC.camCc.va, cmdOff + 4u, cfgVal);
    mmioWr32(gC.camCc.va, cmdOff, mmioRd32(gC.camCc.va, cmdOff) | 1u);
    const bool ok = waitMask(gC.camCc.va, cmdOff, 1u, 0u, 500u);
    mmioWr32(gC.camCc.va, cmdOff, mmioRd32(gC.camCc.va, cmdOff) & ~2u);
    return ok;
}

__attribute__((noinline))
bool setMclkLocked(CamId cam, bool on) {
    if (!gC.gcc.open(kGccPa, kGccMapSize)) return false;
    if (!gC.mclkCc.open(kCamBistMclkCcPa, 0x6000u)) return false;
    const uint32_t cmdOff  = (cam == kCamFront) ? kMclk4CmdOff  : kMclk2CmdOff;
    const uint32_t cfgOff  = (cam == kCamFront) ? kMclk4CfgOff  : kMclk2CfgOff;
    const uint32_t cbcrOff = (cam == kCamFront) ? kMclk4CbcrOff : kMclk2CbcrOff;

    if (on) {
        if (!setTitanTopGdscLocked(true)) return false;
        mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) | 1u);
        mmioWr32(gC.gcc.va, kGccCamAhbCbcr,     mmioRd32(gC.gcc.va, kGccCamAhbCbcr)     | 1u);
        mmioWr32(gC.gcc.va, kGccCamXoCbcr,      mmioRd32(gC.gcc.va, kGccCamXoCbcr)      | 1u);
        (void)waitMask(gC.gcc.va, kGccCamBistMclkAhb, 1u << 31, 0u, 2000u);
        if (mmioRd32(gC.mclkCc.va, cbcrOff) == 0u) return false;

        mmioWr32(gC.mclkCc.va, 0x40e0u, mmioRd32(gC.mclkCc.va, 0x40e0u) | 1u);
        (void)waitMask(gC.mclkCc.va, 0x40e0u, 1u << 31, 0u, 1000u);
        mmioWr32(gC.mclkCc.va, cfgOff,  0x00100001u);
        mmioWr32(gC.mclkCc.va, cmdOff,  mmioRd32(gC.mclkCc.va, cmdOff) | 1u);
        (void)waitMask(gC.mclkCc.va, cmdOff, 1u, 0u, 1000u);
        mmioWr32(gC.mclkCc.va, cbcrOff, mmioRd32(gC.mclkCc.va, cbcrOff) | 1u);
        return waitMask(gC.mclkCc.va, cbcrOff, (1u << 31) | 1u, 1u, 2000u);
    } else {
        if ((mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & (1u << 31)) == 0u) {
            mmioWr32(gC.mclkCc.va, cbcrOff, mmioRd32(gC.mclkCc.va, cbcrOff) & ~1u);
            (void)waitMask(gC.mclkCc.va, cbcrOff, 1u << 31, 1u << 31, 2000u);
            mmioWr32(gC.mclkCc.va, cmdOff, mmioRd32(gC.mclkCc.va, cmdOff) & ~2u);
        }
        return true;
    }
}

__attribute__((noinline))
bool openSensorPinsLocked(CamId cam) {
    if (cam == kCamFront) {
        return gC.fSda.open(kFrontSdaGpio) && gC.fScl.open(kFrontSclGpio) &&
               gC.fRst.open(kFrontResetGpio) && gC.fMclk.open(kFrontMclkGpio);
    }
    return gC.rSda.open(kRearSdaGpio) && gC.rScl.open(kRearSclGpio) &&
           gC.rRst.open(kRearResetGpio) && gC.rMclk.open(kRearMclkGpio);
}

__attribute__((noinline))
bool powerUpSensorLocked(CamId cam, uint16_t *outChipId) {
    if (!openSensorPinsLocked(cam)) return false;
    const bool isFront = (cam == kCamFront);
    TlmmPin *sda  = isFront ? &gC.fSda  : &gC.rSda;
    TlmmPin *scl  = isFront ? &gC.fScl  : &gC.rScl;
    TlmmPin *rst  = isFront ? &gC.fRst  : &gC.rRst;
    TlmmPin *mclk = isFront ? &gC.fMclk : &gC.rMclk;

    rst->setOutput(false);
    (void)opd2515_rpmh_vrm_vote_client("L8B_E0",  OPD_VRM_CLIENT_CAMERA, 1800u, 7u, 1);
    (void)setVanaGpioLocked(true);
    IOSleep(1);
    (void)opd2515_rpmh_vrm_vote_client("L11B_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 1);
    if (!isFront) {
        (void)opd2515_rpmh_vrm_vote_client("L14B_E0", OPD_VRM_CLIENT_CAMERA, 2800u, 7u, 1);
    }
    gC.pwrMask |= (1u << cam);
    IOSleep(2);

    mclk->setFunc(1u, 0u);
    if (!setMclkLocked(cam, true)) return false;
    IOSleep(2);

    rst->setOutput(true, isFront ? 0u : 3u);
    IOSleep(10);

    BitBangI2c i2c = { sda, scl };
    i2c.initBus();
    const uint8_t expectAddr = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
    const uint16_t expectId  = isFront ? kSc820csChipId : kSc1320csChipId;
    uint8_t idBuf[2] = {};
    bool ok = false;
    for (int t = 0; t < 3 && !ok; ++t) {
        ok = i2c.readReg16(expectAddr, kScRegChipId, idBuf, 2u);
        if (!ok) IOSleep(5);
    }
    const uint16_t chipId = static_cast<uint16_t>((static_cast<uint16_t>(idBuf[0]) << 8) | idBuf[1]);
    if (outChipId) *outChipId = chipId;
    if (ok && chipId == expectId) {
        if (isFront) { gC.frontChipId = chipId; gC.frontAddr7Found = expectAddr; }
        else         { gC.rearChipId  = chipId; gC.rearAddr7Found  = expectAddr; }
        return true;
    }
    return false;
}

__attribute__((noinline))
void powerDownSensorLocked(CamId cam, bool collapseTitan = true) {
    if (cam == kCamFront) {
        gC.fRst.setOutput(false);
        IOSleep(1);
        (void)setMclkLocked(kCamFront, false);
        gC.fMclk.restore();
        gC.fSda.restore();
        gC.fScl.restore();
        gC.fRst.restore();
        gC.pwrMask &= ~(1u << kCamFront);
    } else {
        gC.rRst.setOutput(false);
        IOSleep(1);
        (void)setMclkLocked(kCamRear, false);
        gC.rMclk.restore();
        gC.rSda.restore();
        gC.rScl.restore();
        gC.rRst.restore();
        (void)opd2515_rpmh_vrm_vote_client("L14B_E0", OPD_VRM_CLIENT_CAMERA, 2800u, 7u, 0);
        gC.pwrMask &= ~(1u << kCamRear);
    }
    if (gC.pwrMask == 0u) {
        (void)setVanaGpioLocked(false);
        (void)opd2515_rpmh_vrm_vote_client("L11B_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 0);
        (void)opd2515_rpmh_vrm_vote_client("L8B_E0",  OPD_VRM_CLIENT_CAMERA, 1800u, 7u, 0);
        if (collapseTitan) {
            (void)setTitanTopGdscLocked(false);
            if (gC.gcc.va) {
                mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & ~1u);
            }
        }
    }
}

// ---- Phase 3: Shared 16 MiB Ring + Dynamic SMMU CB[10..77] / SMR[16..127] ----
__attribute__((noinline))
bool ensureShmAllocatedLocked() {
    if (gC.shmDesc && gC.shmBase && gC.smmuTblDesc && gC.smmuTblBase) return true;
    if (!gC.shmDesc) {
        gC.shmDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
            kCamShmTotalBytes,
            0x0000000fffffffffULL);
        if (!gC.shmDesc || gC.shmDesc->prepare() != kIOReturnSuccess) {
            if (gC.shmDesc) { gC.shmDesc->release(); gC.shmDesc = nullptr; }
            return false;
        }
        gC.shmBase = reinterpret_cast<uint8_t *>(gC.shmDesc->getBytesNoCopy());
        bzero(gC.shmBase, kCamShmHeaderBytes);
    }
    if (!gC.smmuTblDesc) {
        gC.smmuTblDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut),
            kSmmuTblPages * 0x1000u,
            0x0000000fffffffffULL);
        if (!gC.smmuTblDesc || gC.smmuTblDesc->prepare() != kIOReturnSuccess) {
            if (gC.smmuTblDesc) { gC.smmuTblDesc->release(); gC.smmuTblDesc = nullptr; }
            return false;
        }
        gC.smmuTblBase = reinterpret_cast<uint64_t *>(gC.smmuTblDesc->getBytesNoCopy());
    }
    return gC.shmBase != nullptr && gC.smmuTblBase != nullptr;
}

__attribute__((noinline))
void updateShmHeaderLocked() {
    if (!gC.shmBase) return;
    Opd2515CamShmHeader *h = reinterpret_cast<Opd2515CamShmHeader *>(gC.shmBase);
    h->magic          = kCamShmMagic;
    h->version        = kCamShmVersion;
    h->activeCam      = gC.st.active ? static_cast<uint32_t>(gC.st.cam) : 0xffffffffu;
    h->streaming      = gC.st.active ? 1u : 0u;
    h->width          = gC.st.width;
    h->height         = gC.st.height;
    h->stride         = gC.st.stride;
    h->blackLevel     = gC.st.blackLevel;
    h->slotCount      = kCamRingSlots;
    h->slotBytes      = kCamSlotBytes;
    h->dataOffset     = kCamShmHeaderBytes;
    h->latestSlot     = gC.st.latestSlot;
    h->frameSeq       = gC.st.frameSeq;
    h->timestampNs    = gC.st.lastFrameNs;
    h->displayRotDeg  = currentDisplayRotDeg();
    h->sensorMountDeg = (gC.st.cam == kCamFront) ? 270u : 90u;
    h->patternMode    = gC.st.patternMode ? 1u : 0u;
    h->smmuFsr        = gC.st.smmuLastFsr;
    h->expLines       = gC.st.expLines;
    h->gainQ10        = gC.st.gainQ10;
    __asm__ volatile("dmb ishst" ::: "memory");
}

__attribute__((noinline))
uint64_t descPagePa(IOBufferMemoryDescriptor *desc, uint64_t byteOff) {
    IOByteCount segLen = 0;
    return static_cast<uint64_t>(desc->getPhysicalSegment(byteOff, &segLen, kIOMemoryMapperNone));
}

__attribute__((noinline))
bool smmuWindowOnLocked() {
    if (!gC.smmu.open(kAppsSmmuPa, kAppsSmmuSize)) return false;
    if (!ensureShmAllocatedLocked()) return false;

    const uint32_t id0 = mmioRd32(gC.smmu.va, 0x20u);
    const uint32_t id1 = mmioRd32(gC.smmu.va, 0x24u);
    const uint32_t nsmr = id0 & 0xffu;
    const uint32_t ncb  = id1 & 0xffu;
    const uint32_t page = (id1 >> 31) ? 0x10000u : 0x1000u;
    const uint32_t npage = 1u << (((id1 >> 28) & 7u) + 1u);
    if (id0 == 0xffffffffu || nsmr == 0u || ncb == 0u) return false;

    // Pick free CB in [10..77] strictly obeying isSmmuCbAllowedForCamera().
    uint32_t bank = 0u;
    for (uint32_t b = kCamMinSmmuCb; b < ncb && b <= kCamMaxSmmuCb; ++b) {
        if (!isSmmuCbAllowedForCamera(b)) continue;
        const uint64_t cbOff = static_cast<uint64_t>(npage + b) * page;
        if (cbOff + page > kAppsSmmuSize) break;
        bool busy = false;
        for (uint32_t i = 0u; i < nsmr && i < 128u; ++i) {
            const uint32_t smr  = mmioRd32(gC.smmu.va, 0x800u + 4u * i);
            const uint32_t s2cr = mmioRd32(gC.smmu.va, 0xc00u + 4u * i);
            if ((smr >> 31) && (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 0xffu) == b)) {
                busy = true;
                break;
            }
        }
        if (busy) continue;
        const uint32_t sctlr = mmioRd32(gC.smmu.va, static_cast<uint32_t>(cbOff));
        const uint32_t cbar  = mmioRd32(gC.smmu.va, page + 4u * b);
        const uint32_t fsr   = mmioRd32(gC.smmu.va, static_cast<uint32_t>(cbOff + 0x58u));
        if ((sctlr & 1u) == 0u && (cbar == 0u || cbar == kSmmuCbarOurs) && (fsr & 0xc00001feu) == 0u) {
            bank = b;
            break;
        }
    }
    if (!bank) {
        sm8845_usbcon_printf("[cam] smmu: no free CB in [10..77]\r\n");
        return false;
    }

    // Refuse if SID 0x1c00 is already routed elsewhere
    for (uint32_t i = 0u; i < nsmr && i < 128u; ++i) {
        const uint32_t smr = mmioRd32(gC.smmu.va, 0x800u + 4u * i);
        if ((smr >> 31) && (((kCamSmmuIfeSid ^ smr) & ~(smr >> 16) & 0x7fffu) == 0u)) {
            sm8845_usbcon_printf("[cam] smmu: SID 0x1c00 already mapped at SMR%u=0x%x\r\n", i, smr);
            return false;
        }
    }

    // Populate 4 KiB L1/L2/L3 page tables mapping IOVA 0x10000000..0x11000000 -> shmDesc[0x1000..0x1001000]
    bzero(gC.smmuTblBase, kSmmuTblPages * 0x1000u);
    uint64_t *l1 = gC.smmuTblBase;
    uint64_t *l2 = gC.smmuTblBase + 512u;
    const uint64_t l1Pa = descPagePa(gC.smmuTblDesc, 0u);
    const uint64_t l2Pa = descPagePa(gC.smmuTblDesc, 0x1000u);
    l1[(kCamIovaBase >> 30) & 0x1ffu] = l2Pa | 3ULL;
    for (uint32_t k = 0u; k < 8u; ++k) {
        const uint64_t l3Pa = descPagePa(gC.smmuTblDesc, static_cast<uint64_t>(2u + k) * 0x1000u);
        l2[((kCamIovaBase >> 21) & 0x1ffu) + k] = l3Pa | 3ULL;
        uint64_t *l3 = gC.smmuTblBase + static_cast<size_t>(2u + k) * 512u;
        for (uint32_t p = 0u; p < 512u; ++p) {
            const uint64_t off = kCamShmHeaderBytes + (static_cast<uint64_t>(k) * 512ULL + p) * 0x1000ULL;
            l3[p] = buildSmmuL3Pte(descPagePa(gC.shmDesc, off));
        }
    }
    cacheCleanInv(gC.smmuTblBase, kSmmuTblPages * 0x1000u);

    const uint32_t cbOff = (npage + bank) * page;
    const uint32_t asid  = bank;
    mmioWr32(gC.smmu.va, page + 0x800u + 4u * bank, 1u);                // CBA2R = AArch64
    mmioWr32(gC.smmu.va, page + 4u * bank,          kSmmuCbarOurs);     // CBAR S1
    mmioWr32(gC.smmu.va, cbOff + 0x04u,             kCamSmmuIfeActlr);  // ACTLR = 0x01
    mmioWr32(gC.smmu.va, cbOff + 0x10u,             2u | (7u << 15));   // TCR2 (40-bit PA, SEP=7)
    mmioWr32(gC.smmu.va, cbOff + 0x20u,             static_cast<uint32_t>(l1Pa));
    mmioWr32(gC.smmu.va, cbOff + 0x24u,             static_cast<uint32_t>(l1Pa >> 32) | (asid << 16));
    mmioWr32(gC.smmu.va, cbOff + 0x30u,             (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u);
    mmioWr32(gC.smmu.va, cbOff + 0x38u,             0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24));
    mmioWr32(gC.smmu.va, cbOff + 0x3cu,             0u);
    mmioWr32(gC.smmu.va, cbOff + 0x610u,            asid);              // TLBIASID
    mmioWr32(gC.smmu.va, cbOff + 0x7f0u,            0u);                // TLBSYNC
    (void)waitMask(gC.smmu.va, cbOff + 0x7f4u, 1u, 0u, 10000u);
    mmioWr32(gC.smmu.va, cbOff + 0x58u,             mmioRd32(gC.smmu.va, cbOff + 0x58u));
    mmioWr32(gC.smmu.va, cbOff + 0x00u,             (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | 1u);

    // Pick free SMR in [16..127] with readback verification (never S2CR BYPASS 0x10000!)
    const uint32_t lim = (nsmr < 128u) ? nsmr : 128u;
    const uint32_t wantSmr = (1u << 31) | kCamSmmuIfeSid;
    const uint32_t s2crVal = bank; // TYPE=0 (TRANSLATION)
    if (!isS2crSafe(s2crVal)) return false;

    uint32_t chosenSmr = 0xffffffffu;
    for (uint32_t at = kCamMinSmmuSmr; at < lim && at <= kCamMaxSmmuSmr; ++at) {
        if (!isSmmuSmrAllowedForCamera(at)) continue;
        const uint32_t fSmr  = mmioRd32(gC.smmu.va, 0x800u + 4u * at);
        if (fSmr >> 31) continue;
        const uint32_t fS2cr = mmioRd32(gC.smmu.va, 0xc00u + 4u * at);
        mmioWr32(gC.smmu.va, 0xc00u + 4u * at, s2crVal);
        mmioWr32(gC.smmu.va, 0x800u + 4u * at, wantSmr);
        if (mmioRd32(gC.smmu.va, 0x800u + 4u * at) == wantSmr) {
            chosenSmr = at;
            gC.st.smmuSavedSmr  = fSmr;
            gC.st.smmuSavedS2cr = fS2cr;
            break;
        }
        mmioWr32(gC.smmu.va, 0x800u + 4u * at, fSmr);
        mmioWr32(gC.smmu.va, 0xc00u + 4u * at, fS2cr);
    }
    if (chosenSmr == 0xffffffffu) {
        mmioWr32(gC.smmu.va, cbOff + 0x00u, 0u);
        sm8845_usbcon_printf("[cam] smmu: no SMR in [16..127] accepted SID 0x1c00\r\n");
        return false;
    }

    gC.st.smmuBank  = bank;
    gC.st.smmuSmr   = chosenSmr;
    gC.st.smmuAsid  = asid;
    gC.st.smmuPage  = page;
    gC.st.smmuNpage = npage;
    gC.st.smmuLastFsr = 0u;
    gC.st.smmuOn    = true;
    return true;
}

__attribute__((noinline))
uint32_t smmuReadFsrLocked() {
    if (!gC.st.smmuOn || !gC.smmu.va) return 0u;
    const uint32_t cbOff = (gC.st.smmuNpage + gC.st.smmuBank) * gC.st.smmuPage;
    const uint32_t fsr = mmioRd32(gC.smmu.va, cbOff + 0x58u);
    gC.st.smmuLastFsr = fsr;
    if ((fsr & ~0x600u) != 0u) {
        sm8845_usbcon_printf("[cam] SMMU_FAULT cb=%u FSR=0x%x FAR=0x%x_%08x FSYNR0=0x%x\r\n",
                             gC.st.smmuBank, fsr,
                             mmioRd32(gC.smmu.va, cbOff + 0x64u),
                             mmioRd32(gC.smmu.va, cbOff + 0x60u),
                             mmioRd32(gC.smmu.va, cbOff + 0x68u));
    }
    return fsr;
}

__attribute__((noinline))
void smmuWindowOffLocked() {
    if (!gC.st.smmuOn || !gC.smmu.va) return;
    (void)smmuReadFsrLocked();
    const uint32_t cbOff = (gC.st.smmuNpage + gC.st.smmuBank) * gC.st.smmuPage;
    mmioWr32(gC.smmu.va, 0x800u + 4u * gC.st.smmuSmr, gC.st.smmuSavedSmr);
    mmioWr32(gC.smmu.va, 0xc00u + 4u * gC.st.smmuSmr, gC.st.smmuSavedS2cr);
    mmioWr32(gC.smmu.va, cbOff + 0x00u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x610u, gC.st.smmuAsid);
    mmioWr32(gC.smmu.va, cbOff + 0x7f0u, 0u);
    (void)waitMask(gC.smmu.va, cbOff + 0x7f4u, 1u, 0u, 10000u);
    mmioWr32(gC.smmu.va, cbOff + 0x58u,  mmioRd32(gC.smmu.va, cbOff + 0x58u));
    mmioWr32(gC.smmu.va, cbOff + 0x20u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x24u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x30u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x10u,  0u);
    mmioWr32(gC.smmu.va, cbOff + 0x38u,  0u);
    gC.st.smmuOn = false;
}

// ---- CSIPHY / CSID0 / TFE0 programming ----
__attribute__((noinline))
bool camPhyOnLocked(CamId cam) {
    const bool isFront = (cam == kCamFront);
    MmioWin *phyW = isFront ? &gC.csiphy2 : &gC.csiphy0;
    if (!phyW->open(isFront ? kCsiphy2Pa : kCsiphy0Pa, 0x2000u)) return false;

    const CsiphyVariantParams vp = getCsiphyParams(cam);
    const uint32_t settle = isFront ? 40u : 30u; // E3 verified live Android settle counts @ 400 MHz timer
    const uint32_t exitVal = (gC.phyExitOverride >= 0)
        ? static_cast<uint32_t>(gC.phyExitOverride) : static_cast<uint32_t>(vp.resetExitVal);

    gC.st.phyOn = true;
    // 1. Hardware reset + version read (csiphy_reset_enter_reg_2_4_1)
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, 1u);
    IOSleep(6);
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, 0u);
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 6u, 2u);
    const uint32_t ver = mmioRd32(phyW->va, kPhyStatusBase + 4u * 12u) |
                         (mmioRd32(phyW->va, kPhyStatusBase + 4u * 13u) << 8) |
                         (mmioRd32(phyW->va, kPhyStatusBase + 4u * 14u) << 16) |
                         (mmioRd32(phyW->va, kPhyStatusBase + 4u * 15u) << 24);
    // Re-enter reset while configuring common & lane regs (exact camera.ko cam_csiphy_core_cfg order)
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, 1u);
    IODelay(25);

    // 2. Common registers (csiphy_common_reg_2_4_1 / ivy_front, type 1 + type 0x10 2-phase D-PHY)
    mmioWr32(phyW->va, 0x1084u, 0x00u);
    mmioWr32(phyW->va, 0x108cu, 0x00u);
    IODelay(2);
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 7u, vp.ctrl7Val); // 0x101c = 0x7a
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 6u, 0x01u);       // 0x1018 = 0x01

    // 3. Lane enable (cam_csiphy_update_lane_selection: 0x1014 = 0xd5)
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 5u, vp.laneEnable);

    // 4. Data lanes 0..3 (0x000, 0x400, 0x800, 0xc00) then clock lane (0xe00)
    //    Verified verbatim from cam_csiphy_program_lane_settings + oplus_cam_csiphy_config_dev:
    //    - Data lanes SKIP 0x28 in non-combo 4-lane D-PHY mode!
    //    - Clock lane runs common lane regs, THEN overrides 0x28=0x04, 0x00=0x80, 0x0c=0xff, 0x38=0x1f!
    static constexpr uint16_t kLaneBases[5] = { 0x000u, 0x400u, 0x800u, 0xc00u, 0xe00u };
    for (uint32_t l = 0u; l < 5u; ++l) {
        const uint16_t lb = kLaneBases[l];
        const bool isClk = (lb == 0xe00u);
        mmioWr32(phyW->va, lb + 0x94u, 0x00u);
        mmioWr32(phyW->va, lb + 0xa0u, 0x00u);
        mmioWr32(phyW->va, lb + 0x90u, 0x0fu);
        mmioWr32(phyW->va, lb + 0x98u, 0x08u);
        mmioWr32(phyW->va, lb + 0x94u, 0x07u);
        IODelay(vp.reg94DelayUs);
        mmioWr32(phyW->va, lb + 0x30u, 0x00u);
        mmioWr32(phyW->va, lb + 0x00u, vp.reg00Val);
        mmioWr32(phyW->va, lb + 0x38u, 0xfeu);
        mmioWr32(phyW->va, lb + 0x2cu, 0x01u);
        mmioWr32(phyW->va, lb + 0x34u, 0x0fu);
        mmioWr32(phyW->va, lb + 0x1cu, 0x0au);
        mmioWr32(phyW->va, lb + 0x14u, vp.reg14Val);
        mmioWr32(phyW->va, lb + 0x3cu, 0xb8u);
        mmioWr32(phyW->va, lb + 0x04u, vp.reg04Val);
        mmioWr32(phyW->va, lb + 0x20u, 0x00u);
        mmioWr32(phyW->va, lb + 0x08u, settle);
        mmioWr32(phyW->va, lb + 0x10u, 0x52u);
        if (isClk) {
            mmioWr32(phyW->va, lb + 0x28u, vp.reg28Clk); // 0x04!
            mmioWr32(phyW->va, lb + 0x00u, 0x80u);
            mmioWr32(phyW->va, lb + 0x0cu, 0xffu);
            mmioWr32(phyW->va, lb + 0x38u, 0x1fu);
        }
    }
    for (uint32_t n = 11u; n <= 21u; ++n) {
        mmioWr32(phyW->va, kPhyCtrlBase + 4u * n, 0u);
    }

    // 5. Release from reset (cam_csiphy_release_from_reset_state: 0x1000 = 0x02 for 2-phase D-PHY)
    mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, exitVal);
    IODelay(15);

    sm8845_usbcon_printf("[cam] csiphy%u: ver=0x%x settle=%u exit=0x%x ctrl0=0x%x ctrl5=0x%x clk28=0x%x lane0(+0=0x%x +4=0x%x +8=0x%x +14=0x%x)\r\n",
                         isFront ? 2u : 0u, ver, settle, exitVal,
                         mmioRd32(phyW->va, kPhyCtrlBase + 4u * 0u),
                         mmioRd32(phyW->va, kPhyCtrlBase + 4u * 5u),
                         mmioRd32(phyW->va, 0xe28u),
                         mmioRd32(phyW->va, 0x00u), mmioRd32(phyW->va, 0x04u),
                         mmioRd32(phyW->va, 0x08u), mmioRd32(phyW->va, 0x14u));
    return true;
}

__attribute__((noinline))
void camPhyOffLocked() {
    if (!gC.st.phyOn) return;
    MmioWin *phyW = (gC.st.cam == kCamFront) ? &gC.csiphy2 : &gC.csiphy0;
    if (phyW->va) {
        mmioWr32(phyW->va, kPhyCtrlBase + 4u * 5u, 0u);
        mmioWr32(phyW->va, kPhyCtrlBase + 4u * 6u, 0u);
        // Leave PHY cleanly in soft reset so Front <-> Rear switching is always glitch-free
        mmioWr32(phyW->va, kPhyCtrlBase + 4u * 0u, 1u);
        IODelay(30);
    }
    gC.st.phyOn = false;
}

static inline void wmSetSlotAddrLocked(uint32_t slot) {
    const uint32_t iova = kCamIovaBase + (slot % kCamRingSlots) * kCamSlotBytes;
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x04u, iova >> 8);
}

__attribute__((noinline))
bool camCsidAndWmOnLocked(CamId cam) {
    if (!gC.csid0.open(kCsid0Pa, 0x6000u) || !gC.tfe0.open(kTfe0Pa, 0x4000u)) return false;

    // 1. Reset CSID0
    gC.st.csidOn = true;
    mmioWr32(gC.csid0.va, kCsidTopClear, 0x9u);
    mmioWr32(gC.csid0.va, kCsidTopMask,  0x9u);
    mmioWr32(gC.csid0.va, kCsidBufClear, kBufDoneRdi0);
    mmioWr32(gC.csid0.va, kCsidBufMask,  kBufDoneRdi0);
    mmioWr32(gC.csid0.va, kCsidIrqCmd,   1u);
    mmioWr32(gC.csid0.va, kCsidRstCfg,   0x11u);
    mmioWr32(gC.csid0.va, kCsidRstCmd,   0x5u);
    bool rstDone = false;
    for (int t = 0; t < 200 && !rstDone; ++t) {
        rstDone = (mmioRd32(gC.csid0.va, kCsidTopStatus) & 1u) != 0u;
        if (!rstDone) IOSleep(1);
    }
    mmioWr32(gC.csid0.va, kCsidTopClear, 0x1u);
    mmioWr32(gC.csid0.va, kCsidIrqCmd,   1u);

    // 2. Program TFE0 WM[23] (RDI0) in frame mode and queue slots 0 & 1
    gC.st.wmOn = true;
    mmioWr32(gC.tfe0.va, kVfeCgc, 0x7ffffffu);
    mmioWr32(gC.tfe0.va, kVfeTestBus, 0u);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x08u, (gC.st.stride * gC.st.height) >> 8);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x0cu, 0xffffu);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x14u, 0xffffu);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x18u, 0u);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x38u, 0u);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x3cu, 1u);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x30u, 0u);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x34u, 1u);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x60u, 1u);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x64u, 0xffffffffu);
    mmioWr32(gC.tfe0.va, kVfeWm23 + 0x00u, 1u | (1u << 16));
    wmSetSlotAddrLocked(0u);
    wmSetSlotAddrLocked(1u);
    gC.st.queued = 2u;

    // 3. Configure CSID0 RX (phyIdx=2 front -> (2+1)<<20, phyIdx=0 rear -> (0+1)<<20) & RDI0 (RAW10 DT=0x2b)
    const uint32_t phyIdx = (cam == kCamFront) ? 2u : 0u;
    const uint32_t phySel = (gC.phySelOverride >= 0) ? static_cast<uint32_t>(gC.phySelOverride) : (phyIdx + 1u);
    mmioWr32(gC.csid0.va, kCsidRxCfg0, 3u | (0x3210u << 4) | (phySel << 20));
    mmioWr32(gC.csid0.va, kCsidRxCfg1, 1u);
    mmioWr32(gC.csid0.va, kCsidRdiCfg0, (1u << 6) | (1u << 8) | (1u << 5) | (0xfu << 12) | (0x2bu << 16));
    mmioWr32(gC.csid0.va, kCsidRdiCfg1, 1u << 15);
    mmioWr32(gC.csid0.va, kCsidRdiPixStore, (4u << 1) | 1u);
    mmioWr32(gC.csid0.va, kCsidRdiCtrl, 0u);
    mmioWr32(gC.csid0.va, kCsidRdiCfg0, mmioRd32(gC.csid0.va, kCsidRdiCfg0) | (1u << 31));
    mmioWr32(gC.csid0.va, kCsidRxClear,  0xffffffffu);
    mmioWr32(gC.csid0.va, kCsidRxMask,   0xffffffffu);
    mmioWr32(gC.csid0.va, kCsidRdiClear, 0xffffffffu);
    mmioWr32(gC.csid0.va, kCsidRdiMask,  0xffffffffu);
    mmioWr32(gC.csid0.va, kCsidBufClear, kBufDoneRdi0);
    mmioWr32(gC.csid0.va, kCsidBufMask,  kBufDoneRdi0);
    mmioWr32(gC.csid0.va, kCsidTopMask,  0xdu);
    mmioWr32(gC.csid0.va, kCsidIrqCmd,   1u);
    for (int k = 0; k < 2; ++k) {
        mmioWr32(gC.csid0.va, kCsidAupCmd, kRdi0Bit);
        mmioWr32(gC.csid0.va, kCsidRupAupCmd, 1u);
    }
    mmioWr32(gC.csid0.va, kCsidRupCmd, kRdi0Bit);
    mmioWr32(gC.csid0.va, kCsidRupAupCmd, 1u);
    mmioWr32(gC.csid0.va, kCsidRdiCtrl, 1u);

    sm8845_usbcon_printf("[cam] csid0+tfe0: rst=%u rxCfg0=0x%x rdiCfg0=0x%x wmCfg=0x%x wmIncr=0x%x\r\n",
                         rstDone ? 1u : 0u,
                         mmioRd32(gC.csid0.va, kCsidRxCfg0),
                         mmioRd32(gC.csid0.va, kCsidRdiCfg0),
                         mmioRd32(gC.tfe0.va, kVfeWm23),
                         mmioRd32(gC.tfe0.va, kVfeWm23 + 0x08u));
    return true;
}

__attribute__((noinline))
void camCsidAndWmOffLocked() {
    if (gC.st.wmOn && gC.tfe0.va) {
        mmioWr32(gC.tfe0.va, kVfeWm23 + 0x00u, 0u);
        gC.st.wmOn = false;
    }
    if (gC.st.csidOn && gC.csid0.va) {
        mmioWr32(gC.csid0.va, kCsidRdiCtrl, 0u);
        mmioWr32(gC.csid0.va, kCsidRdiCfg0, mmioRd32(gC.csid0.va, kCsidRdiCfg0) & ~(1u << 31));
        mmioWr32(gC.csid0.va, kCsidRupCmd, kRdi0Bit);
        mmioWr32(gC.csid0.va, kCsidRupAupCmd, 1u);
        mmioWr32(gC.csid0.va, kCsidRxMask,  0u);
        mmioWr32(gC.csid0.va, kCsidRdiMask, 0u);
        mmioWr32(gC.csid0.va, kCsidBufMask, 0u);
        mmioWr32(gC.csid0.va, kCsidTopMask, 0u);
        gC.st.csidOn = false;
    }
}

__attribute__((noinline))
bool applySensorExpGainLocked(CamId cam, uint32_t lines, uint32_t gainQ10, bool writeVts = true) {
    const bool isFront = (cam == kCamFront);
    BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
    const uint8_t addr7 = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
    const SmartSensExpRegs r = encodeSmartSensExposure(cam, lines, gC.st.vts, gainQ10);
    bool ok = true;
    if (writeVts) {
        ok &= i2c.writeReg8(addr7, 0x320eu, r.vtsHi);
        ok &= i2c.writeReg8(addr7, 0x320fu, r.vtsLo);
    }
    ok &= i2c.writeReg8(addr7, 0x3e00u, r.expHi);
    ok &= i2c.writeReg8(addr7, 0x3e01u, r.expMid);
    ok &= i2c.writeReg8(addr7, 0x3e02u, r.expLo);
    ok &= i2c.writeReg8(addr7, r.coarseGainAddr, r.coarseGain);
    ok &= i2c.writeReg8(addr7, r.fineGainAddr,   r.fineGain);
    return ok;
}

__attribute__((noinline))
bool configureSensorTableLocked(CamId cam) {
    const bool isFront = (cam == kCamFront);
    BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
    const uint8_t addr7 = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
    const CamRegWrite *baseTbl = isFront ? kFrontBaseInit : kRearBaseInit;
    const size_t baseN = isFront ? (sizeof(kFrontBaseInit) / sizeof(kFrontBaseInit[0]))
                                 : (sizeof(kRearBaseInit)  / sizeof(kRearBaseInit[0]));
    const CamRegWrite *modeTbl = isFront ? kFrontMode1632x1224 : kRearMode2104x1560;
    const size_t modeN = isFront ? (sizeof(kFrontMode1632x1224) / sizeof(kFrontMode1632x1224[0]))
                                 : (sizeof(kRearMode2104x1560)  / sizeof(kRearMode2104x1560[0]));

    uint32_t bad = 0u;
    for (size_t i = 0u; i < baseN; ++i) {
        if (!i2c.writeReg8(addr7, baseTbl[i].reg, baseTbl[i].val)) bad++;
        if (baseTbl[i].delayMs) IOSleep(baseTbl[i].delayMs);
    }
    for (size_t i = 0u; i < modeN; ++i) {
        if (!i2c.writeReg8(addr7, modeTbl[i].reg, modeTbl[i].val)) bad++;
        if (modeTbl[i].delayMs) IOSleep(modeTbl[i].delayMs);
    }
    if (!applySensorExpGainLocked(cam, gC.st.expLines, gC.st.gainQ10)) bad++;
    sm8845_usbcon_printf("[cam] sensor %s cfg: %u+%u regs bad=%u exp=%u gainQ10=0x%x\r\n",
                         isFront ? "front" : "rear",
                         static_cast<uint32_t>(baseN), static_cast<uint32_t>(modeN),
                         bad, gC.st.expLines, gC.st.gainQ10);
    return bad < 8u;
}

__attribute__((noinline))
void streamTeardownLocked() {
    const CamId cam = gC.st.cam;
    const bool isFront = (cam == kCamFront);

    // 1. Stop WM[23] + CSID0, then CSIPHY, then sensor stream off (exact iceland cam_down order)
    camCsidAndWmOffLocked();
    camPhyOffLocked();
    if (gC.st.sensorStreaming) {
        BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
        (void)i2c.writeReg8(isFront ? kFrontI2cAddr7 : kRearI2cAddr7, 0x0100u, 0x00u);
        IOSleep(35);
        gC.st.sensorStreaming = false;
    }

    // 2. SMMU window off while camera NoC clocks & MM1 still run
    smmuWindowOffLocked();

    // 3. Sensor power down WITHOUT collapsing TITAN_TOP_GDSC yet (branches/TFE0/PLLs still running!)
    if (gC.pwrMask & (1u << cam)) {
        powerDownSensorLocked(cam, false);
    }

    // 4. camcc branches off, TFE0_GDSC off
    if (gC.st.branchesOn && gC.camCc.va) {
        for (int i = static_cast<int>(gC.st.branchCount) - 1; i >= 0; --i) {
            const uint32_t off = gC.st.branchOffs[i];
            const uint32_t cur = mmioRd32(gC.camCc.va, off);
            mmioWr32(gC.camCc.va, off, (cur & ~1u) | (gC.st.savedBranches[i] & 1u));
        }
        gC.st.branchesOn = false;
    }
    (void)gdscSetLocked(kCamCcTfe0GdscOff, false, &gC.st.tfeGdscOn, &gC.st.tfeGdscSaved);

    // 5. Restore all 5 RCGs back to their saved XO configs BEFORE stopping PLL3 & PLL0!
    if (gC.st.rcgOn && gC.camCc.va) {
        for (uint32_t i = 0u; i < 5u; ++i) {
            if (gC.st.rcgCmdOffs[i] != 0u &&
                mmioRd32(gC.camCc.va, gC.st.rcgCmdOffs[i] + 4u) != gC.st.savedRcgCfg[i]) {
                (void)camRcgSetLocked(gC.st.rcgCmdOffs[i], gC.st.savedRcgCfg[i]);
            }
        }
        gC.st.rcgOn = false;
    }
    camPllOffLocked(kCamCcPll3, &gC.st.pll3Ours);
    camPllOffLocked(kCamCcPll0, &gC.st.pll0Ours);

    // 6. Now collapse TITAN_TOP_GDSC cleanly (only after all RCGs=XO and PLLs/TFE0/branches are OFF!)
    if (gC.titanGdscOn) {
        (void)setTitanTopGdscLocked(false);
    }

    // 7. Restore camcc AO CBCRs, then GCC AXI branches, then BCM MM1 + CSIPHY LDOs
    if (gC.st.aoCbcrOn && gC.camCc.va) {
        static constexpr uint32_t kAoCbcrs[4] = { 0x21398u, 0x21390u, 0x21364u, 0x21368u };
        for (uint32_t i = 0u; i < 4u; ++i) {
            if (mmioRd32(gC.camCc.va, kAoCbcrs[i]) != gC.st.savedAoCbcr[i]) {
                mmioWr32(gC.camCc.va, kAoCbcrs[i], gC.st.savedAoCbcr[i]);
            }
        }
        gC.st.aoCbcrOn = false;
    }
    if (gC.st.gccAxiOn && gC.gcc.va) {
        mmioWr32(gC.gcc.va, kGccCamHfAxiCloneCbcr, gC.st.savedGccHfAxiClone);
        mmioWr32(gC.gcc.va, kGccCamSfAxiCbcr,      gC.st.savedGccSfAxi);
        mmioWr32(gC.gcc.va, kGccCamHfAxiCbcr,      gC.st.savedGccHfAxi);
        mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & ~1u);
        gC.st.gccAxiOn = false;
    }
    if (gC.st.bcmOn) {
        (void)opd2515_rpmh_bcm_vote("MM1", 0u, 1);
        gC.st.bcmOn = false;
    }
    if (gC.st.csiLdoOn) {
        (void)opd2515_rpmh_vrm_vote_client("L2I_E0", OPD_VRM_CLIENT_CAMERA, 880u, 7u, 0);
        (void)opd2515_rpmh_vrm_vote_client("L2F_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 0);
        gC.st.csiLdoOn = false;
    }

    gC.st.active = false;
    updateShmHeaderLocked();
    IOLockWakeup(gC.lock, &gC.st.waitToken, false);
}

__attribute__((noinline))
void generatePatternFrame(uint8_t *slotBuf, uint32_t w, uint32_t h, uint32_t stride, uint64_t seq) {
    // Fast synthetic BGGR10 moving 8-bar test pattern (for Phase 4 pipeline testing without hardware light)
    static constexpr uint16_t kBarsR[8] = { 900, 900, 120, 120, 900, 900, 120, 120 };
    static constexpr uint16_t kBarsG[8] = { 900, 900, 900, 900, 120, 120, 120, 120 };
    static constexpr uint16_t kBarsB[8] = { 900, 120, 900, 120, 900, 120, 900, 120 };
    const uint32_t shift = static_cast<uint32_t>((seq * 16u) % w);
    for (uint32_t y = 0u; y < h; ++y) {
        uint8_t *row = slotBuf + static_cast<uint64_t>(y) * stride;
        const bool oddRow = (y & 1u) != 0u;
        for (uint32_t x = 0u; x + 3u < w; x += 4u) {
            const uint32_t bar = (((x + shift) % w) * 8u) / w;
            const uint16_t p0 = oddRow ? kBarsG[bar] : kBarsB[bar];
            const uint16_t p1 = oddRow ? kBarsR[bar] : kBarsG[bar];
            uint8_t *g = row + (x >> 2) * 5u;
            g[0] = static_cast<uint8_t>(p0 >> 2);
            g[1] = static_cast<uint8_t>(p1 >> 2);
            g[2] = static_cast<uint8_t>(p0 >> 2);
            g[3] = static_cast<uint8_t>(p1 >> 2);
            g[4] = static_cast<uint8_t>((p0 & 3u) | ((p1 & 3u) << 2) | ((p0 & 3u) << 4) | ((p1 & 3u) << 6));
        }
    }
}

__attribute__((noinline))
bool pollCsidOnceLocked() {
    if (!gC.csid0.va) return false;
    const uint32_t top = mmioRd32(gC.csid0.va, kCsidTopStatus);
    const uint32_t buf = mmioRd32(gC.csid0.va, kCsidBufStatus);
    const uint32_t rdi = mmioRd32(gC.csid0.va, kCsidRdiStatus);
    const uint32_t rx  = mmioRd32(gC.csid0.va, kCsidRxStatus);
    if ((top | buf | rdi | rx) == 0u) return false;
    if (top) mmioWr32(gC.csid0.va, kCsidTopClear, top);
    if (buf) mmioWr32(gC.csid0.va, kCsidBufClear, buf);
    if (rdi) mmioWr32(gC.csid0.va, kCsidRdiClear, rdi);
    if (rx)  mmioWr32(gC.csid0.va, kCsidRxClear,  rx);
    mmioWr32(gC.csid0.va, kCsidIrqCmd, 1u);
    if (rdi & kRdiSof)     gC.st.sofCnt++;
    if (rdi & kRdiEof)     gC.st.eofCnt++;
    if (rdi & kRdiRupDone) gC.st.rupCnt++;
    gC.st.rxBits  |= rx;
    gC.st.rdiBits |= rdi;
    return (buf & kBufDoneRdi0) != 0u;
}

__attribute__((noinline))
void markSlotSentinelLocked(uint32_t slot, uint32_t frameBytes) {
    if (!gC.shmBase || slot >= kCamRingSlots || frameBytes < 128u) return;
    uint8_t *p = gC.shmBase + kCamShmHeaderBytes + static_cast<size_t>(slot) * kCamSlotBytes;
    memset(p, kCamBufFillByte, 64u);
    memset(p + (frameBytes - 64u), kCamBufFillByte, 64u);
    cacheCleanInv(p, 64u);
    cacheCleanInv(p + (frameBytes - 64u), 64u);
}

__attribute__((noinline))
bool isSlotWholeLocked(uint32_t slot, uint32_t frameBytes) {
    if (!gC.shmBase || slot >= kCamRingSlots || frameBytes < 128u) return false;
    uint8_t *p = gC.shmBase + kCamShmHeaderBytes + static_cast<size_t>(slot) * kCamSlotBytes;
    cacheCleanInv(p, 64u);
    cacheCleanInv(p + (frameBytes - 64u), 64u);
    return isRingBufferFrameWhole(p, frameBytes, kCamBufFillByte);
}

__attribute__((noinline))
void queueSlotToWmLocked(uint32_t excludeSlot, uint32_t keepRecent, uint32_t frameBytes) {
    const uint32_t b = pickNextRingSlotProtected(
        &gC.st.queued, kCamRingSlots, gC.st.slotSeq, gC.st.frameSeq, excludeSlot, keepRecent);
    gC.st.slotFresh[b] = false;
    markSlotSentinelLocked(b, frameBytes);
    wmSetSlotAddrLocked(b);
    mmioWr32(gC.csid0.va, kCsidAupCmd, kRdi0Bit);
    mmioWr32(gC.csid0.va, kCsidRupAupCmd, 1u);
}

__attribute__((noinline))
void streamWorkerThread(void *, wait_result_t) {
    uint32_t aeCounter = 0u;
    uint64_t lastActivityNs = nowNs();
    uint64_t lastDoneNs = 0ULL;
    for (;;) {
        IOLockLock(gC.lock);
        if (!gC.st.active || gC.st.stopReq) {
            gC.st.threadRunning = false;
            IOLockWakeup(gC.lock, &gC.st.waitToken, false);
            IOLockUnlock(gC.lock);
            thread_terminate(current_thread());
            return;
        }
        if (gC.st.patternMode) {
            const uint32_t slot = static_cast<uint32_t>(gC.st.frameSeq % kCamRingSlots);
            uint8_t *dst = gC.shmBase + kCamShmHeaderBytes + static_cast<size_t>(slot) * kCamSlotBytes;
            generatePatternFrame(dst, gC.st.width, gC.st.height, gC.st.stride, gC.st.frameSeq + 1u);
            gC.st.latestSlot  = slot;
            gC.st.frameSeq++;
            gC.st.lastFrameNs = nowNs();
            updateShmHeaderLocked();
            IOLockWakeup(gC.lock, &gC.st.waitToken, false);
            IOLockUnlock(gC.lock);
            IOSleep(33);
            continue;
        }

        const uint32_t frameBytes = gC.st.stride * gC.st.height;
        const bool done = pollCsidOnceLocked();
        const uint64_t now = nowNs();
        if (!done) {
            // CSID1080/TFE0 WM[23] 2-deep ping/pong address FIFO watchdog:
            // If 2 BUF_DONE events merge under scheduler jitter and drain WM[23] to 0 addresses,
            // re-queueing 2 fresh protected slots immediately resumes streaming with zero freeze.
            const uint64_t idleNs = (now > lastActivityNs) ? (now - lastActivityNs) : 0ULL;
            const bool needRearm =
                (gC.st.frameSeq > 0ULL && idleNs >= 120000000ULL) ||
                (gC.st.frameSeq == 0ULL && idleNs >= 500000000ULL && gC.st.rearmCnt < 6u);
            if (needRearm) {
                queueSlotToWmLocked(kCamRingSlots, 2u, frameBytes);
                queueSlotToWmLocked(kCamRingSlots, 2u, frameBytes);
                gC.st.rearmCnt++;
                lastActivityNs = now;
                if (gC.st.rearmCnt <= 8u || (gC.st.rearmCnt % 20u) == 0u) {
                    sm8845_usbcon_printf(
                        "[cam] rearm #%u after seq=%llu (sof=%u eof=%u catchup=%u torn=%u rx=0x%x rdi=0x%x)\r\n",
                        gC.st.rearmCnt, static_cast<unsigned long long>(gC.st.frameSeq),
                        gC.st.sofCnt, gC.st.eofCnt, gC.st.catchupCnt, gC.st.tornCnt,
                        gC.st.rxBits, gC.st.rdiBits);
                }
            }
            IOLockUnlock(gC.lock);
            IOSleep(1);
            continue;
        }

        // Ignore sub-1ms stale BUF_DONE edge right after stream-on or prior completion
        if ((now - gC.st.streamStartNs) < 1000000ULL ||
            (lastDoneNs != 0ULL && (now - lastDoneNs) < 1000000ULL)) {
            IOLockUnlock(gC.lock);
            continue;
        }
        lastActivityNs = now;
        lastDoneNs     = now;

        // Identify the completed whole slot (starting from expected round-robin index)
        uint32_t doneSlot = kCamRingSlots;
        for (uint32_t k = 0u; k < kCamRingSlots; ++k) {
            const uint32_t b = (gC.st.expectSlot + k) % kCamRingSlots;
            if (!gC.st.slotFresh[b] && isSlotWholeLocked(b, frameBytes)) {
                doneSlot = b;
                break;
            }
        }
        // Catch-up: if another unannounced slot is already whole, two BUF_DONE events merged
        // into one sticky bit -> replenish WM[23] with an extra address immediately!
        if (doneSlot < kCamRingSlots) {
            for (uint32_t k = 1u; k < kCamRingSlots; ++k) {
                const uint32_t b = (doneSlot + k) % kCamRingSlots;
                if (!gC.st.slotFresh[b] && isSlotWholeLocked(b, frameBytes)) {
                    gC.st.catchupCnt++;
                    queueSlotToWmLocked(doneSlot, 1u, frameBytes);
                    break;
                }
            }
        }
        queueSlotToWmLocked(doneSlot, 1u, frameBytes);

        if (doneSlot == kCamRingSlots) {
            gC.st.tornCnt++;
            IOLockUnlock(gC.lock);
            continue;
        }

        // Snapshot frame metadata and release gC.lock BEFORE the 2.5-4.1 MiB cache invalidate
        // so wait_frame / cam status / stop never stall on cache maintenance!
        uint8_t *slotPtr    = gC.shmBase + kCamShmHeaderBytes + static_cast<size_t>(doneSlot) * kCamSlotBytes;
        const uint32_t w    = gC.st.width;
        const uint32_t h    = gC.st.height;
        const uint32_t strd = gC.st.stride;
        const uint32_t bl   = gC.st.blackLevel;
        const uint32_t vts  = gC.st.vts;
        const CamId    cam  = gC.st.cam;
        const bool     doAe = ((++aeCounter % 8u) == 0u);
        uint32_t newExp     = gC.st.expLines;
        uint32_t newGain    = gC.st.gainQ10;
        IOLockUnlock(gC.lock);

        cacheCleanInv(slotPtr, frameBytes);

        // Publish frame & wake userspace IMMEDIATELY (before AE I2C!) so every 8th frame has zero stutter!
        IOLockLock(gC.lock);
        if (!gC.st.active || gC.st.stopReq) {
            gC.st.threadRunning = false;
            IOLockWakeup(gC.lock, &gC.st.waitToken, false);
            IOLockUnlock(gC.lock);
            thread_terminate(current_thread());
            return;
        }
        gC.st.slotFresh[doneSlot] = true;
        gC.st.latestSlot          = doneSlot;
        gC.st.frameSeq++;
        gC.st.slotSeq[doneSlot]   = gC.st.frameSeq;
        gC.st.expectSlot          = (doneSlot + 1u) % kCamRingSlots;
        gC.st.lastFrameNs         = nowNs();
        (void)smmuReadFsrLocked();
        updateShmHeaderLocked();
        IOLockWakeup(gC.lock, &gC.st.waitToken, false);
        IOLockUnlock(gC.lock);

        // Run ultra-fast subsampled AE (<0.05 ms) AFTER userspace is already debayering this frame!
        if (doAe) {
            const uint32_t gMean8 = measureRaw10GreenMean8(slotPtr, w, h, strd, bl);
            if (stepAutoExposure(&newExp, &newGain, vts, gMean8)) {
                IOLockLock(gC.lock);
                if (gC.st.active && !gC.st.stopReq && gC.st.cam == cam) {
                    if (applySensorExpGainLocked(cam, newExp, newGain, false)) {
                        gC.st.expLines = newExp;
                        gC.st.gainQ10  = newGain;
                    }
                }
                IOLockUnlock(gC.lock);
            }
        }
    }
}

__attribute__((noinline))
bool startStreamLocked(CamId cam) {
    if (gC.st.active) {
        if (gC.st.cam == cam) return true;
        // Cleanly stop previous camera before switching
        gC.st.stopReq = true;
        IOLockUnlock(gC.lock);
        for (int t = 0; t < 200; ++t) {
            IOLockLock(gC.lock);
            const bool running = gC.st.threadRunning;
            IOLockUnlock(gC.lock);
            if (!running) break;
            IOSleep(2);
        }
        IOLockLock(gC.lock);
        streamTeardownLocked();
    }

    if (!ensureShmAllocatedLocked()) {
        sm8845_usbcon_printf("[cam] stream: 16 MiB ring alloc failed\r\n");
        return false;
    }

    const bool isFront = (cam == kCamFront);
    const bool keepPat = gC.st.patternMode;
    bzero(&gC.st, sizeof(gC.st));
    gC.st.cam         = cam;
    gC.st.patternMode = keepPat;
    gC.st.width       = isFront ? kFrontBinW : kRearBinW;
    gC.st.height      = isFront ? kFrontBinH : kRearBinH;
    gC.st.stride      = raw10Stride16(gC.st.width);
    gC.st.vts         = (gC.vtsOverride > 0) ? static_cast<uint32_t>(gC.vtsOverride)
                                             : (isFront ? kFrontBinVts30 : kRearBinVts30);
    gC.st.blackLevel  = isFront ? 65u : 64u;
    gC.st.expLines    = isFront ? 900u : 1100u;
    gC.st.gainQ10     = 0x1000u; // 4x initial analog gain

    // Fill slot guards with 0xa5 for extent measurement
    for (uint32_t s = 0u; s < kCamRingSlots; ++s) {
        uint8_t *p = gC.shmBase + kCamShmHeaderBytes + static_cast<size_t>(s) * kCamSlotBytes;
        memset(p, kCamBufFillByte, kCamSlotBytes);
        cacheCleanInv(p, kCamSlotBytes);
    }

    if (!gC.st.patternMode) {
        if (!gC.gcc.open(kGccPa, kGccMapSize) || !gC.camCc.open(kCamCcPa, 0x30000u)) {
            return false;
        }
        // 1. Power + BCM MM1 + CSIPHY LDOs
        uint32_t a = 0u, idx = 0u;
        (void)opd2515_rpmh_arc_vote("mxc.lvl",  320u, &a, &idx);
        (void)opd2515_rpmh_arc_vote("mmcx.lvl", 320u, &a, &idx);
        (void)opd2515_rpmh_arc_vote("mx.lvl",   320u, &a, &idx);
        (void)opd2515_rpmh_bcm_vote("MM1", (1u << 30) | (1u << 29) | 1u, 1);
        gC.st.bcmOn = true;
        (void)opd2515_rpmh_vrm_vote_client("L2F_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 1);
        (void)opd2515_rpmh_vrm_vote_client("L2I_E0", OPD_VRM_CLIENT_CAMERA,  880u, 7u, 1);
        gC.st.csiLdoOn = true;

        // 2. GCC camera branches (save AXI values so teardown restores cleanly)
        mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) | 1u);
        mmioWr32(gC.gcc.va, kGccCamAhbCbcr,     mmioRd32(gC.gcc.va, kGccCamAhbCbcr)     | 1u);
        mmioWr32(gC.gcc.va, kGccCamXoCbcr,      mmioRd32(gC.gcc.va, kGccCamXoCbcr)      | 1u);
        (void)waitMask(gC.gcc.va, kGccCamAhbCbcr, 1u << 31, 0u, 2000u);
        gC.st.savedGccHfAxi      = mmioRd32(gC.gcc.va, kGccCamHfAxiCbcr);
        gC.st.savedGccSfAxi      = mmioRd32(gC.gcc.va, kGccCamSfAxiCbcr);
        gC.st.savedGccHfAxiClone = mmioRd32(gC.gcc.va, kGccCamHfAxiCloneCbcr);
        mmioWr32(gC.gcc.va, kGccCamHfAxiCbcr,      gC.st.savedGccHfAxi      | 1u);
        mmioWr32(gC.gcc.va, kGccCamSfAxiCbcr,      gC.st.savedGccSfAxi      | 1u);
        mmioWr32(gC.gcc.va, kGccCamHfAxiCloneCbcr, gC.st.savedGccHfAxiClone | 1u);
        (void)waitMask(gC.gcc.va, kGccCamHfAxiCbcr, 1u << 31, 0u, 2000u);
        gC.st.gccAxiOn = true;

        // 3. camcc always-on CBCRs (saved!) + TITAN_TOP_GDSC + PLL0 (1200 MHz) + PLL3 (720.56 MHz)
        static constexpr uint32_t kAoCbcrs[4] = { 0x21398u, 0x21390u, 0x21364u, 0x21368u };
        for (uint32_t i = 0u; i < 4u; ++i) {
            gC.st.savedAoCbcr[i] = mmioRd32(gC.camCc.va, kAoCbcrs[i]);
            mmioWr32(gC.camCc.va, kAoCbcrs[i], gC.st.savedAoCbcr[i] | 1u);
        }
        gC.st.aoCbcrOn = true;

        if (!setTitanTopGdscLocked(true)) {
            sm8845_usbcon_printf("[cam] stream: TITAN_TOP_GDSC failed\r\n");
            streamTeardownLocked();
            return false;
        }
        if (!camPllOnLocked(kCamCcPll0, 0x3eu, 0x8000u, 0x8408u, &gC.st.pll0Ours) ||
            !camPllOnLocked(kCamCcPll3, 0x25u, 0x8777u, 0x0408u, &gC.st.pll3Ours)) {
            sm8845_usbcon_printf("[cam] stream: PLL0/PLL3 lock failed\r\n");
            streamTeardownLocked();
            return false;
        }

        // 4. RCGs (save XO configs BEFORE switching to PLL0/PLL3 so teardown restores cleanly!)
        const uint32_t phyTimerCmd = isFront ? 0x20044u : 0x20000u;
        const uint32_t rcgOffs[5]  = { 0x21064u, 0x212a4u, phyTimerCmd, 0x21018u, 0x212ccu };
        const uint32_t rcgCfgs[5]  = {
            (1u << 8) | 5u,                // cphy_rx 400 MHz
            (1u << 8) | 5u,                // csid 400 MHz
            (3u << 8) | 1u,                // csi2/0phytimer 400 MHz
            (6u << 8) | 1u,                // tfe_0 360.28 MHz
            (1u << 20) | (2u << 8) | 3u,   // camnoc_rt_axi 300 MHz
        };
        bool rcgOk = true;
        for (uint32_t i = 0u; i < 5u; ++i) {
            gC.st.rcgCmdOffs[i]  = rcgOffs[i];
            gC.st.savedRcgCfg[i] = mmioRd32(gC.camCc.va, rcgOffs[i] + 4u);
            rcgOk &= camRcgSetLocked(rcgOffs[i], rcgCfgs[i]);
        }
        gC.st.rcgOn = true;
        if (!rcgOk || !gdscSetLocked(kCamCcTfe0GdscOff, true, &gC.st.tfeGdscOn, &gC.st.tfeGdscSaved)) {
            sm8845_usbcon_printf("[cam] stream: RCG/TFE0_GDSC failed\r\n");
            streamTeardownLocked();
            return false;
        }

        static constexpr struct { uint32_t off; uint8_t wait; } kBaseBranches[] = {
            { 0x2137cu, 1 }, { 0x2136cu, 1 }, { 0x21348u, 0 },
            { 0x212e4u, 1 }, { 0x212f8u, 0 }, { 0x21330u, 1 },
            { 0x2105cu, 1 }, { 0x21030u, 1 }, { 0x21040u, 1 },
            { 0x210bcu, 0 }, { 0x21120u, 0 }, { 0x212bcu, 1 },
            { 0x20020u, 1 },
        };
        gC.st.branchCount = 0u;
        for (size_t i = 0u; i < sizeof(kBaseBranches) / sizeof(kBaseBranches[0]); ++i) {
            const uint32_t off = kBaseBranches[i].off;
            gC.st.branchOffs[gC.st.branchCount]    = off;
            gC.st.savedBranches[gC.st.branchCount] = mmioRd32(gC.camCc.va, off);
            gC.st.branchCount++;
            mmioWr32(gC.camCc.va, off, mmioRd32(gC.camCc.va, off) | 1u);
            if (kBaseBranches[i].wait && !waitMask(gC.camCc.va, off, 1u << 31, 0u, 500u)) {
                sm8845_usbcon_printf("[cam] stream: branch 0x%x stuck OFF (0x%x)\r\n", off, mmioRd32(gC.camCc.va, off));
                gC.st.branchesOn = true;
                streamTeardownLocked();
                return false;
            }
        }
        const uint32_t phyBranches[2] = { isFront ? 0x2005cu : 0x20018u, isFront ? 0x20060u : 0x2001cu };
        for (uint32_t off : phyBranches) {
            gC.st.branchOffs[gC.st.branchCount]    = off;
            gC.st.savedBranches[gC.st.branchCount] = mmioRd32(gC.camCc.va, off);
            gC.st.branchCount++;
            mmioWr32(gC.camCc.va, off, mmioRd32(gC.camCc.va, off) | 1u);
            if (!waitMask(gC.camCc.va, off, 1u << 31, 0u, 500u)) {
                sm8845_usbcon_printf("[cam] stream: phy branch 0x%x stuck OFF\r\n", off);
                gC.st.branchesOn = true;
                streamTeardownLocked();
                return false;
            }
        }
        gC.st.branchesOn = true;

        // 5. Dynamic SMMU window (CB in [10..77], SMR in [16..127], SID 0x1c00)
        if (!smmuWindowOnLocked()) {
            streamTeardownLocked();
            return false;
        }

        // 6. Sensor power up + register table programming
        uint16_t cid = 0u;
        if (!powerUpSensorLocked(cam, &cid) || !configureSensorTableLocked(cam)) {
            sm8845_usbcon_printf("[cam] stream: sensor %s init failed (cid=0x%04x)\r\n",
                                 isFront ? "front" : "rear", cid);
            streamTeardownLocked();
            return false;
        }

        // 7. Arm TFE0 WM[23] + CSID0 + CSIPHY2/0, then trigger sensor STREAM ON (0x0100 = 1)
        if (!camCsidAndWmOnLocked(cam) || !camPhyOnLocked(cam)) {
            streamTeardownLocked();
            return false;
        }
        BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
        if (!i2c.writeReg8(isFront ? kFrontI2cAddr7 : kRearI2cAddr7, 0x0100u, 0x01u)) {
            sm8845_usbcon_printf("[cam] stream: 0x0100=1 NACK\r\n");
            streamTeardownLocked();
            return false;
        }
        gC.st.sensorStreaming = true;
    }

    gC.st.active        = true;
    gC.st.stopReq       = false;
    gC.st.threadRunning = true;
    gC.st.streamStartNs = nowNs();
    updateShmHeaderLocked();

    thread_t th = nullptr;
    if (kernel_thread_start(streamWorkerThread, nullptr, &th) != KERN_SUCCESS) {
        gC.st.threadRunning = false;
        streamTeardownLocked();
        return false;
    }
    thread_deallocate(th);
    sm8845_usbcon_printf("[cam] stream ON %s %ux%u stride=%u smmu(cb=%u smr=%u) pat=%u\r\n",
                         isFront ? "front" : "rear", gC.st.width, gC.st.height, gC.st.stride,
                         gC.st.smmuBank, gC.st.smmuSmr, gC.st.patternMode ? 1u : 0u);
    return true;
}

__attribute__((noinline))
void stopStreamWaitUnlocked() {
    IOLockLock(gC.lock);
    if (!gC.st.active) {
        IOLockUnlock(gC.lock);
        return;
    }
    gC.st.stopReq = true;
    IOLockUnlock(gC.lock);
    for (int t = 0; t < 300; ++t) {
        IOLockLock(gC.lock);
        const bool running = gC.st.threadRunning;
        IOLockUnlock(gC.lock);
        if (!running) break;
        IOSleep(2);
    }
    IOLockLock(gC.lock);
    streamTeardownLocked();
    IOLockUnlock(gC.lock);
}

__attribute__((noinline))
void grabFramesUnlocked(CamId cam, uint32_t wantFrames) {
    if (wantFrames < 2u) wantFrames = 2u;
    if (wantFrames > 30u) wantFrames = 30u;
    const char *name = (cam == kCamFront) ? "front" : "rear";

    IOLockLock(gC.lock);
    const bool ok = startStreamLocked(cam);
    IOLockUnlock(gC.lock);
    if (!ok) {
        sm8845_usbcon_printf("[cam] grab %s: startStream FAILED\r\n", name);
        return;
    }

    const uint64_t t0 = nowNs();
    uint64_t seq = 0u;
    for (uint32_t waitMs = 0u; waitMs < 3500u; waitMs += 20u) {
        IOLockLock(gC.lock);
        seq = gC.st.frameSeq;
        IOLockUnlock(gC.lock);
        if (seq >= wantFrames) break;
        IOSleep(20);
    }
    const uint64_t elapsedMs = (nowNs() - t0) / 1000000ULL;

    IOLockLock(gC.lock);
    const uint32_t slot   = gC.st.latestSlot;
    const uint32_t w      = gC.st.width;
    const uint32_t h      = gC.st.height;
    const uint32_t stride = gC.st.stride;
    const uint32_t bl     = gC.st.blackLevel;
    const uint32_t sof    = gC.st.sofCnt;
    const uint32_t eof    = gC.st.eofCnt;
    const uint32_t rup    = gC.st.rupCnt;
    const uint32_t rxB    = gC.st.rxBits;
    const uint32_t rdiB   = gC.st.rdiBits;
    const uint32_t fsr    = smmuReadFsrLocked();
    const uint32_t bank   = gC.st.smmuBank;
    const uint32_t smr    = gC.st.smmuSmr;
    const uint8_t *frame  = gC.shmBase + kCamShmHeaderBytes + static_cast<size_t>(slot) * kCamSlotBytes;

    uint32_t extent = kCamSlotBytes;
    while (extent > 0u && frame[extent - 1u] == kCamBufFillByte) extent--;
    const uint32_t expectedBytes = stride * h;
    measureRaw10Frame(frame, w, h, stride, bl, 4u, &gBayStats);

    const uint32_t fps10 = (elapsedMs > 0ULL && seq > 0ULL)
        ? static_cast<uint32_t>((seq * 10000ULL) / elapsedMs) : 0u;

    sm8845_usbcon_printf(
        "[cam] grab %s: frames=%llu/%u in %llums (%u.%u fps) sof=%u eof=%u rup=%u rx=0x%x rdi=0x%x "
        "smmu(cb=%u smr=%u fsr=0x%x) slot=%u extent=%u/%u first=%02x%02x%02x%02x%02x\r\n",
        name, static_cast<unsigned long long>(seq), wantFrames, static_cast<unsigned long long>(elapsedMs),
        fps10 / 10u, fps10 % 10u, sof, eof, rup, rxB, rdiB, bank, smr, fsr,
        slot, extent, expectedBytes, frame[0], frame[1], frame[2], frame[3], frame[4]);
    sm8845_usbcon_printf(
        "[cam] grab %s stats: B=%u/%u.%u/%u Gb=%u/%u.%u/%u Gr=%u/%u.%u/%u R=%u/%u.%u/%u gMean8=%u\r\n",
        name,
        gBayStats.min[0], gBayStats.mean10[0] / 10u, gBayStats.mean10[0] % 10u, gBayStats.max[0],
        gBayStats.min[1], gBayStats.mean10[1] / 10u, gBayStats.mean10[1] % 10u, gBayStats.max[1],
        gBayStats.min[2], gBayStats.mean10[2] / 10u, gBayStats.mean10[2] % 10u, gBayStats.max[2],
        gBayStats.min[3], gBayStats.mean10[3] / 10u, gBayStats.mean10[3] % 10u, gBayStats.max[3],
        gBayStats.greenMean8);

    // Rich live diagnostic if 0 frames arrived (single-boot observability)
    if (seq == 0ULL && !gC.st.patternMode) {
        const bool isFront = (cam == kCamFront);
        BitBangI2c i2c = { isFront ? &gC.fSda : &gC.rSda, isFront ? &gC.fScl : &gC.rScl };
        const uint8_t a7 = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
        uint8_t r0100 = 0xffu, r36e9 = 0xffu, r37f9 = 0xffu;
        (void)i2c.readReg16(a7, 0x0100u, &r0100, 1u);
        (void)i2c.readReg16(a7, 0x36e9u, &r36e9, 1u);
        (void)i2c.readReg16(a7, 0x37f9u, &r37f9, 1u);
        MmioWin *phyW = isFront ? &gC.csiphy2 : &gC.csiphy0;
        sm8845_usbcon_printf(
            "[cam] diag %s: sens(0100=%02x 36e9=%02x 37f9=%02x) phy(c0=%x s0=%x s1=%x s2=%x s3=%x 1184=%x) "
            "csid(top=%x rx=%x hdr=%x rdi=%x) wm(cfg=%x addr=%x)\r\n",
            name, r0100, r36e9, r37f9,
            phyW->va ? mmioRd32(phyW->va, kPhyCtrlBase) : 0u,
            phyW->va ? mmioRd32(phyW->va, kPhyStatusBase + 0u) : 0u,
            phyW->va ? mmioRd32(phyW->va, kPhyStatusBase + 4u) : 0u,
            phyW->va ? mmioRd32(phyW->va, kPhyStatusBase + 8u) : 0u,
            phyW->va ? mmioRd32(phyW->va, kPhyStatusBase + 12u) : 0u,
            phyW->va ? mmioRd32(phyW->va, 0x1184u) : 0u,
            gC.csid0.va ? mmioRd32(gC.csid0.va, kCsidTopStatus) : 0u,
            gC.csid0.va ? mmioRd32(gC.csid0.va, kCsidRxStatus) : 0u,
            gC.csid0.va ? mmioRd32(gC.csid0.va, 0x8a0u) : 0u,
            gC.csid0.va ? mmioRd32(gC.csid0.va, kCsidRdiStatus) : 0u,
            gC.tfe0.va ? mmioRd32(gC.tfe0.va, kVfeWm23) : 0u,
            gC.tfe0.va ? mmioRd32(gC.tfe0.va, kVfeWm23 + 4u) : 0u);
    }

    // 48x12 ASCII thumbnail of green channel
    if (seq > 0ULL && extent > 0u) {
        static constexpr char kShade[] = " .:-=+*#%@";
        uint32_t white = (gBayStats.max[1] > bl) ? (gBayStats.max[1] - bl) : 1u;
        if (white < 32u) white = 32u;
        for (uint32_t ty = 0u; ty < 12u; ++ty) {
            const uint32_t y0 = ty * (h / 12u);
            for (uint32_t tx = 0u; tx < 48u; ++tx) {
                const uint32_t x0 = tx * (w / 48u);
                const uint8_t *row = frame + static_cast<uint64_t>(y0 & ~1u) * stride;
                const uint32_t v = raw10UnpackPixel(row, x0 | 1u);
                const uint32_t lv = (v > bl) ? (v - bl) : 0u;
                uint32_t idx = (lv * 9u) / white;
                if (idx > 9u) idx = 9u;
                gThumbLine[tx] = kShade[idx];
            }
            gThumbLine[48] = '\0';
            sm8845_usbcon_printf("[cam] thumb |%s|\r\n", gThumbLine);
        }
    }
    IOLockUnlock(gC.lock);

    stopStreamWaitUnlocked();
    IOLockLock(gC.lock);
    const bool pass = (seq >= 2ULL) && (extent >= (w * 10u / 8u) * h / 2u) && ((fsr & ~0x600u) == 0u) && (gC.pwrMask == 0u);
    sm8845_usbcon_printf("[cam] grab %s done: pwrAfter=%u titanGdsc=%u %s\r\n",
                         name, gC.pwrMask, gC.titanGdscOn ? 1u : 0u, pass ? "OK" : "FAIL");
    IOLockUnlock(gC.lock);
}

// ---- Phase 2 Read-Only Probe & Survey ----
__attribute__((noinline))
void probeSensorLocked(CamId cam) {
    const bool isFront = (cam == kCamFront);
    const char *name = isFront ? "front" : "rear";
    const uint16_t expectId = isFront ? kSc820csChipId : kSc1320csChipId;

    uint16_t chipId = 0u;
    const bool ok = powerUpSensorLocked(cam, &chipId);
    TlmmPin *mclk = isFront ? &gC.fMclk : &gC.rMclk;
    uint8_t vanaOn44 = 0u;
    if (gC.vanaObs.va) (void)spmiRead8(gC.vanaObs.va, 0x44u, &vanaOn44);
    const uint32_t mclkCbcrOn = gC.mclkCc.va ? mmioRd32(gC.mclkCc.va, isFront ? kMclk4CbcrOff : kMclk2CbcrOff) : 0u;
    uint32_t mclkOnes = 0u;
    for (int i = 0; i < 200; ++i) mclkOnes += mclk->readIn();

    powerDownSensorLocked(cam);
    gC.probeCount++;

    uint8_t vanaOff44 = 0u;
    if (gC.vanaObs.va) (void)spmiRead8(gC.vanaObs.va, 0x44u, &vanaOff44);
    sm8845_usbcon_printf(
        "[cam] probe %s: mclk(cbcr=0x%x pin=%u/200) vana44(on=0x%02x off=0x%02x) "
        "addr7=0x%02x chipId=0x%04x(exp=0x%04x) pwrAfter=%u %s\r\n",
        name, mclkCbcrOn, mclkOnes, vanaOn44, vanaOff44,
        isFront ? gC.frontAddr7Found : gC.rearAddr7Found, chipId, expectId,
        gC.pwrMask, (ok && chipId == expectId) ? "OK" : "FAIL");
}

__attribute__((noinline))
void surveyCamCcLocked() {
    if (!gC.gcc.open(kGccPa, kGccMapSize) || !gC.camCc.open(kCamCcPa, 0x30000u)) return;
    uint32_t a1 = 0u, i1 = 0u, a2 = 0u, i2 = 0u;
    const int rMxc  = opd2515_rpmh_arc_vote("mxc.lvl",  256u, &a1, &i1);
    const int rMmcx = opd2515_rpmh_arc_vote("mmcx.lvl", 256u, &a2, &i2);
    sm8845_usbcon_printf(
        "[cam] camcc: arc(mxc=%d mmcx=%d) pll0(m=0x%x L=0x%x) pll3(m=0x%x L=0x%x) tfe0G=0x%x titanG=0x%x\r\n",
        rMxc, rMmcx,
        mmioRd32(gC.camCc.va, 0x0000u), mmioRd32(gC.camCc.va, 0x0010u),
        mmioRd32(gC.camCc.va, 0x3000u), mmioRd32(gC.camCc.va, 0x3010u),
        mmioRd32(gC.camCc.va, kCamCcTfe0GdscOff), mmioRd32(gC.camCc.va, kCamCcTitanGdscOff));
}

__attribute__((noinline))
int cmdCam(const char *line) {
    if (!line || strncmp(line, "cam", 3) != 0) return 0;
    if (line[3] != '\0' && line[3] != ' ') return 0;
    const char *arg = line + 3;
    while (*arg == ' ') ++arg;

    if (strncmp(arg, "grab front", 10) == 0) {
        uint32_t n = 6u;
        if (arg[10] == ' ') {
            uint32_t v = 0u;
            for (const char *p = arg + 11; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            if (v > 0u) n = v;
        }
        grabFramesUnlocked(kCamFront, n);
        return 1;
    }
    if (strncmp(arg, "grab rear", 9) == 0) {
        uint32_t n = 6u;
        if (arg[9] == ' ') {
            uint32_t v = 0u;
            for (const char *p = arg + 10; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            if (v > 0u) n = v;
        }
        grabFramesUnlocked(kCamRear, n);
        return 1;
    }
    if (strcmp(arg, "stream stop") == 0 || strcmp(arg, "off") == 0) {
        stopStreamWaitUnlocked();
        IOLockLock(gC.lock);
        if (gC.pwrMask & (1u << kCamFront)) powerDownSensorLocked(kCamFront);
        if (gC.pwrMask & (1u << kCamRear))  powerDownSensorLocked(kCamRear);
        sm8845_usbcon_printf("[cam] off pwr=%u active=%u\r\n", gC.pwrMask, gC.st.active ? 1u : 0u);
        IOLockUnlock(gC.lock);
        return 1;
    }

    IOLockLock(gC.lock);
    if (*arg == '\0' || strcmp(arg, "status") == 0) {
        sm8845_usbcon_printf(
            "[cam] ready pwr=%u active=%u(cam=%u seq=%llu sof=%u eof=%u rearm=%u catchup=%u torn=%u pat=%u) probes=%u front=0x%04x(@0x%02x) rear=0x%04x(@0x%02x) vanaApid=%d(wr=%u)\r\n",
            gC.pwrMask, gC.st.active ? 1u : 0u, static_cast<uint32_t>(gC.st.cam),
            static_cast<unsigned long long>(gC.st.frameSeq),
            gC.st.sofCnt, gC.st.eofCnt, gC.st.rearmCnt, gC.st.catchupCnt, gC.st.tornCnt,
            gC.st.patternMode ? 1u : 0u,
            gC.probeCount, gC.frontChipId, gC.frontAddr7Found, gC.rearChipId, gC.rearAddr7Found,
            gC.vanaApid, gC.vanaWrOk ? 1u : 0u);
    } else if (strcmp(arg, "cc") == 0) {
        surveyCamCcLocked();
    } else if (strcmp(arg, "probe front") == 0) {
        probeSensorLocked(kCamFront);
    } else if (strcmp(arg, "probe rear") == 0) {
        probeSensorLocked(kCamRear);
    } else if (strcmp(arg, "stream start front") == 0) {
        (void)startStreamLocked(kCamFront);
    } else if (strcmp(arg, "stream start rear") == 0) {
        (void)startStreamLocked(kCamRear);
    } else if (strcmp(arg, "pattern on") == 0) {
        gC.st.patternMode = true;
        sm8845_usbcon_printf("[cam] pattern=1\r\n");
    } else if (strcmp(arg, "pattern off") == 0) {
        gC.st.patternMode = false;
        sm8845_usbcon_printf("[cam] pattern=0\r\n");
    } else if (strncmp(arg, "phyexit ", 8) == 0) {
        const char *p = arg + 8;
        if (strcmp(p, "auto") == 0) {
            gC.phyExitOverride = -1;
        } else {
            uint32_t v = 0u;
            for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            gC.phyExitOverride = static_cast<int32_t>(v);
        }
        sm8845_usbcon_printf("[cam] phyExitOverride=%d\r\n", gC.phyExitOverride);
    } else if (strncmp(arg, "physel ", 7) == 0) {
        const char *p = arg + 7;
        if (strcmp(p, "auto") == 0) {
            gC.phySelOverride = -1;
        } else {
            uint32_t v = 0u;
            for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            gC.phySelOverride = static_cast<int32_t>(v);
        }
        sm8845_usbcon_printf("[cam] phySelOverride=%d\r\n", gC.phySelOverride);
    } else if (strncmp(arg, "vts ", 4) == 0) {
        const char *p = arg + 4;
        if (strcmp(p, "auto") == 0) {
            gC.vtsOverride = -1;
        } else {
            uint32_t v = 0u;
            for (; *p >= '0' && *p <= '9'; ++p) v = v * 10u + static_cast<uint32_t>(*p - '0');
            gC.vtsOverride = static_cast<int32_t>(v);
        }
        sm8845_usbcon_printf("[cam] vtsOverride=%d\r\n", gC.vtsOverride);
    } else {
        sm8845_usbcon_printf("[cam] usage: cam status|cc|probe front|probe rear|grab front [n]|grab rear [n]|stream start|stop|pattern on|off|phyexit <n>|physel <n>|vts <n>|off\r\n");
    }
    IOLockUnlock(gC.lock);
    return 1;
}

void sampleCamHwMon(void *, Opd2515SubsysEntryV1 *out) {
    if (!out) return;
    IOLockLock(gC.lock);
    out->health = gC.st.active ? OPD_SUBSYS_HEALTH_OK :
                  ((gC.frontChipId == kSc820csChipId || gC.rearChipId == kSc1320csChipId)
                       ? OPD_SUBSYS_HEALTH_OK : OPD_SUBSYS_HEALTH_OFF);
    char vbuf[24];
    snprintf(vbuf, sizeof(vbuf), "0x%04x", gC.frontChipId);
    opd_subsys_add_kv(out, "front_id", vbuf, "");
    snprintf(vbuf, sizeof(vbuf), "0x%04x", gC.rearChipId);
    opd_subsys_add_kv(out, "rear_id", vbuf, "");
    snprintf(vbuf, sizeof(vbuf), "%llu", static_cast<unsigned long long>(gC.st.frameSeq));
    opd_subsys_add_kv(out, "frames", vbuf, "");
    snprintf(out->summary, sizeof(out->summary),
             "SC820CS=0x%04x SC1320CS=0x%04x %s seq=%llu",
             gC.frontChipId, gC.rearChipId,
             gC.st.active ? (gC.st.cam == kCamFront ? "STREAM(front)" : "STREAM(rear)") : "IDLE",
             static_cast<unsigned long long>(gC.st.frameSeq));
    IOLockUnlock(gC.lock);
}

} // namespace

// ---- C Bridge for Opd2515CameraService (IOUserClient) ----
extern "C" int opd2515_camera_uc_get_caps(uint64_t out[4]) {
    if (!out || !gC.lock) return -1;
    IOLockLock(gC.lock);
    (void)ensureShmAllocatedLocked();
    updateShmHeaderLocked();
    out[0] = (gC.st.active ? 1ULL : 0ULL) | (gC.st.patternMode ? 2ULL : 0ULL);
    out[1] = static_cast<uint64_t>(gC.frontChipId) | (static_cast<uint64_t>(gC.rearChipId) << 16);
    out[2] = currentDisplayRotDeg();
    out[3] = kCamShmTotalBytes;
    IOLockUnlock(gC.lock);
    return 0;
}

extern "C" int opd2515_camera_uc_start(uint32_t cam_id, uint32_t, uint64_t out[4]) {
    if (!gC.lock || cam_id >= kCamCount) return -1;
    IOLockLock(gC.lock);
    const bool ok = startStreamLocked(static_cast<CamId>(cam_id));
    if (ok) {
        gC.st.clientRefCnt++;
        if (out) {
            out[0] = gC.st.width;
            out[1] = gC.st.height;
            out[2] = gC.st.stride;
            out[3] = kCamSlotBytes;
        }
    }
    IOLockUnlock(gC.lock);
    return ok ? 0 : -2;
}

extern "C" void opd2515_camera_uc_stop(uint32_t) {
    if (!gC.lock) return;
    IOLockLock(gC.lock);
    if (gC.st.clientRefCnt > 0u) gC.st.clientRefCnt--;
    const bool shouldStop = (gC.st.clientRefCnt == 0u && gC.st.active);
    IOLockUnlock(gC.lock);
    if (shouldStop) stopStreamWaitUnlocked();
}

extern "C" int opd2515_camera_uc_wait_frame(uint64_t last_seq, uint32_t timeout_ms, uint64_t out[4]) {
    if (!gC.lock || !out) return -1;
    if (timeout_ms > 2000u) timeout_ms = 2000u;
    uint64_t absDeadline = 0ULL;
    clock_interval_to_deadline(timeout_ms, kMillisecondScale, &absDeadline);
    IOLockLock(gC.lock);
    for (;;) {
        if (!gC.st.active) {
            IOLockUnlock(gC.lock);
            return -2;
        }
        if (gC.st.frameSeq > last_seq) {
            out[0] = gC.st.frameSeq;
            out[1] = gC.st.latestSlot;
            out[2] = gC.st.lastFrameNs;
            out[3] = currentDisplayRotDeg();
            IOLockUnlock(gC.lock);
            return 0;
        }
        const int w = IOLockSleepDeadline(gC.lock, &gC.st.waitToken, absDeadline, THREAD_ABORTSAFE);
        if (w == THREAD_TIMED_OUT) {
            IOLockUnlock(gC.lock);
            return 1; // timeout
        }
        if (w == THREAD_INTERRUPTED) {
            IOLockUnlock(gC.lock);
            return -3;
        }
    }
}

extern "C" int opd2515_camera_uc_get_stats(uint64_t out[4]) {
    if (!gC.lock || !out) return -1;
    IOLockLock(gC.lock);
    out[0] = gC.st.frameSeq;
    out[1] = gC.st.drops;
    out[2] = gC.st.smmuBank;
    out[3] = gC.st.smmuLastFsr;
    IOLockUnlock(gC.lock);
    return 0;
}

extern "C" void *opd2515_camera_uc_get_shm_desc(void) {
    if (!gC.lock) return nullptr;
    IOLockLock(gC.lock);
    (void)ensureShmAllocatedLocked();
    updateShmHeaderLocked();
    void *d = gC.shmDesc;
    IOLockUnlock(gC.lock);
    return d;
}

extern "C" void opd2515_camera_init(void) {
    if (gC.inited) return;
    gC.inited = true;
    gC.phyExitOverride = -1;
    gC.phySelOverride  = -1;
    gC.vtsOverride     = -1;
    gC.lock = IOLockAlloc();
    if (!gC.lock) return;

    sm8845_usbcon_register_cmd(cmdCam);
    sm8845_usbcon_register_reset_hook(opd2515_camera_emergency_off);

    static const Opd2515HwMonProvider kProv = {
        "camera", "前后双摄 (SC820CS/SC1320CS)", OPD_SUBSYS_CAT_MEDIA, -1, nullptr, sampleCamHwMon
    };
    (void)opd2515_hwmon_register(&kProv);

    opd2515_camera_publish_service();
    sm8845_usbcon_printf("[cam] init: registered `cam` cmd, hwmon & Opd2515Camera IOService (lazy OFF)\r\n");
}

extern "C" void opd2515_camera_set_screen_off(int off) {
    if (!gC.lock || off == 0) return;
    stopStreamWaitUnlocked();
    IOLockLock(gC.lock);
    if (gC.pwrMask & (1u << kCamFront)) powerDownSensorLocked(kCamFront);
    if (gC.pwrMask & (1u << kCamRear))  powerDownSensorLocked(kCamRear);
    IOLockUnlock(gC.lock);
}

extern "C" void opd2515_camera_emergency_off(void) {
    if (gC.st.wmOn && gC.tfe0.va) mmioWr32(gC.tfe0.va, kVfeWm23, 0u);
    if (gC.fRst.w.va) gC.fRst.setOutput(false);
    if (gC.rRst.w.va) gC.rRst.setOutput(false);
    if (gC.vanaWrOk && gC.vanaChn.va) {
        (void)spmiWrite8(gC.vanaChn.va, 0x44u, 0x00u);
    }
    gC.pwrMask = 0u;
    gC.st.active = false;
}
