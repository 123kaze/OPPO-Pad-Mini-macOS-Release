// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): MT5806 (0x2b) Magnetic Wireless Pen Charger Driver (A4.3).
//
// Hardware topology (verified from capture/live.dts, oplus_wireless_pen_mt5806.ko,
// and live stock Android capture with OPPO Pencil 3):
//   - I2C-12 (i2c@890000, QUP2 SE4): TLMM GPIO 117 (SDA), GPIO 118 (SCL), 100 kHz, addr 0x2b
//     Wire format: 16-bit big-endian register address, little-endian multi-byte data.
//   - Control GPIOs (TLMM active tile 0x0f100000, stride 0x1000, all func=gpio):
//       GPIO  67 (wls_int_gpio):       input, pull-up, active-low falling-edge IRQ
//       GPIO 105 (wls_sleep_gpio):     output, 1=WAKE (I2C active), 0=allow SLEEP
//       GPIO 106 (scan_mode_gpio):     output, 1=fast scan (screen on), 0=slow (screen off)
//       GPIO  66 (wls_off_state_gpio): output, 1=TX OFF (disabled), 0=TX ON (allowed)
//       GPIO 202 (wls_sw_en_gpio):     output, 1=POWER ON, 0=POWER OFF (no hboost on OPD2515)
//   - MTP firmware already flashed as 0x00020006 (chip_id=0x5806); read-only verified, never flashed.
//
// Safety discipline (AGENTS.md):
//   - Default OFF at boot (enable via `s6 pen on`, `sysctl -w kern.opd2515_penchg=1`, or `opd-penchg=1`).
//   - Read-only inspection via `s6 pen probe` (GPIO & I2C line check without toggling power).
//   - Lockless emergencyRestore() cuts wls_off_state=1, wls_sw_en=0 on reboot/shutdown/panic.
//   - Stock safety timers enforced via Opd2515PenChgProto.h: 5s MAC timeout, 10s ping timeout,
//     120-min max charge, immediate TX stop on invalid MAC / EPT fatal fault / 0x28 0x17 full.
//   - Gunyah EL2 ISV=1 compliant: explicit noinline ldr/str MMIO helpers.
//   - Strict stack frames (<= 512 B per function), -mgeneral-regs-only.

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "Opd2515PenChgProto.h"

extern "C" {
#include "Opd2515PenChg.h"
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
uint32_t opd2515_touch_get_pen_uplink(uint8_t out[32], uint32_t *outLen);
int      opd2515_touch_pen_set_enable(int on);
int      opd2515_touch_pen_send_cmd(const uint8_t *bytes, uint32_t len);
void     opd2515_touch_pen_set_pressure(uint32_t press);
}

namespace {

using namespace opd2515_penchg;

constexpr uint32_t kTlmmOeBit     = 1u << 9;
constexpr uint32_t kTlmmEgpioPres = 1u << 11;
constexpr uint32_t kTlmmEgpioEn   = 1u << 12;

__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint64_t off) {
    uint32_t v = 0u;
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(a) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(a) : "memory");
}

