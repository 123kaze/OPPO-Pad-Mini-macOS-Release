// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): A5.2 Read-Only Front (SC820CS) & Rear (SC1320CS) Camera Probe
// + CAMCC Read-Only Offset Survey (foundation for Phase 3 streaming & Phase 4 CMIO).
//
// Strictly verified (E3) from capture/live.dts & capture/camera-groundtruth/:
//   - Front 8MP (SC820CS, 0x3107=0xd154): 7-bit I2C 0x10 (GPIO0 SDA / GPIO1 SCL, eGPIO!),
//       RESET=GPIO3 (eGPIO, active-LOW), MCLK4=GPIO93 (cambistmclkcc 0x4070/4074/4088),
//       rails: L8B_E0(1.8V), L11B_E0(1.2V), PM8550VE@6 GPIO5 (PPID 0x68c, cam_vana).
//   - Rear 13MP (SC1320CS, 0x3107=0xc658): 7-bit I2C 0x36 (GPIO113 SDA / GPIO114 SCL),
//       RESET=GPIO90 (active-LOW), MCLK2=GPIO91 (cambistmclkcc 0x4038/403c/4050),
//       rails: L8B_E0(1.8V), L11B_E0(1.2V), L14B_E0(2.8V), PM8550VE@6 GPIO5 (PPID 0x68c).
//   - 100% OFF at boot: zero hardware writes until explicit `cam probe front|rear` or `cam cc`.

#include "Opd2515CameraProto.h"
#include "Opd2515HwMon.h"
#include "Opd2515Rproc.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "Opd2515Camera.h"
#include <sys/systm.h>
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
}

using namespace opd2515_cam;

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

constexpr uint32_t kTlmmOeBit     = 1u << 9;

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
        uint32_t n = (v & ~0x3ffu) | (pull & 3u) | kTlmmOeBit; // func=0, drv=2mA, OE=1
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
    // Open-drain helpers for bit-bang I2C: high = input w/ pull-up, low = output 0.
    void odRelease() {
        if (!w.va) return;
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | 3u; // pull-up, func=0, OE=0
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    void odDriveLow() {
        if (!w.va) return;
        mmioWr32(w.va, 0x04u, 0u);
        uint32_t v = mmioRd32(w.va, 0x00u);
        uint32_t n = (v & ~0x3ffu) | 3u | kTlmmOeBit; // pull-up, func=0, OE=1
        if (v & kTlmmEgpioPresentBit) n |= kTlmmEgpioEnableBit;
        mmioWr32(w.va, 0x00u, n);
    }
    uint32_t readIn() const {
        return w.va ? (mmioRd32(w.va, 0x04u) & 1u) : 1u;
    }
};

// Open-drain TLMM Bit-Bang I2C (~100 kHz, 5 us half-period) with 9-clock bus unwedge.
struct BitBangI2c {
    TlmmPin *sda;
    TlmmPin *scl;

    static inline void halfDelay() { IODelay(5); }

    void initBus() {
        sda->saveOnce();
        scl->saveOnce();
        sda->odRelease();
        scl->odRelease();
        halfDelay();
        // 9-clock unwedge if SDA is stuck low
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
            // Brief clock-stretch tolerance (max 200 us)
            for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(5);
            halfDelay();
            scl->odDriveLow();
        }
        sda->odRelease();
        halfDelay();
        scl->odRelease();
        for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(5);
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
            for (int t = 0; t < 40 && scl->readIn() == 0u; ++t) IODelay(5);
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

    // 16-bit big-endian register read (SmartSens SC820CS / SC1320CS & 24Cxx EEPROM).
    bool readReg16(uint8_t addr7, uint16_t reg, uint8_t *buf, uint32_t len) {
        start();
        if (!writeByte(static_cast<uint8_t>((addr7 << 1) | 0u))) { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg >> 8)))          { stop(); return false; }
        if (!writeByte(static_cast<uint8_t>(reg & 0xffu)))       { stop(); return false; }
        // Repeated START
        start();
        if (!writeByte(static_cast<uint8_t>((addr7 << 1) | 1u))) { stop(); return false; }
        for (uint32_t i = 0u; i < len; ++i) {
            buf[i] = readByte(i + 1u < len);
        }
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
};

static CamState gC = {};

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

// Control PM8550VE@6 GPIO5 (PPID 0x68c, camera_main_front_avdd_ldo).
// Verified from capture/camera-groundtruth/snapshots/01_idle/spmi_regs.txt:
//   0x40=0x01 (OUTPUT), 0x41=0x01 (VIN-1), 0x44=0x00(LOW)/0x80(HIGH), 0x45=0x01 (push-pull high), 0x46=0x80 (EN).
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

constexpr uint32_t kCamCcTitanGdscOff = 0x21334u;
constexpr uint32_t kGdscCollapseBit   = 1u << 0;
constexpr uint32_t kGdscRetainBit     = 1u << 11;
constexpr uint32_t kGdscWaitsMask     = (0xfu << 20) | (0xfu << 16) | (0xfu << 12);
constexpr uint32_t kGdscWaitsVal      = (2u << 20) | (2u << 16) | (0xfu << 12);
constexpr uint32_t kGdscCfgUpBit      = 1u << 16;
constexpr uint32_t kGdscCfgDownBit    = 1u << 15;

__attribute__((noinline))
bool setTitanTopGdscLocked(bool on) {
    if (!gC.camCc.open(kCamCcPa, 0x30000u)) return false;
    if (on) {
        if (gC.titanGdscOn) return true;
        uint32_t a = 0u, idx = 0u;
        (void)opd2515_rpmh_arc_vote("mxc.lvl",  256u, &a, &idx);
        (void)opd2515_rpmh_arc_vote("mmcx.lvl", 256u, &a, &idx);
        (void)opd2515_rpmh_arc_vote("mx.lvl",   256u, &a, &idx);
        gC.titanGdscSaved = mmioRd32(gC.camCc.va, kCamCcTitanGdscOff);
        uint32_t v = (gC.titanGdscSaved & ~(kGdscWaitsMask | 6u)) | kGdscWaitsVal;
        mmioWr32(gC.camCc.va, kCamCcTitanGdscOff, v);
        mmioWr32(gC.camCc.va, kCamCcTitanGdscOff, v & ~kGdscCollapseBit);
        for (int i = 0; i < 200; ++i) {
            if (mmioRd32(gC.camCc.va, kCamCcTitanGdscOff + 4u) & kGdscCfgUpBit) break;
            IODelay(10);
        }
        IODelay(2);
        mmioWr32(gC.camCc.va, kCamCcTitanGdscOff,
                 mmioRd32(gC.camCc.va, kCamCcTitanGdscOff) | kGdscRetainBit);
        gC.titanGdscOn = (mmioRd32(gC.camCc.va, kCamCcTitanGdscOff + 4u) & kGdscCfgUpBit) != 0u;
        return gC.titanGdscOn;
    } else {
        if (!gC.titanGdscOn) return true;
        mmioWr32(gC.camCc.va, kCamCcTitanGdscOff,
                 mmioRd32(gC.camCc.va, kCamCcTitanGdscOff) | kGdscCollapseBit);
        for (int i = 0; i < 200; ++i) {
            if (mmioRd32(gC.camCc.va, kCamCcTitanGdscOff + 4u) & kGdscCfgDownBit) break;
            IODelay(10);
        }
        const uint32_t restoreMask = kGdscWaitsMask | kGdscRetainBit | 6u;
        const uint32_t cur = mmioRd32(gC.camCc.va, kCamCcTitanGdscOff);
        mmioWr32(gC.camCc.va, kCamCcTitanGdscOff,
                 (cur & ~restoreMask) | (gC.titanGdscSaved & restoreMask));
        gC.titanGdscOn = false;
        return true;
    }
}