uint64_t nowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    bool open(uint64_t phys, uint64_t size) {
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

struct TlmmPin {
    Window w;
    uint32_t gpio = 0u;
    uint32_t savedCfg = 0u;
    bool configured = false;

    bool open(uint32_t g) {
        gpio = g;
        return w.open(kTlmmPhys + static_cast<uint64_t>(g) * kTlmmStride, 0x1000ULL);
    }
    uint32_t readCfg() const { return w.va ? mmioRd32(w.va, 0x00u) : 0u; }
    uint32_t readIn() const { return w.va ? (mmioRd32(w.va, 0x04u) & 1u) : 0u; }
    uint32_t readOut() const { return w.va ? ((mmioRd32(w.va, 0x04u) >> 1) & 1u) : 0u; }

    void configInputPullUpFallingLatch() {
        if (!w.va) return;
        if (!configured) { savedCfg = mmioRd32(w.va, 0x00u); configured = true; }
        uint32_t v = mmioRd32(w.va, 0x00u) & ~0x3ffu;
        v |= 3u; // GPIO_PULL_UP (3), func=0, drive=2mA (0), OE=0
        if (v & kTlmmEgpioPres) v |= kTlmmEgpioEn;
        mmioWr32(w.va, 0x00u, v);
        // Hardware falling-edge raw-status latch (masked from GIC: bit 0 INTR_ENABLE = 0)
        // INTR_CFG (+0x08): INTR_DETECT_FALLING (2<<2) | INTR_RAW_STATUS_EN (1<<4)
        uint32_t icfg = mmioRd32(w.va, 0x08u);
        icfg &= ~((1u << 0) | (1u << 1) | (3u << 2));
        icfg |= (2u << 2) | (1u << 4);
        mmioWr32(w.va, 0x08u, icfg);
        mmioWr32(w.va, 0x0cu, 0u); // clear stale latch
    }

    bool consumeFallingLatch() const {
        if (!w.va) return false;
        const uint32_t st = mmioRd32(w.va, 0x0cu);
        if (st & 1u) {
            mmioWr32(w.va, 0x0cu, 0u);
            return true;
        }
        return false;
    }

    void configOutput(uint8_t val) {
        if (!w.va) return;
        if (!configured) { savedCfg = mmioRd32(w.va, 0x00u); configured = true; }
        mmioWr32(w.va, 0x04u, val ? 2u : 0u);
        uint32_t v = mmioRd32(w.va, 0x00u) & ~0x3ffu;
        v |= kTlmmOeBit; // no-pull (0), func=0, drive=2mA (0), OE=1
        if (v & kTlmmEgpioPres) v |= kTlmmEgpioEn;
        mmioWr32(w.va, 0x00u, v);
    }

    void setOut(uint8_t val) const {
        if (!w.va) return;
        mmioWr32(w.va, 0x04u, val ? 2u : 0u);
    }

    void restore() {
        if (configured && w.va) {
            mmioWr32(w.va, 0x00u, savedCfg);
            configured = false;
        }
    }
};

// ---- Open-Drain TLMM Bit-Bang I2C (100 kHz, 16-bit BE register addresses) ----
struct BbI2c16Bus {
    Window wSda, wScl;
    uint32_t savedSda = 0u, savedScl = 0u;
    uint32_t halfTicks = 1u, msTicks = 1000u;
    bool active = false;

    void waitHalf() const {
        const uint64_t end = mach_absolute_time() + halfTicks;
        while (mach_absolute_time() < end) {}
    }
    void pinInit(volatile uint8_t *va) const {
        uint32_t v = mmioRd32(va, 0x00u) & ~0x3ffu;
        mmioWr32(va, 0x04u, 0u);
        v |= 3u; // pull-up, func=0, drive=2mA, OE=0 (released high)
        if (v & kTlmmEgpioPres) v |= kTlmmEgpioEn;
        mmioWr32(va, 0x00u, v);
    }
    void low(volatile uint8_t *va) const { mmioWr32(va, 0x00u, mmioRd32(va, 0x00u) | kTlmmOeBit); }
    void rel(volatile uint8_t *va) const { mmioWr32(va, 0x00u, mmioRd32(va, 0x00u) & ~kTlmmOeBit); }
    uint32_t lvl(volatile uint8_t *va) const { return mmioRd32(va, 0x04u) & 1u; }

    bool sclHigh() const {
        rel(wScl.va);
        const uint64_t end = mach_absolute_time() + msTicks * 5u; // up to 5ms clock stretch
        while (!lvl(wScl.va)) {
            if (mach_absolute_time() > end) return false;
        }
        waitHalf();
        return true;
    }
    void start() const {
        rel(wSda.va); (void)sclHigh();
        low(wSda.va); waitHalf();
        low(wScl.va); waitHalf();
    }
    void stop() const {
        low(wSda.va); waitHalf();
        (void)sclHigh();
        rel(wSda.va); waitHalf();
    }
    void busClear() const {
        rel(wSda.va); waitHalf();
        for (int i = 0; i < 9; ++i) {
            low(wScl.va); waitHalf();
            (void)sclHigh();
        }
        low(wScl.va); waitHalf();
        stop();
    }
    bool outByte(uint8_t b) const {
        for (int i = 7; i >= 0; --i) {
            if ((b >> i) & 1u) rel(wSda.va); else low(wSda.va);
            waitHalf();
            if (!sclHigh()) return false;
            low(wScl.va); waitHalf();
        }
        rel(wSda.va); waitHalf();
        if (!sclHigh()) return false;
        const bool ack = (lvl(wSda.va) == 0u);
        low(wScl.va); waitHalf();
        return ack;
    }
    uint8_t inByte(bool sendAck) const {
        uint8_t b = 0u;
        rel(wSda.va);
        for (int i = 7; i >= 0; --i) {
            waitHalf();
            (void)sclHigh();
            b |= static_cast<uint8_t>(lvl(wSda.va) << i);
            low(wScl.va);
        }
        if (sendAck) low(wSda.va);
        waitHalf();
        (void)sclHigh();
        low(wScl.va);
        rel(wSda.va);
        waitHalf();
        return b;
    }

    __attribute__((noinline))
    bool open(uint32_t gpioSda, uint32_t gpioScl) {
        uint64_t t = 0ULL;
        nanoseconds_to_absolutetime(5000ULL, &t); // 100 kHz
        halfTicks = t ? static_cast<uint32_t>(t) : 1u;
        nanoseconds_to_absolutetime(1000000ULL, &t);
        msTicks = t ? static_cast<uint32_t>(t) : 1000u;
        return wSda.open(kTlmmPhys + static_cast<uint64_t>(gpioSda) * kTlmmStride, 0x1000ULL) &&
               wScl.open(kTlmmPhys + static_cast<uint64_t>(gpioScl) * kTlmmStride, 0x1000ULL);
    }

    __attribute__((noinline))
    bool begin() {
        if (!wSda.va || !wScl.va) return false;
        if (active) return true;
        savedSda = mmioRd32(wSda.va, 0x00u);
        savedScl = mmioRd32(wScl.va, 0x00u);
        pinInit(wSda.va);
        pinInit(wScl.va);
        waitHalf(); waitHalf();
        active = true;
        if (!lvl(wSda.va) || !lvl(wScl.va)) busClear();
        return lvl(wSda.va) && lvl(wScl.va);
    }

    __attribute__((noinline))
    void end() {
        if (!active) return;
        mmioWr32(wSda.va, 0x00u, savedSda);
        mmioWr32(wScl.va, 0x00u, savedScl);
        active = false;
    }

    __attribute__((noinline))
    int readBlock16(uint8_t addr, uint16_t reg, uint8_t *out, uint32_t len) const {
        if (!active || !out || len == 0u) return -1;
        for (int tries = 0; tries < 3; ++tries) {
            start();
            if (!outByte(static_cast<uint8_t>(addr << 1)) ||
                !outByte(static_cast<uint8_t>((reg >> 8) & 0xffu)) ||
                !outByte(static_cast<uint8_t>(reg & 0xffu))) {
                stop(); busClear(); continue;
            }
            start();
            if (!outByte(static_cast<uint8_t>((addr << 1) | 1u))) {
                stop(); busClear(); continue;
            }
            for (uint32_t i = 0u; i < len; ++i) {
                out[i] = inByte((i + 1u) < len);
            }
            stop();
            return 0;
        }
        return -1;
    }

    __attribute__((noinline))
    int writeBlock16(uint8_t addr, uint16_t reg, const uint8_t *data, uint32_t len) const {
        if (!active || !data || len == 0u) return -1;
        for (int tries = 0; tries < 3; ++tries) {
            start();
            bool ok = outByte(static_cast<uint8_t>(addr << 1)) &&
                      outByte(static_cast<uint8_t>((reg >> 8) & 0xffu)) &&
                      outByte(static_cast<uint8_t>(reg & 0xffu));
            for (uint32_t i = 0u; ok && i < len; ++i) {
                ok = outByte(data[i]);
            }
            stop();
            if (ok) return 0;
            busClear();
        }
        return -1;
    }

    int writeReg8(uint8_t addr, uint16_t reg, uint8_t val) const {
        return writeBlock16(addr, reg, &val, 1u);
    }

    int maskedWrite8(uint8_t addr, uint16_t reg, uint8_t mask, uint8_t val) const {
        uint8_t cur = 0u;
        if (readBlock16(addr, reg, &cur, 1u) != 0) return -1;
        cur = static_cast<uint8_t>((cur & ~mask) | (val & mask));
        return writeReg8(addr, reg, cur);
    }
};

struct PenChgCtx {
    IOLock *lock = nullptr;
    BbI2c16Bus i2c;
    TlmmPin pInt;      // GPIO 67
    TlmmPin pSleep;    // GPIO 105
    TlmmPin pScan;     // GPIO 106
    TlmmPin pOff;      // GPIO 66
    TlmmPin pSwEn;     // GPIO 202
    bool mapped = false;
    bool workerRunning = false;
    bool wantStop = false;
    bool forceWakeI2c = false;
    bool sysctlRegistered = false;
    uint32_t lastIntLevel = 1u;
    uint64_t lastAdcMs = 0ULL;
    struct sysctl_oid oidEn = {};
    struct sysctl_oid oidStatus = {};
    struct sysctl_oid oidSoc = {};
    struct sysctl_oid oidUplink = {};
    struct sysctl_oid oidCtrl = {};
    PenChgState st{};
    uint8_t scratch[32] = {};
    char statusStr[256] = "disabled";
};

PenChgCtx gCtx;
volatile uint32_t gInitializedOnce = 0u;

void applyGpiosLocked() {
    if (!gCtx.mapped) return;
    const GpioOut g = computeGpioOut(gCtx.st, gCtx.forceWakeI2c);
    gCtx.pOff.setOut(g.offState);
    gCtx.pScan.setOut(g.scanMode);
    gCtx.pSleep.setOut(g.sleepWake);
    gCtx.pSwEn.setOut(g.swEn);
}

bool ensureMappedLocked() {
    if (gCtx.mapped) return true;
    const bool ok = gCtx.i2c.open(kGpioSda, kGpioScl) &&
                    gCtx.pInt.open(kGpioInt) &&
                    gCtx.pSleep.open(kGpioSleep) &&
                    gCtx.pScan.open(kGpioScanMode) &&
                    gCtx.pOff.open(kGpioOffState) &&
                    gCtx.pSwEn.open(kGpioSwEn);
    gCtx.mapped = ok;
    return ok;
}

void updateStatusStrLocked() {
    const PenChgState &s = gCtx.st;
    char macBuf[18];
    if (s.bleMac != 0ULL) formatBleMac(s.bleMac, macBuf);
    else snprintf(macBuf, sizeof(macBuf), "none");
    snprintf(gCtx.statusStr, sizeof(gCtx.statusStr),
             "en=%u init=%u id=0x%04x fw=0x%x att=%u pres=%u chg=%u mis=%u "
             "pen=%u mac=%s v=%u c=%u soc=%u stop=%s irq=%u pkt=%u err=%u",
             s.enabled ? 1u : 0u, s.initialized ? 1u : 0u,
             s.chipId, s.fwVer,
             s.attached ? 1u : 0u, s.present ? 1u : 0u,
             (s.attached && s.chargeAllow && !s.userTxDisable) ? 1u : 0u,
             s.mislocated ? 1u : 0u,
             s.penId, macBuf, s.vinMv, s.iinMa,
             s.rxSocValid ? s.rxSoc : 0u,
             stopReasonName(s.stopReason),
             s.irqCount, s.pktCount, s.faultCount + s.i2cErrCount);
}

__attribute__((noinline))
bool powerCycleAndIdentifyLocked() {
    // Stock init sequence (skipping MTP flash)
    gCtx.pInt.configInputPullUpFallingLatch();
    gCtx.pOff.configOutput(1u);   // TX OFF during init
    gCtx.pScan.configOutput(1u);  // fast scan
    gCtx.pSleep.configOutput(1u); // WAKE for I2C
    gCtx.pSwEn.configOutput(1u);  // ON briefly, then hard cycle
    IOLockUnlock(gCtx.lock);
    IOSleep(20);
    IOLockLock(gCtx.lock);
    if (gCtx.wantStop) return false;

    gCtx.pSwEn.setOut(0u);
    IOLockUnlock(gCtx.lock);
    IOSleep(kResetOffMs);
    IOLockLock(gCtx.lock);
    if (gCtx.wantStop) return false;

    gCtx.pSwEn.setOut(1u);
    gCtx.pSleep.setOut(1u);
    IOLockUnlock(gCtx.lock);
    IOSleep(kResetBootMs);
    IOLockLock(gCtx.lock);
    if (gCtx.wantStop) return false;

    if (!gCtx.i2c.begin()) {
        gCtx.st.i2cErrCount++;
        sm8845_usbcon_printf("[penchg] i2c bus busy/stuck (sda=%u scl=%u)\n",
                             gCtx.i2c.lvl(gCtx.i2c.wSda.va),
                             gCtx.i2c.lvl(gCtx.i2c.wScl.va));
        return false;
    }

    uint16_t chipId = 0u;
    bool found = false;
    for (int tries = 0; tries < 5 && !gCtx.wantStop; ++tries) {
        uint8_t buf[2] = {};
        if (gCtx.i2c.readBlock16(kI2cAddr, kRegChipId, buf, 2u) == 0) {
            chipId = rdLe16(buf);
            if (chipId == kExpectedChipId) { found = true; break; }
        }
        IOLockUnlock(gCtx.lock);
        IOSleep(100);
        IOLockLock(gCtx.lock);
    }
    if (!found) {
        gCtx.st.i2cErrCount++;
        sm8845_usbcon_printf("[penchg] chip_id probe failed (last=0x%04x)\n", chipId);
        return false;
    }
    gCtx.st.chipId = chipId;

    uint8_t fmin[2] = {}, fmaj[2] = {};
    if (gCtx.i2c.readBlock16(kI2cAddr, kRegFwMinor, fmin, 2u) == 0 &&
        gCtx.i2c.readBlock16(kI2cAddr, kRegFwMajor, fmaj, 2u) == 0) {
        gCtx.st.fwVer = (static_cast<uint32_t>(rdLe16(fmaj)) << 16) | rdLe16(fmin);
    } else {
        gCtx.st.i2cErrCount++;
    }

    uint8_t qraw[10] = {};
    if (gCtx.i2c.readBlock16(kI2cAddr, kRegQMtp, qraw, 10u) == 0) {
        parseQMtpCali(qraw, gCtx.st.qCali);
    }

    smOnInitDone(gCtx.st);
    gCtx.forceWakeI2c = false;
    applyGpiosLocked();
    gCtx.lastIntLevel = gCtx.pInt.readIn();
    updateStatusStrLocked();

    sm8845_usbcon_printf("[penchg] ready chip_id=0x%04x fw=0x%x q_mtp=(%u,%u crc=%u ok=%u) int=%u\n",
                         gCtx.st.chipId, gCtx.st.fwVer,
                         gCtx.st.qCali.qCnt, gCtx.st.qCali.fWidth,
                         gCtx.st.qCali.crc, gCtx.st.qCali.crcOk ? 1u : 0u,
                         gCtx.lastIntLevel);
    return true;
}

__attribute__((noinline))
void handleIrqLocked() {
    uint8_t fbuf[4] = {};
    if (gCtx.i2c.readBlock16(kI2cAddr, kRegIrqStat, fbuf, 4u) != 0) {
        gCtx.st.i2cErrCount++;
        return;
    }
    const uint32_t flags = rdLe32(fbuf);
    if (flags == 0u) return;
    gCtx.st.irqCount++;

    const uint64_t t = nowMs();
    bool needPowerCycle = false;

    if (flags & kIrqInitDone) {
        if (!gCtx.st.attached) {
            smOnInitDone(gCtx.st);
        }
        sm8845_usbcon_printf("[penchg] irq: init_done (flags=0x%08x att=%u)\n",
                             flags, gCtx.st.attached ? 1u : 0u);
    } else if (flags & ~(kIrqPing | kIrqCepTo | kIrqRppTo)) {
        sm8845_usbcon_printf("[penchg] irq: flags=0x%08x\n", flags);
    }
    if (flags & kIrqPenAttach) {
        smOnAttach(gCtx.st, t);
        gCtx.lastAdcMs = t;
        applyGpiosLocked();
        sm8845_usbcon_printf("[penchg] irq: pen_attach\n");
    }
    if (flags & kIrqSsp) {
        smOnSsp(gCtx.st);
    }
    if (flags & (kIrqIdp | kIrqCfgp)) {
        uint8_t tmp[9] = {};
        (void)gCtx.i2c.readBlock16(kI2cAddr, kRegRxPkt, tmp, 9u);
    }
    if (flags & kIrqRxPkt) {
        uint8_t pkt[9] = {};
        if (gCtx.i2c.readBlock16(kI2cAddr, kRegRxPkt, pkt, 9u) == 0) {
            sm8845_usbcon_printf("[penchg] pkt: %02x %02x %02x %02x %02x %02x\n",
                                 pkt[0], pkt[1], pkt[2], pkt[3], pkt[4], pkt[5]);
            const PktResult r = smOnRxPacket(gCtx.st, pkt);
            if (r == kPktMacReady) {
                char macBuf[18];
                formatBleMac(gCtx.st.bleMac, macBuf);
                sm8845_usbcon_printf("[penchg] PRESENT pen_id=%u (%s) mac=%s\n",
                                     gCtx.st.penId, penIdName(gCtx.st.penId), macBuf);
            } else if (r == kPktMacInvalid) {
                applyGpiosLocked();
                sm8845_usbcon_printf("[penchg] WARN mac_invalid -> TX OFF\n");
            } else if (r == kPktChargeFull) {
                applyGpiosLocked();
                sm8845_usbcon_printf("[penchg] charge full (100%%) -> TX OFF\n");
            } else if (r == kPktChargeStop) {
                applyGpiosLocked();
                sm8845_usbcon_printf("[penchg] charge stop (pkt[2]=%u) -> TX OFF\n", pkt[2]);
            }
        } else {
            gCtx.st.i2cErrCount++;
        }
    }
    if (flags & kIrqEpt) {
        uint8_t ept[4] = {};
        if (gCtx.i2c.readBlock16(kI2cAddr, kRegEpt, ept, 4u) == 0) {
            const uint32_t fatal = smOnEpt(gCtx.st, ept);
            if (fatal != 0u) {
                applyGpiosLocked();
                sm8845_usbcon_printf("[penchg] FAULT ept_raw=0x%08x fatal=0x%08x -> TX OFF\n",
                                     gCtx.st.lastEptRaw, fatal);
            }
        }
        (void)gCtx.i2c.maskedWrite8(kI2cAddr, kRegCmd1, kCmd1EptClrBit, kCmd1EptClrBit);
        (void)gCtx.i2c.writeReg8(kI2cAddr, kRegCmdSync, kCmdSyncMagic);
    }
    if (flags & kIrqPosErr) {
        gCtx.st.mislocated = true;
        sm8845_usbcon_printf("[penchg] pen_mislocated=1\n");
    }
    if (flags & kIrqPosErrRemove) {
        gCtx.st.mislocated = false;
    }
    if (flags & kIrqRxRemove) {
        needPowerCycle = smOnRemove(gCtx.st);
        applyGpiosLocked();
        sm8845_usbcon_printf("[penchg] irq: rx_remove (cycle=%u)\n", needPowerCycle ? 1u : 0u);
    }

    // Exact stock 3-step IRQ clear sequence
    uint8_t cbuf[4];
    wrLe32(cbuf, flags);
    (void)gCtx.i2c.writeBlock16(kI2cAddr, kRegIrqClr, cbuf, 4u);
    (void)gCtx.i2c.maskedWrite8(kI2cAddr, kRegCmd0, kCmd0IrqClrBit, kCmd0IrqClrBit);
    (void)gCtx.i2c.writeReg8(kI2cAddr, kRegCmdSync, kCmdSyncMagic);

    updateStatusStrLocked();

    if (needPowerCycle && gCtx.st.enabled && !gCtx.wantStop) {
        sm8845_usbcon_printf("[penchg] power-cycling after fatal EPT...\n");
        (void)powerCycleAndIdentifyLocked();
    }
}

__attribute__((noinline))
void pollAdcLocked(uint64_t t) {
    if (!gCtx.st.attached || !gCtx.st.chargeAllow || gCtx.st.userTxDisable) {
        gCtx.st.vinMv = 0u;
        gCtx.st.iinMa = 0u;
        return;
    }
    if ((t - gCtx.lastAdcMs) < 1000ULL) return;
    gCtx.lastAdcMs = t;
    uint8_t vb[2] = {}, ib[2] = {};
    if (gCtx.i2c.readBlock16(kI2cAddr, kRegVinMv, vb, 2u) == 0 &&
        gCtx.i2c.readBlock16(kI2cAddr, kRegIinMa, ib, 2u) == 0) {
        gCtx.st.vinMv = rdLe16(vb);
        gCtx.st.iinMa = rdLe16(ib);
        updateStatusStrLocked();
    }
}

void penChgWorker(void *, wait_result_t) {
    IOLockLock(gCtx.lock);
    if (!ensureMappedLocked() || !powerCycleAndIdentifyLocked()) {
        gCtx.st.enabled = false;
        gCtx.st.initialized = false;
        if (gCtx.mapped) {
            gCtx.pOff.setOut(1u);
            gCtx.pSwEn.setOut(0u);
            gCtx.i2c.end();
        }
        gCtx.workerRunning = false;
        updateStatusStrLocked();
        IOLockUnlock(gCtx.lock);
        thread_terminate(current_thread());
        return;
    }

    while (!gCtx.wantStop && gCtx.st.enabled) {
        const bool latched = gCtx.pInt.consumeFallingLatch();
        const uint32_t lvl = gCtx.pInt.readIn();
        // Trigger on hardware falling-edge latch OR software 1->0 edge OR sustained low
        if (latched || (gCtx.lastIntLevel == 1u && lvl == 0u)) {
            handleIrqLocked();
        }
        gCtx.lastIntLevel = lvl;

        const uint64_t t = nowMs();
        if (smTick(gCtx.st, t)) {
            applyGpiosLocked();
            updateStatusStrLocked();
            sm8845_usbcon_printf("[penchg] timer stop: reason=%s -> TX OFF\n",
                                 stopReasonName(gCtx.st.stopReason));
        }
        if (gCtx.st.present) {
            pollAdcLocked(t);
        }

        IOLockUnlock(gCtx.lock);
        IOSleep(gCtx.st.attached ? 5u : 20u);
        IOLockLock(gCtx.lock);
    }

    // Clean power down
    gCtx.st.enabled = false;
    gCtx.st.initialized = false;
    (void)smOnRemove(gCtx.st);
    gCtx.pOff.setOut(1u);
    gCtx.pSleep.setOut(0u);
    gCtx.pScan.setOut(0u);
    gCtx.pSwEn.setOut(0u);
    gCtx.i2c.end();
    gCtx.workerRunning = false;
    updateStatusStrLocked();
    sm8845_usbcon_printf("[penchg] stopped (wls_sw_en=0)\n");
    IOLockUnlock(gCtx.lock);
    thread_terminate(current_thread());
}

__attribute__((noinline))
int startPenChg() {
    if (!gCtx.lock) return -1;
    IOLockLock(gCtx.lock);
    if (gCtx.workerRunning) {
        IOLockUnlock(gCtx.lock);
        return 0;
    }
    gCtx.wantStop = false;
    gCtx.st.enabled = true;
    gCtx.st.userTxDisable = false;
    gCtx.workerRunning = true;
    thread_t th = THREAD_NULL;
    kern_return_t kr = kernel_thread_start(penChgWorker, nullptr, &th);
    if (kr != KERN_SUCCESS || th == THREAD_NULL) {
        gCtx.st.enabled = false;
        gCtx.workerRunning = false;
        IOLockUnlock(gCtx.lock);
        return -1;
    }
    thread_deallocate(th);
    IOLockUnlock(gCtx.lock);
    return 0;
}

__attribute__((noinline))
void stopPenChg() {
    if (!gCtx.lock) return;
    IOLockLock(gCtx.lock);
    gCtx.wantStop = true;
    gCtx.st.enabled = false;
    IOLockUnlock(gCtx.lock);
}

__attribute__((noinline))
void cmdProbeRo() {
    if (!gCtx.lock) return;
    IOLockLock(gCtx.lock);
    if (!ensureMappedLocked()) {
        IOLockUnlock(gCtx.lock);
        sm8845_usbcon_printf("[penchg] probe: map failed\n");
        return;
    }
    const uint32_t cInt   = gCtx.pInt.readCfg(),   iInt   = gCtx.pInt.readIn();
    const uint32_t cSleep = gCtx.pSleep.readCfg(), iSleep = gCtx.pSleep.readIn();
    const uint32_t cScan  = gCtx.pScan.readCfg(),  iScan  = gCtx.pScan.readIn();
    const uint32_t cOff   = gCtx.pOff.readCfg(),   iOff   = gCtx.pOff.readIn();
    const uint32_t cSwEn  = gCtx.pSwEn.readCfg(),  iSwEn  = gCtx.pSwEn.readIn();
    const uint32_t cSda   = mmioRd32(gCtx.i2c.wSda.va, 0x00u);
    const uint32_t iSda   = mmioRd32(gCtx.i2c.wSda.va, 0x04u) & 1u;
    const uint32_t cScl   = mmioRd32(gCtx.i2c.wScl.va, 0x00u);
    const uint32_t iScl   = mmioRd32(gCtx.i2c.wScl.va, 0x04u) & 1u;
    IOLockUnlock(gCtx.lock);
    sm8845_usbcon_printf("[penchg] RO int(67)=%u(0x%x) sleep(105)=%u(0x%x) scan(106)=%u(0x%x) "
                         "off(66)=%u(0x%x) sw_en(202)=%u(0x%x) sda(117)=%u(0x%x) scl(118)=%u(0x%x)\n",
                         iInt, cInt, iSleep, cSleep, iScan, cScan, iOff, cOff,
                         iSwEn, cSwEn, iSda, cSda, iScl, cScl);
}

__attribute__((noinline))
void cmdRegRead(uint16_t reg, uint32_t len) {
    if (len == 0u || len > sizeof(gCtx.scratch)) len = 2u;
    IOLockLock(gCtx.lock);
    if (!gCtx.st.enabled || !gCtx.st.initialized) {
        IOLockUnlock(gCtx.lock);
        sm8845_usbcon_printf("[penchg] reg: run 's6 pen on' first\n");
        return;
    }
    gCtx.forceWakeI2c = true;
    applyGpiosLocked();
    IOLockUnlock(gCtx.lock);
    IOSleep(60);
    IOLockLock(gCtx.lock);
    const int rc = gCtx.i2c.readBlock16(kI2cAddr, reg, gCtx.scratch, len);
    gCtx.forceWakeI2c = false;
    applyGpiosLocked();
    if (rc != 0) {
        gCtx.st.i2cErrCount++;
        IOLockUnlock(gCtx.lock);
        sm8845_usbcon_printf("[penchg] reg 0x%04x read FAIL\n", reg);
        return;
    }
    char hex[100];
    static const char kH[] = "0123456789abcdef";
    uint32_t pos = 0u;
    for (uint32_t i = 0u; i < len && pos + 3u < sizeof(hex); ++i) {
        hex[pos++] = kH[gCtx.scratch[i] >> 4];
        hex[pos++] = kH[gCtx.scratch[i] & 0x0fu];
        hex[pos++] = ' ';
    }
    hex[pos] = '\0';
    IOLockUnlock(gCtx.lock);
    sm8845_usbcon_printf("[penchg] reg 0x%04x[%u]: %s\n", reg, len, hex);
}

__attribute__((noinline))
void cmdStatus() {
    IOLockLock(gCtx.lock);
    updateStatusStrLocked();
    char copy[256];
    memcpy(copy, gCtx.statusStr, sizeof(copy));
    const uint32_t intLvl = gCtx.mapped ? gCtx.pInt.readIn() : 9u;
    IOLockUnlock(gCtx.lock);
    sm8845_usbcon_printf("[penchg] %s int_pin=%u\n", copy, intLvl);
}

uint32_t parseHex(const char *s, const char **endOut = nullptr) {
    while (*s == ' ') ++s;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    uint32_t v = 0u;
    while (*s) {
        uint32_t d = 16u;
        if (*s >= '0' && *s <= '9') d = static_cast<uint32_t>(*s - '0');
        else if (*s >= 'a' && *s <= 'f') d = static_cast<uint32_t>(*s - 'a' + 10);
        else if (*s >= 'A' && *s <= 'F') d = static_cast<uint32_t>(*s - 'A' + 10);
        else break;
        v = (v << 4) | d;
        ++s;
    }
    if (endOut) *endOut = s;
    return v;
}

uint32_t parseDec(const char *s) {
    while (*s == ' ') ++s;
    uint32_t v = 0u;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    return v;
}

// ---- Sysctls (dynamic struct sysctl_oid matching Opd2515FastChg.cpp — no __sysctl_set) ----
int sysctlPenChgEnable(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = gCtx.st.enabled ? 1 : 0;
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err != 0 || req->newptr == USER_ADDR_NULL) return err;
    if (val != 0 && val != 1) return EINVAL;
    if (val == 1) return (startPenChg() == 0) ? 0 : EIO;
    stopPenChg();
    return 0;
}

int sysctlPenChgStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char copy[256];
    if (gCtx.lock) {
        IOLockLock(gCtx.lock);
        updateStatusStrLocked();
        memcpy(copy, gCtx.statusStr, sizeof(copy));
        IOLockUnlock(gCtx.lock);
    } else {
        snprintf(copy, sizeof(copy), "uninit");
    }
    copy[sizeof(copy) - 1] = '\0';
    return SYSCTL_OUT(req, copy, strlen(copy) + 1u);
}

int sysctlPenChgSoc(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = gCtx.st.rxSocValid ? static_cast<int32_t>(gCtx.st.rxSoc) : -1;
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err != 0 || req->newptr == USER_ADDR_NULL) return err;
    if (val < 0 || val > 100) return EINVAL;
    if (!gCtx.lock) return ENODEV;
    IOLockLock(gCtx.lock);
    if (smSetRxSoc(gCtx.st, static_cast<uint8_t>(val), nowMs())) {
        applyGpiosLocked();
        sm8845_usbcon_printf("[penchg] soc=%d <= 80 -> recharge TX ON\n", val);
    }
    updateStatusStrLocked();
    IOLockUnlock(gCtx.lock);
    return 0;
}

int sysctlPenUplink(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint8_t raw[32] = {};
    uint32_t len = 0u;
    const uint32_t seq = opd2515_touch_get_pen_uplink(raw, &len);
    char hex[65];
    static const char kH[] = "0123456789abcdef";
    uint32_t pos = 0u;
    for (uint32_t i = 0u; i < len && i < 32u; ++i) {
        hex[pos++] = kH[raw[i] >> 4];
        hex[pos++] = kH[raw[i] & 0x0fu];
    }
    hex[pos] = '\0';
    char out[128];
    snprintf(out, sizeof(out), "seq=%u len=%u hex=%s", seq, len, hex);
    return SYSCTL_OUT(req, out, strlen(out) + 1u);
}