__attribute__((noinline))
bool setMclkLocked(CamId cam, bool on) {
    if (!gC.gcc.open(kGccPa, kGccMapSize)) return false;
    if (!gC.mclkCc.open(kCamBistMclkCcPa, 0x6000u)) return false;
    const uint32_t cmdOff  = (cam == kCamFront) ? kMclk4CmdOff  : kMclk2CmdOff;
    const uint32_t cfgOff  = (cam == kCamFront) ? kMclk4CfgOff  : kMclk2CfgOff;
    const uint32_t cbcrOff = (cam == kCamFront) ? kMclk4CbcrOff : kMclk2CbcrOff;

    if (on) {
        // 1. Enable GCC camera AHB/XO/bist_mclk_ahb branches + uncollapse TITAN_TOP_GDSC
        //    (verified on SM8845P silicon: MCLK2/MCLK4 output branches sit inside TITAN_TOP!).
        if (!setTitanTopGdscLocked(true)) return false;
        mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) | 1u);
        mmioWr32(gC.gcc.va, kGccCamAhbCbcr,     mmioRd32(gC.gcc.va, kGccCamAhbCbcr)     | 1u);
        mmioWr32(gC.gcc.va, kGccCamXoCbcr,      mmioRd32(gC.gcc.va, kGccCamXoCbcr)      | 1u);
        for (int i = 0; i < 200 && (mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & (1u << 31)); ++i) IODelay(10);

        // 2. Verify cambistmclkcc is responding (not gated to 0)
        const uint32_t cbcrPre = mmioRd32(gC.mclkCc.va, cbcrOff);
        if (cbcrPre == 0u) return false;

        // 3. Exact Android cambistmclkcc-canoe.ko + regmap_cambistmclkcc_active.txt sequence:
        //    - Enable 0x40e0 (cam_bist_mclk_cc_canoe_probe: regmap_update_bits(0x40e0, 1, 1))
        //    - Configure RCG CFG = 0x00100001 (HW_CLK_CTRL bit 20 | XO src=0 | div=1), trigger CMD update
        //    - Enable MCLK CBCR (0x4050 rear / 0x4088 front) and wait CLK_OFF(bit 31)==0.
        mmioWr32(gC.mclkCc.va, 0x40e0u, mmioRd32(gC.mclkCc.va, 0x40e0u) | 1u);
        for (int i = 0; i < 100 && (mmioRd32(gC.mclkCc.va, 0x40e0u) & (1u << 31)); ++i) IODelay(10);
        mmioWr32(gC.mclkCc.va, cfgOff,  0x00100001u);
        mmioWr32(gC.mclkCc.va, cmdOff,  mmioRd32(gC.mclkCc.va, cmdOff) | 1u);
        for (int i = 0; i < 100 && (mmioRd32(gC.mclkCc.va, cmdOff) & 1u); ++i) IODelay(10);
        mmioWr32(gC.mclkCc.va, cbcrOff, mmioRd32(gC.mclkCc.va, cbcrOff) | 1u);
        for (int i = 0; i < 200; ++i) {
            const uint32_t v = mmioRd32(gC.mclkCc.va, cbcrOff);
            if ((v & 1u) != 0u && (v & (1u << 31)) == 0u) return true;
            IODelay(10);
        }
        return false;
    } else {
        if ((mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & (1u << 31)) == 0u) {
            mmioWr32(gC.mclkCc.va, cbcrOff, mmioRd32(gC.mclkCc.va, cbcrOff) & ~1u);
            for (int i = 0; i < 200; ++i) {
                if ((mmioRd32(gC.mclkCc.va, cbcrOff) & (1u << 31)) != 0u) break;
                IODelay(10);
            }
            mmioWr32(gC.mclkCc.va, cmdOff, mmioRd32(gC.mclkCc.va, cmdOff) & ~2u);
        }
        return true;
    }
}

__attribute__((noinline))
void powerDownSensorLocked(CamId cam) {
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
        (void)setTitanTopGdscLocked(false);
        if (gC.gcc.va) {
            mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) & ~1u);
        }
    }
}

__attribute__((noinline))
void probeSensorLocked(CamId cam) {
    const bool isFront = (cam == kCamFront);
    const char *name = isFront ? "front" : "rear";
    const uint8_t expectAddr = isFront ? kFrontI2cAddr7 : kRearI2cAddr7;
    const uint16_t expectId  = isFront ? kSc820csChipId : kSc1320csChipId;

    // 1. Open TLMM pins
    TlmmPin *sda  = isFront ? &gC.fSda  : &gC.rSda;
    TlmmPin *scl  = isFront ? &gC.fScl  : &gC.rScl;
    TlmmPin *rst  = isFront ? &gC.fRst  : &gC.rRst;
    TlmmPin *mclk = isFront ? &gC.fMclk : &gC.rMclk;

    if (!sda->open(isFront ? kFrontSdaGpio : kRearSdaGpio) ||
        !scl->open(isFront ? kFrontSclGpio : kRearSclGpio) ||
        !rst->open(isFront ? kFrontResetGpio : kRearResetGpio) ||
        !mclk->open(isFront ? kFrontMclkGpio : kRearMclkGpio)) {
        sm8845_usbcon_printf("[cam] probe %s: TLMM map failed\r\n", name);
        return;
    }

    // 2. Hold RESET LOW, power up rails (vio 1.8V -> vana -> vdig 1.2V [+ vaf 2.8V rear]), enable 19.2MHz MCLK
    rst->setOutput(false);
    const int rVio  = opd2515_rpmh_vrm_vote_client("L8B_E0",  OPD_VRM_CLIENT_CAMERA, 1800u, 7u, 1);
    const int rVana = setVanaGpioLocked(true);
    IOSleep(1);
    const int rVdig = opd2515_rpmh_vrm_vote_client("L11B_E0", OPD_VRM_CLIENT_CAMERA, 1200u, 7u, 1);
    int rVaf = 0;
    if (!isFront) {
        rVaf = opd2515_rpmh_vrm_vote_client("L14B_E0", OPD_VRM_CLIENT_CAMERA, 2800u, 7u, 1);
    }
    gC.pwrMask |= (1u << cam);
    IOSleep(2);

    mclk->setFunc(1u, 0u); // func1: cam_asc_mclk4 (GPIO93) or cam_mclk (GPIO91)
    const bool mclkOk = setMclkLocked(cam, true);
    IOSleep(2);

    // 3. Release active-LOW RESET -> HIGH and wait sensor boot time (>= 10 ms)
    rst->setOutput(true, isFront ? 0u : 3u);
    IOSleep(10);

    // 4. Read-only Chip ID (0x3107, 2 bytes BE) via open-drain bit-bang I2C
    BitBangI2c i2c = { sda, scl };
    i2c.initBus();

    uint8_t idBuf[2] = { 0u, 0u };
    uint8_t foundAddr = 0u;
    bool ok = i2c.readReg16(expectAddr, kScRegChipId, idBuf, 2u);
    if (ok) {
        foundAddr = expectAddr;
    } else {
        // Fallback probe of common SmartSens 7-bit addresses (0x10, 0x20, 0x29, 0x30, 0x36)
        static constexpr uint8_t kCands[] = { 0x10u, 0x20u, 0x29u, 0x30u, 0x36u };
        for (size_t i = 0u; i < sizeof(kCands); ++i) {
            if (kCands[i] == expectAddr) continue;
            if (i2c.readReg16(kCands[i], kScRegChipId, idBuf, 2u)) {
                foundAddr = kCands[i];
                ok = true;
                break;
            }
        }
    }
    const uint16_t chipId = static_cast<uint16_t>((static_cast<uint16_t>(idBuf[0]) << 8) | idBuf[1]);

    // Optional RO EEPROM ping/header check on Front (0x50)
    uint8_t eeBuf[4] = { 0u, 0u, 0u, 0u };
    bool eeOk = false;
    if (isFront) {
        eeOk = i2c.readReg16(kFrontEepromAddr7, 0x0000u, eeBuf, 4u);
    }

    // If probe failed, scan all 7-bit addresses 0x08..0x77 for instant diagnostics
    uint8_t scanHits[8] = {};
    uint32_t scanCnt = 0u;
    if (!ok) {
        for (uint8_t a = 0x08u; a <= 0x77u; ++a) {
            if (i2c.ping(a) && scanCnt < 8u) scanHits[scanCnt++] = a;
        }
    }

    uint8_t vanaOn44 = 0u;
    if (gC.vanaObs.va) (void)spmiRead8(gC.vanaObs.va, 0x44u, &vanaOn44);
    const uint32_t mclkCmdOn  = gC.mclkCc.va ? mmioRd32(gC.mclkCc.va, isFront ? kMclk4CmdOff  : kMclk2CmdOff)  : 0u;
    const uint32_t mclkCfgOn  = gC.mclkCc.va ? mmioRd32(gC.mclkCc.va, isFront ? kMclk4CfgOff  : kMclk2CfgOff)  : 0u;
    const uint32_t mclkCbcrOn = gC.mclkCc.va ? mmioRd32(gC.mclkCc.va, isFront ? kMclk4CbcrOff : kMclk2CbcrOff) : 0u;
    const uint32_t mclk40e0   = gC.mclkCc.va ? mmioRd32(gC.mclkCc.va, 0x40e0u) : 0u;
    const uint32_t mclk40f8   = gC.mclkCc.va ? mmioRd32(gC.mclkCc.va, 0x40f8u) : 0u;
    const uint32_t gccBistOn  = gC.gcc.va ? mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) : 0u;
    uint32_t mclkOnes = 0u;
    for (int i = 0; i < 200; ++i) mclkOnes += mclk->readIn();

    // 5. Immediately power everything back down to 0!
    powerDownSensorLocked(cam);

    gC.probeCount++;
    if (isFront && ok) { gC.frontChipId = chipId; gC.frontAddr7Found = foundAddr; }
    if (!isFront && ok) { gC.rearChipId = chipId; gC.rearAddr7Found = foundAddr; }

    uint8_t vanaOff44 = 0u;
    if (gC.vanaObs.va) (void)spmiRead8(gC.vanaObs.va, 0x44u, &vanaOff44);

    sm8845_usbcon_printf(
        "[cam] probe %s: rails(vio=%d vana=%d vdig=%d vaf=%d) mclk=%u(cmd=0x%x cfg=0x%x cbcr=0x%x e0=0x%x f8=0x%x pin=%u/200 gccBist=0x%x) "
        "vana44(on=0x%02x off=0x%02x) addr7=0x%02x chipId=0x%04x(exp=0x%04x) ee=%u(%02x%02x%02x%02x) pwrAfter=%u %s\r\n",
        name, rVio, rVana, rVdig, rVaf, mclkOk ? 1u : 0u, mclkCmdOn, mclkCfgOn, mclkCbcrOn, mclk40e0, mclk40f8, mclkOnes, gccBistOn,
        vanaOn44, vanaOff44, foundAddr, chipId, expectId,
        eeOk ? 1u : 0u, eeBuf[0], eeBuf[1], eeBuf[2], eeBuf[3],
        gC.pwrMask, (ok && chipId == expectId) ? "OK" : "FAIL");
    if (!ok) {
        sm8845_usbcon_printf("[cam] probe %s I2C scan (%u hits): %02x %02x %02x %02x %02x %02x\r\n",
                             name, scanCnt, scanHits[0], scanHits[1], scanHits[2],
                             scanHits[3], scanHits[4], scanHits[5]);
    }
}