int sysctlPenCtrl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr == USER_ADDR_NULL) {
        const char *usage = "on|off|cmd <hex...>|press <0..16383>";
        return SYSCTL_OUT(req, usage, strlen(usage) + 1u);
    }
    char buf[96] = {};
    size_t n = req->newlen;
    if (n >= sizeof(buf)) n = sizeof(buf) - 1u;
    int err = SYSCTL_IN(req, buf, n);
    if (err != 0) return err;
    buf[n] = '\0';
    if (strcmp(buf, "on") == 0) {
        return (opd2515_touch_pen_set_enable(1) == 0) ? 0 : EBUSY;
    } else if (strcmp(buf, "off") == 0) {
        return (opd2515_touch_pen_set_enable(0) == 0) ? 0 : EBUSY;
    } else if (strncmp(buf, "press ", 6) == 0) {
        uint32_t v = parseDec(buf + 6);
        if (v > 16383u) v = 16383u;
        opd2515_touch_pen_set_pressure(v);
        return 0;
    } else if (strncmp(buf, "cmd ", 4) == 0) {
        const char *p = buf + 4;
        uint8_t bytes[16] = {};
        uint32_t cnt = 0u;
        while (*p && cnt < 16u) {
            while (*p == ' ' || *p == ':') ++p;
            if (!*p) break;
            const char *end = nullptr;
            uint32_t v = parseHex(p, &end);
            if (!end || end == p) break;
            bytes[cnt++] = static_cast<uint8_t>(v & 0xffu);
            p = end;
        }
        if (cnt == 0u) return EINVAL;
        return (opd2515_touch_pen_send_cmd(bytes, cnt) == 0) ? 0 : EBUSY;
    }
    return EINVAL;
}

} // namespace