// Pure read-only survey of GCC camera AXI, cambistmclkcc, and camcc@0x0956d000 offsets for Phase 3.
__attribute__((noinline))
void surveyCamCcLocked() {
    if (!gC.gcc.open(kGccPa, kGccMapSize) ||
        !gC.mclkCc.open(kCamBistMclkCcPa, 0x6000u) ||
        !gC.camCc.open(kCamCcPa, 0x30000u)) {
        sm8845_usbcon_printf("[cam] camcc: MMIO map failed\r\n");
        return;
    }
    const uint32_t hfAxi0 = mmioRd32(gC.gcc.va, kGccCamHfAxiCbcr);
    const uint32_t sfAxi0 = mmioRd32(gC.gcc.va, kGccCamSfAxiCbcr);
    const uint32_t m2Cfg  = mmioRd32(gC.mclkCc.va, kMclk2CfgOff);
    const uint32_t m2Cbcr = mmioRd32(gC.mclkCc.va, kMclk2CbcrOff);
    const uint32_t m4Cfg  = mmioRd32(gC.mclkCc.va, kMclk4CfgOff);
    const uint32_t m4Cbcr = mmioRd32(gC.mclkCc.va, kMclk4CbcrOff);

    // Vote mxc + mmcx NOM (same as Opd2515VideoProbe Boot #106) so camcc registers are readable without abort.
    uint32_t a1 = 0u, i1 = 0u, a2 = 0u, i2 = 0u;
    const int rMxc  = opd2515_rpmh_arc_vote("mxc.lvl",  256u, &a1, &i1);
    const int rMmcx = opd2515_rpmh_arc_vote("mmcx.lvl", 256u, &a2, &i2);

    // Read camcc key candidate offsets (compare vs kaanapali: PLL0=0x0, PLL3=0x3000, TFE0_GDSCR=0x21004, TITAN_GDSCR=0x21334)
    const uint32_t pll0Mode  = mmioRd32(gC.camCc.va, 0x0000u);
    const uint32_t pll0L     = mmioRd32(gC.camCc.va, 0x0010u);
    const uint32_t pll3Mode  = mmioRd32(gC.camCc.va, 0x3000u);
    const uint32_t pll3L     = mmioRd32(gC.camCc.va, 0x3010u);
    const uint32_t kTfe0G    = mmioRd32(gC.camCc.va, 0x21004u);
    const uint32_t kTitanG   = mmioRd32(gC.camCc.va, 0x21334u);
    const uint32_t kCsidRcg  = mmioRd32(gC.camCc.va, 0x212a4u);
    const uint32_t kCphyRcg  = mmioRd32(gC.camCc.va, 0x21064u);
    const uint32_t kCsidCbcr = mmioRd32(gC.camCc.va, 0x212bcu);

    sm8845_usbcon_printf(
        "[cam] camcc: gcc(hf=0x%x sf=0x%x) mclk2(cfg=0x%x cbcr=0x%x) mclk4(cfg=0x%x cbcr=0x%x) "
        "arc(mxc=%d mmcx=%d)\r\n",
        hfAxi0, sfAxi0, m2Cfg, m2Cbcr, m4Cfg, m4Cbcr, rMxc, rMmcx);
    sm8845_usbcon_printf(
        "[cam] camcc-probe: pll0(m=0x%x L=0x%x) pll3(m=0x%x L=0x%x) "
        "21004=0x%x 21334=0x%x 212a4=0x%x 21064=0x%x 212bc=0x%x\r\n",
        pll0Mode, pll0L, pll3Mode, pll3L, kTfe0G, kTitanG, kCsidRcg, kCphyRcg, kCsidCbcr);

    // Compact scan of 0x21000..0x21400 (TFE0..2, cphy_rx, csid, camnoc_rt, TITAN_TOP, top_ahb)
    uint32_t printed = 0u;
    sm8845_usbcon_printf("[cam] camcc-nz(0x21000..0x21400):");
    for (uint32_t off = 0x21000u; off < 0x21400u && printed < 96u; off += 4u) {
        const uint32_t v = mmioRd32(gC.camCc.va, off);
        if (v != 0u) {
            sm8845_usbcon_printf(" %x=%x", off, v);
            printed++;
        }
    }
    sm8845_usbcon_printf("\r\n");
}