extern "C" {

void opd2515_penchg_emergency_restore(void) {
    // Lockless: safe in reboot/shutdown/panic context
    if (!gCtx.mapped) return;
    if (gCtx.pOff.w.va && gCtx.pOff.configured) mmioWr32(gCtx.pOff.w.va, 0x04u, 2u);
    if (gCtx.pSwEn.w.va && gCtx.pSwEn.configured) mmioWr32(gCtx.pSwEn.w.va, 0x04u, 0u);
}

void opd2515_penchg_init(void) {
    if (!__sync_bool_compare_and_swap(&gInitializedOnce, 0u, 1u)) return;
    gCtx.lock = IOLockAlloc();
    sm8845_usbcon_register_reset_hook(opd2515_penchg_emergency_restore);
    if (!gCtx.sysctlRegistered) {
        memset(&gCtx.oidEn, 0, sizeof(gCtx.oidEn));
        gCtx.oidEn.oid_parent  = &sysctl__kern_children;
        gCtx.oidEn.oid_number  = OID_AUTO;
        gCtx.oidEn.oid_kind    = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gCtx.oidEn.oid_name    = "opd2515_penchg";
        gCtx.oidEn.oid_handler = sysctlPenChgEnable;
        gCtx.oidEn.oid_fmt     = "I";
        gCtx.oidEn.oid_descr   = "Enable/disable MT5806 magnetic wireless pen charger";
        gCtx.oidEn.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gCtx.oidEn);

        memset(&gCtx.oidStatus, 0, sizeof(gCtx.oidStatus));
        gCtx.oidStatus.oid_parent  = &sysctl__kern_children;
        gCtx.oidStatus.oid_number  = OID_AUTO;
        gCtx.oidStatus.oid_kind    = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gCtx.oidStatus.oid_name    = "opd2515_penchg_status";
        gCtx.oidStatus.oid_handler = sysctlPenChgStatus;
        gCtx.oidStatus.oid_fmt     = "A";
        gCtx.oidStatus.oid_descr   = "MT5806 wireless pen charger status summary";
        gCtx.oidStatus.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gCtx.oidStatus);

        memset(&gCtx.oidSoc, 0, sizeof(gCtx.oidSoc));
        gCtx.oidSoc.oid_parent  = &sysctl__kern_children;
        gCtx.oidSoc.oid_number  = OID_AUTO;
        gCtx.oidSoc.oid_kind    = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gCtx.oidSoc.oid_name    = "opd2515_penchg_soc";
        gCtx.oidSoc.oid_handler = sysctlPenChgSoc;
        gCtx.oidSoc.oid_fmt     = "I";
        gCtx.oidSoc.oid_descr   = "Push BLE pen battery SOC (0..100) for recharge hysteresis";
        gCtx.oidSoc.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gCtx.oidSoc);

        memset(&gCtx.oidUplink, 0, sizeof(gCtx.oidUplink));
        gCtx.oidUplink.oid_parent  = &sysctl__kern_children;
        gCtx.oidUplink.oid_number  = OID_AUTO;
        gCtx.oidUplink.oid_kind    = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gCtx.oidUplink.oid_name    = "opd2515_pen_uplink";
        gCtx.oidUplink.oid_handler = sysctlPenUplink;
        gCtx.oidUplink.oid_fmt     = "A";
        gCtx.oidUplink.oid_descr   = "Latest GT9966 active stylus uplink packet (hex)";
        gCtx.oidUplink.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gCtx.oidUplink);

        memset(&gCtx.oidCtrl, 0, sizeof(gCtx.oidCtrl));
        gCtx.oidCtrl.oid_parent  = &sysctl__kern_children;
        gCtx.oidCtrl.oid_number  = OID_AUTO;
        gCtx.oidCtrl.oid_kind    = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gCtx.oidCtrl.oid_name    = "opd2515_pen_ctrl";
        gCtx.oidCtrl.oid_handler = sysctlPenCtrl;
        gCtx.oidCtrl.oid_fmt     = "A";
        gCtx.oidCtrl.oid_descr   = "GT9966 active stylus control (on|off|cmd|press)";
        gCtx.oidCtrl.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gCtx.oidCtrl);
        gCtx.sysctlRegistered = true;
    }

    int bootEn = 1;
    (void)PE_parse_boot_argn("opd-penchg", &bootEn, sizeof(bootEn));
    if (bootEn != 0) {
        (void)startPenChg();
    }
}

void opd2515_penchg_set_screen_on(int on) {
    if (!gCtx.lock) return;
    IOLockLock(gCtx.lock);
    gCtx.st.screenOn = (on != 0);
    if (gCtx.st.enabled) applyGpiosLocked();
    IOLockUnlock(gCtx.lock);
}

int opd2515_penchg_handle_s6_cmd(const char *arg) {
    if (!arg) return 0;
    if (strncmp(arg, "pen", 3) != 0) return 0;
    if (arg[3] != '\0' && arg[3] != ' ') return 0;
    const char *p = arg + 3;
    while (*p == ' ') ++p;

    if (*p == '\0' || strcmp(p, "status") == 0) {
        cmdStatus();
    } else if (strcmp(p, "probe") == 0) {
        cmdProbeRo();
    } else if (strcmp(p, "on") == 0) {
        sm8845_usbcon_printf("[penchg] starting MT5806 (rc=%d)...\n", startPenChg());
    } else if (strcmp(p, "off") == 0) {
        stopPenChg();
        sm8845_usbcon_printf("[penchg] stopping MT5806...\n");
    } else if (strcmp(p, "tx on") == 0 || strcmp(p, "tx off") == 0) {
        const bool dis = (p[3] == 'o' && p[4] == 'f');
        IOLockLock(gCtx.lock);
        gCtx.st.userTxDisable = dis;
        if (dis) { gCtx.st.vinMv = 0u; gCtx.st.iinMa = 0u; }
        if (gCtx.st.enabled) applyGpiosLocked();
        updateStatusStrLocked();
        IOLockUnlock(gCtx.lock);
        sm8845_usbcon_printf("[penchg] user_tx_disable=%u\n", dis ? 1u : 0u);
    } else if (strncmp(p, "soc ", 4) == 0) {
        const uint32_t soc = parseDec(p + 4);
        if (soc > 100u) {
            sm8845_usbcon_printf("[penchg] soc out of range (0..100)\n");
        } else {
            IOLockLock(gCtx.lock);
            const bool rechg = smSetRxSoc(gCtx.st, static_cast<uint8_t>(soc), nowMs());
            if (rechg && gCtx.st.enabled) applyGpiosLocked();
            updateStatusStrLocked();
            IOLockUnlock(gCtx.lock);
            sm8845_usbcon_printf("[penchg] soc=%u rechg=%u\n", soc, rechg ? 1u : 0u);
        }
    } else if (strncmp(p, "screen ", 7) == 0) {
        opd2515_penchg_set_screen_on(p[7] != '0');
        sm8845_usbcon_printf("[penchg] screen_on=%u\n", (p[7] != '0') ? 1u : 0u);
    } else if (strncmp(p, "reg ", 4) == 0) {
        const char *end = nullptr;
        const uint16_t reg = static_cast<uint16_t>(parseHex(p + 4, &end) & 0xffffu);
        const uint32_t len = (end && *end == ' ') ? parseDec(end) : 2u;
        cmdRegRead(reg, len);
    } else if (strcmp(p, "poll") == 0) {
        IOLockLock(gCtx.lock);
        if (gCtx.st.enabled && gCtx.st.initialized) {
            gCtx.forceWakeI2c = true;
            applyGpiosLocked();
            IOLockUnlock(gCtx.lock);
            IOSleep(60);
            IOLockLock(gCtx.lock);
            handleIrqLocked();
            gCtx.forceWakeI2c = false;
            applyGpiosLocked();
        }
        IOLockUnlock(gCtx.lock);
        cmdStatus();
    } else {
        sm8845_usbcon_printf("[penchg] usage: s6 pen <probe|on|off|status|tx on|tx off|soc N|screen 0|1|reg HEX [len]|poll>\n");
    }
    return 1;
}

} // extern "C"