__attribute__((noinline))
int cmdCam(const char *line) {
    if (!line || strncmp(line, "cam", 3) != 0) return 0;
    if (line[3] != '\0' && line[3] != ' ') return 0;

    const char *arg = line + 3;
    while (*arg == ' ') ++arg;

    IOLockLock(gC.lock);
    if (*arg == '\0' || strcmp(arg, "status") == 0) {
        sm8845_usbcon_printf(
            "[cam] ready pwr=%u probes=%u front=0x%04x(@0x%02x) rear=0x%04x(@0x%02x) vanaApid=%d(wr=%u)\r\n",
            gC.pwrMask, gC.probeCount,
            gC.frontChipId, gC.frontAddr7Found,
            gC.rearChipId, gC.rearAddr7Found,
            gC.vanaApid, gC.vanaWrOk ? 1u : 0u);
    } else if (strcmp(arg, "cc") == 0) {
        surveyCamCcLocked();
    } else if (strcmp(arg, "probe front") == 0) {
        probeSensorLocked(kCamFront);
    } else if (strcmp(arg, "probe rear") == 0) {
        probeSensorLocked(kCamRear);
    } else if (strcmp(arg, "mclktest") == 0) {
        if (gC.gcc.open(kGccPa, kGccMapSize) && gC.mclkCc.open(kCamBistMclkCcPa, 0x6000u) && gC.camCc.open(kCamCcPa, 0x30000u)) {
            uint32_t a = 0u, idx = 0u;
            mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) | 1u);
            mmioWr32(gC.gcc.va, kGccCamAhbCbcr,     mmioRd32(gC.gcc.va, kGccCamAhbCbcr)     | 1u);
            mmioWr32(gC.gcc.va, kGccCamXoCbcr,      mmioRd32(gC.gcc.va, kGccCamXoCbcr)      | 1u);
            mmioWr32(gC.mclkCc.va, 0x40e0u, mmioRd32(gC.mclkCc.va, 0x40e0u) | 1u);
            IODelay(100);
            // Step A: exact Android regmap_cambistmclkcc_active state (CFG=0x00100001, CMD|=1, CBCR|=1)
            mmioWr32(gC.mclkCc.va, kMclk4CfgOff, 0x00100001u);
            mmioWr32(gC.mclkCc.va, kMclk4CmdOff, mmioRd32(gC.mclkCc.va, kMclk4CmdOff) | 1u);
            IODelay(100);
            mmioWr32(gC.mclkCc.va, kMclk4CbcrOff, mmioRd32(gC.mclkCc.va, kMclk4CbcrOff) | 1u);
            IODelay(200);
            const uint32_t stA = mmioRd32(gC.mclkCc.va, kMclk4CbcrOff);
            const uint32_t cmdA = mmioRd32(gC.mclkCc.va, kMclk4CmdOff);
            // Step B: raise mx.lvl=384, mxc.lvl=256, mmcx.lvl=256
            const int rMx = opd2515_rpmh_arc_vote("mx.lvl", 384u, &a, &idx);
            const int rMxc = opd2515_rpmh_arc_vote("mxc.lvl", 256u, &a, &idx);
            const int rMmcx = opd2515_rpmh_arc_vote("mmcx.lvl", 256u, &a, &idx);
            IODelay(200);
            const uint32_t stB = mmioRd32(gC.mclkCc.va, kMclk4CbcrOff);
            // Step C: configure PLL0 standby regs matching regmap_cambistmclkcc.txt
            mmioWr32(gC.mclkCc.va, 0x0010u, 0x00000032u);
            mmioWr32(gC.mclkCc.va, 0x001cu, 0x12000000u);
            mmioWr32(gC.mclkCc.va, 0x0020u, 0x00890263u);
            mmioWr32(gC.mclkCc.va, 0x0024u, 0x1af04237u);
            mmioWr32(gC.mclkCc.va, 0x0000u, 0x00000006u);
            IODelay(200);
            const uint32_t stC = mmioRd32(gC.mclkCc.va, kMclk4CbcrOff);
            // Step D: try TITAN_TOP_GDSC on briefly + check
            const uint32_t g0 = mmioRd32(gC.camCc.va, 0x21334u);
            mmioWr32(gC.camCc.va, 0x21334u, g0 & ~1u);
            IODelay(500);
            const uint32_t stD = mmioRd32(gC.mclkCc.va, kMclk4CbcrOff);
            const uint32_t g1 = mmioRd32(gC.camCc.va, 0x21334u);
            mmioWr32(gC.camCc.va, 0x21334u, g0);
            // Step E: also try GCC 0x9f004/0x9f024/0x26014/0x26028/0x26040
            const uint32_t r9f004 = mmioRd32(gC.gcc.va, 0x9f004u);
            const uint32_t r9f024 = mmioRd32(gC.gcc.va, 0x9f024u);
            // Restore MCLK4 off
            mmioWr32(gC.mclkCc.va, kMclk4CbcrOff, mmioRd32(gC.mclkCc.va, kMclk4CbcrOff) & ~1u);
            sm8845_usbcon_printf(
                "[cam] mclktest: A(cbcr=0x%x cmd=0x%x) B(mx=%d mxc=%d mmcx=%d cbcr=0x%x) "
                "C(pll0 cbcr=0x%x) D(titan %x->%x cbcr=0x%x) gcc(9f004=0x%x 9f024=0x%x)\r\n",
                stA, cmdA, rMx, rMxc, rMmcx, stB, stC, g0, g1, stD, r9f004, r9f024);
        }
    } else if (strcmp(arg, "mclk") == 0) {
        if (gC.gcc.open(kGccPa, kGccMapSize) && gC.mclkCc.open(kCamBistMclkCcPa, 0x6000u)) {
            uint32_t a = 0u, idx = 0u;
            const int rMx = opd2515_rpmh_arc_vote("mx.lvl", 256u, &a, &idx);
            mmioWr32(gC.gcc.va, kGccCamBistMclkAhb, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb) | 1u);
            mmioWr32(gC.gcc.va, kGccCamAhbCbcr,     mmioRd32(gC.gcc.va, kGccCamAhbCbcr)     | 1u);
            mmioWr32(gC.gcc.va, kGccCamXoCbcr,      mmioRd32(gC.gcc.va, kGccCamXoCbcr)      | 1u);
            IODelay(100);
            sm8845_usbcon_printf("[cam] mclk-dump: mx=%d gcc(a0004=0x%x 26004=0x%x 2603c=0x%x) pll0(0=0x%x 10=0x%x):",
                rMx, mmioRd32(gC.gcc.va, kGccCamBistMclkAhb), mmioRd32(gC.gcc.va, kGccCamAhbCbcr),
                mmioRd32(gC.gcc.va, kGccCamXoCbcr), mmioRd32(gC.mclkCc.va, 0x0u), mmioRd32(gC.mclkCc.va, 0x10u));
            for (uint32_t off = 0x4000u; off < 0x4100u; off += 4u) {
                const uint32_t v = mmioRd32(gC.mclkCc.va, off);
                if (v != 0u) sm8845_usbcon_printf(" %x=%x", off, v);
            }
            sm8845_usbcon_printf("\r\n");
        }
    } else if (strcmp(arg, "off") == 0) {
        if (gC.pwrMask & (1u << kCamFront)) powerDownSensorLocked(kCamFront);
        if (gC.pwrMask & (1u << kCamRear))  powerDownSensorLocked(kCamRear);
        sm8845_usbcon_printf("[cam] off pwr=%u\r\n", gC.pwrMask);
    } else {
        sm8845_usbcon_printf("[cam] usage: cam status | cam cc | cam probe front | cam probe rear | cam off\r\n");
    }
    IOLockUnlock(gC.lock);
    return 1;
}

void sampleCamHwMon(void *, Opd2515SubsysEntryV1 *out) {
    if (!out) return;
    IOLockLock(gC.lock);
    out->health  = (gC.frontChipId == kSc820csChipId || gC.rearChipId == kSc1320csChipId)
                       ? OPD_SUBSYS_HEALTH_OK : OPD_SUBSYS_HEALTH_OFF;
    char vbuf[20];
    snprintf(vbuf, sizeof(vbuf), "0x%04x", gC.frontChipId);
    opd_subsys_add_kv(out, "front_id", vbuf, "");
    snprintf(vbuf, sizeof(vbuf), "0x%04x", gC.rearChipId);
    opd_subsys_add_kv(out, "rear_id", vbuf, "");
    snprintf(out->summary, sizeof(out->summary),
             "SC820CS=0x%04x SC1320CS=0x%04x pwr=%u",
             gC.frontChipId, gC.rearChipId, gC.pwrMask);
    IOLockUnlock(gC.lock);
}

} // namespace

extern "C" void opd2515_camera_init(void) {
    if (gC.inited) return;
    gC.inited = true;
    gC.lock = IOLockAlloc();
    if (!gC.lock) return;

    sm8845_usbcon_register_cmd(cmdCam);
    sm8845_usbcon_register_reset_hook(opd2515_camera_emergency_off);

    static const Opd2515HwMonProvider kProv = {
        "camera", "前后双摄 (SC820CS/SC1320CS)", OPD_SUBSYS_CAT_MEDIA, -1, nullptr, sampleCamHwMon
    };
    (void)opd2515_hwmon_register(&kProv);

    sm8845_usbcon_printf("[cam] init: registered `cam` cmd & hwmon (lazy OFF at boot)\r\n");
}

extern "C" void opd2515_camera_set_screen_off(int off) {
    if (!gC.lock || off == 0) return;
    IOLockLock(gC.lock);
    if (gC.pwrMask & (1u << kCamFront)) powerDownSensorLocked(kCamFront);
    if (gC.pwrMask & (1u << kCamRear))  powerDownSensorLocked(kCamRear);
    IOLockUnlock(gC.lock);
}

extern "C" void opd2515_camera_emergency_off(void) {
    if (gC.pwrMask == 0u) return;
    if (gC.fRst.w.va) gC.fRst.setOutput(false);
    if (gC.rRst.w.va) gC.rRst.setOutput(false);
    if (gC.vanaWrOk && gC.vanaChn.va) {
        (void)spmiWrite8(gC.vanaChn.va, 0x44u, 0x00u);
    }
    gC.pwrMask = 0u;
}
