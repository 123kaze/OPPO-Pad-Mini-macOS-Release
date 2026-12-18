// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): 67W Fast Charging Driver (Phase C0-S1 + C1 + C2 SuperVOOC v5).
//
// Hardware topology (verified live on Boot S1 & from capture/live.dts):
//   - Master SC8547D (0x6A, id=0x49): i2c@1988000 (TLMM GPIO 80 SDA / 81 SCL, IRQ GPIO 61)
//   - Slave  SC8547D (0x6A, id=0x49): i2c@a8c000  (TLMM GPIO 44 SDA / 45 SCL, IRQ GPIO 28; VBAT floating!)
//   - WAS4783 Switch (0x42, id=0x31): i2c@1990000 (TLMM GPIO 52 SDA / 53 SCL, shared w/ TFA9866)
//   - SOCCP PMIC-GLINK:               PMIC_RTR_SOCCP_APPS (owner=0x800a, via Opd2515Battery.cpp)
//
// Safety discipline (AGENTS.md):
//   - Default OFF at boot (enable via `s6 chg svooc on [10..61]`, `sysctl -w kern.opd2515_fastchg=20`,
//     or boot-arg `opd-fastchg=20`).
//   - NEVER switches WAS4783 away from USB(DP1/DN1) when attached to SDP/CDP (USB data host).
//   - Hardware OVP/OCP + 1s SC8547D watchdog (REG 0x09=0x13) armed before CHG_EN=1 on both CPs.
//   - Slave VBAT ADC reads ~7mV (floating pin on OPD2515); closed-loop uses master VBAT + SOCCP VBAT only.
//   - Lockless emergencyRestoreSync() registered on sm8845_usbcon_register_reset_hook().
//   - Gunyah EL2 ISV=1 compliant: explicit noinline ldr/str MMIO helpers.

#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <stdarg.h>
#include <string.h>

#include "Opd2515PowerProto.h"
#include "Opd2515FastChgProto.h"

extern "C" {
#include "Opd2515FastChg.h"
#include "Opd2515Usb.h"
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out);
int  opd2515_buttons_is_screen_off(void);
uint8_t opd2515_thermal_get_pressure(void);
}

namespace {

using namespace opd2515_fastchg;

// ---- Gunyah EL2 ISV=1 Safe MMIO ----
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint64_t off) {
    uint32_t v = 0;
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(a) : "memory");
    return v;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    uintptr_t a = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(a) : "memory");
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

// ---- Open-Drain TLMM Bit-Bang I2C (100 kHz default; 400 kHz for VOOCPHY TX window) ----
struct BbI2cBus {
    Window wSda, wScl;
    uint32_t savedSda = 0u, savedScl = 0u;
    uint32_t halfTicks = 1u, msTicks = 1000u;
    bool active = false;

    static constexpr uint32_t kOeBit     = 1u << 9;
    static constexpr uint32_t kEgpioPres = 1u << 11;
    static constexpr uint32_t kEgpioEn   = 1u << 12;

    void waitHalf() const {
        const uint64_t end = mach_absolute_time() + halfTicks;
        while (mach_absolute_time() < end) {}
    }
    void pinInit(volatile uint8_t *va) const {
        uint32_t v = mmioRd32(va, 0x00u) & ~0x3ffu;
        mmioWr32(va, 0x04u, 0u);
        v |= 3u;
        if (v & kEgpioPres) v |= kEgpioEn;
        mmioWr32(va, 0x00u, v);
    }
    void low(volatile uint8_t *va) const { mmioWr32(va, 0x00u, mmioRd32(va, 0x00u) | kOeBit); }
    void rel(volatile uint8_t *va) const { mmioWr32(va, 0x00u, mmioRd32(va, 0x00u) & ~kOeBit); }
    uint32_t lvl(volatile uint8_t *va) const { return mmioRd32(va, 0x04u) & 1u; }

    bool sclHigh() const {
        rel(wScl.va);
        const uint64_t end = mach_absolute_time() + msTicks;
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
    bool begin(uint32_t gpioSda, uint32_t gpioScl, uint32_t halfNs = 5000u) {
        uint64_t t = 0ULL;
        nanoseconds_to_absolutetime(halfNs, &t);
        halfTicks = t ? static_cast<uint32_t>(t) : 1u;
        nanoseconds_to_absolutetime(1000000ULL, &t);
        msTicks = t ? static_cast<uint32_t>(t) : 1000u;
        if (!wSda.open(kTlmmPhys + static_cast<uint64_t>(gpioSda) * kTlmmStride, 0x1000ULL) ||
            !wScl.open(kTlmmPhys + static_cast<uint64_t>(gpioScl) * kTlmmStride, 0x1000ULL)) {
            wSda.close(); wScl.close();
            return false;
        }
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
        wSda.close(); wScl.close();
        active = false;
    }

    __attribute__((noinline))
    int readReg8(uint8_t addr, uint8_t reg, uint8_t *outVal) const {
        for (int tries = 0; tries < 3; ++tries) {
            start();
            if (!outByte(static_cast<uint8_t>(addr << 1)) || !outByte(reg)) {
                stop(); busClear(); continue;
            }
            start();
            if (!outByte(static_cast<uint8_t>((addr << 1) | 1u))) {
                stop(); busClear(); continue;
            }
            *outVal = inByte(false);
            stop();
            return 0;
        }
        return -1;
    }

    __attribute__((noinline))
    int readBlock(uint8_t addr, uint8_t startReg, uint8_t *outBuf, uint32_t len) const {
        if (!outBuf || len == 0u) return -1;
        for (int tries = 0; tries < 3; ++tries) {
            start();
            if (!outByte(static_cast<uint8_t>(addr << 1)) || !outByte(startReg)) {
                stop(); busClear(); continue;
            }
            start();
            if (!outByte(static_cast<uint8_t>((addr << 1) | 1u))) {
                stop(); busClear(); continue;
            }
            for (uint32_t i = 0u; i < len; ++i) {
                outBuf[i] = inByte((i + 1u) < len);
            }
            stop();
            return 0;
        }
        return -1;
    }

    __attribute__((noinline))
    int writeReg8(uint8_t addr, uint8_t reg, uint8_t val) const {
        for (int tries = 0; tries < 3; ++tries) {
            start();
            const bool ok = outByte(static_cast<uint8_t>(addr << 1)) &&
                            outByte(reg) && outByte(val);
            stop();
            if (ok) return 0;
            busClear();
        }
        return -1;
    }

    __attribute__((noinline))
    int writeReg16Pair(uint8_t addr, uint8_t reg, uint8_t b0, uint8_t b1) const {
        for (int tries = 0; tries < 2; ++tries) {
            start();
            const bool ok = outByte(static_cast<uint8_t>(addr << 1)) &&
                            outByte(reg) && outByte(b0) && outByte(b1);
            stop();
            if (ok) return 0;
            busClear();
        }
        return -1;
    }
};

constexpr uint32_t kTraceCap = 8192u;

struct FastChgState {
    IOLock *lock = nullptr;
    IOSimpleLock *logLock = nullptr;
    bool inited = false;
    bool resetHooked = false;
    bool sysctlRegistered = false;
    volatile uint32_t workerRunning = 0u;
    volatile uint32_t armedLevel = 0u;    // 0 = OFF, 10..61 = max 100 mA/unit
    volatile uint32_t pdOverrideMv = 0u;
    volatile uint32_t hwTouched = 0u;     // 1 if WAS4783 switched or CP armed/enabled
    volatile uint32_t sessionActive = 0u; // 1 while in SuperVOOC handshake/charging
    uint8_t masterId = kScId8547D;
    uint8_t slaveId  = kScId8547D;
    bool masterCpOn = false;
    bool slaveCpOn  = false;
    bool buckSuspended = false;
    bool cpWorkNotified = false;
    bool wasSwitched = false;
    uint8_t noHsStreak = 0u;
    int32_t lastLoggedP12 = -9999;
    int32_t lastLoggedP67 = -9999;
    DualCpState dualCp = {};
    SvoocFsm fsm = {};
    CgclState cgcl = {};
    SvoocCurveState curve = {};
    SvoocThermalGate gate = {};
    SvoocTempFilter tempFilt = {};
    bool buckThermCapped = false;
    int32_t lastBuckFccUa = -1;
    int32_t lastBuckFvMv = -1;
    Sc8547Adc masterAdc = {};
    Sc8547Adc slaveAdc  = {};
    uint8_t dumpBuf[64];
    uint8_t adcBuf[10];
    uint8_t statBuf[10];
    uint32_t pdoBuf[kPpsMaxPdos];
    char traceBuf[kTraceCap];
    uint32_t traceLen = 0u;
    char traceOut[kTraceCap];
    struct sysctl_oid oidCtrl;
    struct sysctl_oid oidLog;
};

FastChgState gFc;

uint64_t nowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

__attribute__((noinline))
void traceAppendLine(const char *fmt, ...) __printflike(1, 2);

__attribute__((noinline))
void traceAppendLine(const char *fmt, ...) {
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    const uint64_t ms = nowMs();
    int n0 = snprintf(line, sizeof(line), "[%llu.%03llu] ",
                      static_cast<unsigned long long>(ms / 1000ULL),
                      static_cast<unsigned long long>(ms % 1000ULL));
    if (n0 < 0) n0 = 0;
    int n1 = vsnprintf(line + n0, sizeof(line) - static_cast<size_t>(n0), fmt, ap);
    va_end(ap);
    if (n1 < 0) n1 = 0;
    size_t total = static_cast<size_t>(n0 + n1);
    if (total + 2u >= sizeof(line)) total = sizeof(line) - 2u;
    line[total++] = '\n';
    line[total] = '\0';

    if (gFc.logLock) IOSimpleLockLock(gFc.logLock);
    if (gFc.traceLen + total >= kTraceCap) {
        const size_t drop = (kTraceCap / 2u);
        if (gFc.traceLen > drop) {
            memmove(gFc.traceBuf, gFc.traceBuf + drop, gFc.traceLen - drop);
            gFc.traceLen -= static_cast<uint32_t>(drop);
        } else {
            gFc.traceLen = 0u;
        }
    }
    memcpy(gFc.traceBuf + gFc.traceLen, line, total);
    gFc.traceLen += static_cast<uint32_t>(total);
    gFc.traceBuf[gFc.traceLen] = '\0';
    if (gFc.logLock) IOSimpleLockUnlock(gFc.logLock);
}

uint32_t readGpioInputLevel(uint32_t gpio) {
    Window w;
    if (!w.open(kTlmmPhys + static_cast<uint64_t>(gpio) * kTlmmStride, 0x1000ULL)) return 9u;
    const uint32_t lvl = mmioRd32(w.va, 0x04u) & 1u;
    w.close();
    return lvl;
}

uint32_t parseU32(const char *&p) {
    while (*p == ' ') p++;
    uint32_t v = 0u;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + static_cast<uint32_t>(*p - '0');
        p++;
    }
    return v;
}

__attribute__((noinline))
bool fetchSoccpPropRo(uint32_t prop, int32_t *outVal) {
    if (opd2515_battery_soccp_get_ro(prop) != 0) return false;
    for (int i = 0; i < 20; ++i) {
        IOSleep(10);
        int32_t v = 0, r = -1;
        if (opd2515_battery_get_soccp_last(prop, &v, &r) == 0 && r == 0) {
            if (outVal) *outVal = v;
            return true;
        }
    }
    return false;
}

// ---- Low-level WAS4783 & SC8547D helpers (aligned with oplus_chg_v2.ko) ----
__attribute__((noinline))
bool was4783SetFastChg(bool toFastChg) {
    BbI2cBus bus;
    if (!bus.begin(kGpioSwSda, kGpioSwScl, 2500u)) { bus.end(); return false; }
    uint8_t st0 = 0u;
    if (bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &st0) != 0) { bus.end(); return false; }
    if (decodeWas4783Route(st0) == kWasRouteAudio) { bus.end(); return false; }
    const uint8_t sel = toFastChg ? kWasSelFastChg : kWasSelUsb;
    const bool ok = (bus.writeReg8(kI2cAddrWas4783, kWasRegSwSelect, sel) == 0) &&
                    (bus.writeReg8(kI2cAddrWas4783, kWasRegSwEnable, kWasEnDefault) == 0);
    if (ok && toFastChg) IOSleep(10);
    uint8_t rb = 0u;
    if (ok) (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &rb);
    bus.end();
    const uint8_t want = toFastChg ? 0x0fu : 0x05u;
    if (ok && (rb & 0x0fu) == want) {
        gFc.wasSwitched = toFastChg;
        return true;
    }
    return false;
}

__attribute__((noinline))
void sc8547InitDevice(BbI2cBus &bus, bool isSlave) {
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, 0x00u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVacOvp, 0x01u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbusOvp, kScDtVbusOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbatOvp, kScDtVbatOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, isSlave ? kScDtIbusOcpSlave : kScDtIbusOcpMaster);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbatOvpAlm, 0xbfu);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x00u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocMisc, 0x60u);
    uint8_t r09 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, &r09) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, static_cast<uint8_t>(r09 | 0x10u));
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIntMask, 0x02u);
    if (!isSlave) {
        uint8_t r3b = 0u;
        if (bus.readReg8(kI2cAddrSc8547, kScRegOtgCtrl, &r3b) == 0) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegOtgCtrl, static_cast<uint8_t>(r3b | 0x04u));
        }
    }
}

__attribute__((noinline))
void sc8547SvoocHwSetting(BbI2cBus &bus, bool isSlave) {
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVacOvp, 0x01u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbusOvp, kScDtVbusOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, isSlave ? kScDtIbusOcpSlave : kScDtIbusOcpMaster);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, 0x13u); // 2:1 mode + 1s hardware WDT!
    uint8_t r11 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &r11) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(r11 | 0x80u));
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegPmid2Out1, 0x70u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCfg, 0xd1u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocMisc, 0x60u);
    if (!isSlave) {
        // sc8547d_cp_set_sstimeout_ucp_enable(0): disable UCP/SS_TIMEOUT during SVOOC ramp
        uint8_t r05 = 0u, r08 = 0u;
        if (bus.readReg8(kI2cAddrSc8547, kScRegIbusOcp, &r05) == 0) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, static_cast<uint8_t>(r05 | 0x80u));
        }
        if (bus.readReg8(kI2cAddrSc8547, kScRegSsTimeout, &r08) == 0) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegSsTimeout, static_cast<uint8_t>(r08 & 0x1fu));
        }
    }
}

__attribute__((noinline))
void sc8547ResetVoocphy(BbI2cBus &bus, uint8_t devId, bool isSlave) {
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, sc8547ChgCtrlVal(devId, isSlave, false));
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbatOvp, kScDtVbatOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVacOvp, 0x01u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVbusOvp, kScDtVbusOvp);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIbusOcp, isSlave ? kScDtIbusOcpSlave : kScDtIbusOcpMaster);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, 0x10u); // 2:1 mode, disable WDT while idle
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, 0x00u);
    if (!isSlave) {
        (void)bus.writeReg16Pair(kI2cAddrSc8547, kScRegVoocTxHi, 0x00u, 0x00u);
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocIntMask, 0x7fu);
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegDpdmCtrl, 0xc0u);
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x00u);
        (void)bus.writeReg16Pair(kI2cAddrSc8547, kScRegVoocPreHi, 0x00u, 0x00u);
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegIntMask, 0x02u);
}

__attribute__((noinline))
bool sc8547StartVoocphy(BbI2cBus &bus) {
    uint8_t r07 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegChgCtrl, &r07) != 0) return false;
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, static_cast<uint8_t>(r07 | 0x40u)); // REG_RST
    IOSleep(10);
    sc8547InitDevice(bus, false);
    (void)bus.writeReg16Pair(kI2cAddrSc8547, kScRegVoocPreHi, 0x00u, 0x00u);
    uint8_t r34 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegVoocMisc, &r34) == 0) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocMisc, static_cast<uint8_t>(r34 | 0x40u));
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegDpdmCtrl, 0x21u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl0, 0x00u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCfg, 0xd1u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocIntMask, 0x05u);
    // Enable VOOCPHY & trigger handshake pulse
    return bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x81u) == 0;
}

__attribute__((noinline))
bool readEffectiveBatTemp(const Opd2515BatteryTelemetry &t, bool cpActive, int32_t *outTemp) {
    int32_t p67 = 0;
    const bool hasP67 = (opd2515_battery_get_soccp_temp(&p67) == 0);
    const bool hasP12 = (t.tempValid != 0u);
    if (!hasP12 && !hasP67) return false;
    int32_t raw = hasP67 ? p67 : t.batCentiC;
    if (hasP12 && t.batCentiC > raw) raw = t.batCentiC; // fail-safe: pick hotter sensor
    const int32_t filt = svoocFilterTemp(gFc.tempFilt, raw, cpActive);
    if (cpActive && ((hasP12 && t.batCentiC != gFc.lastLoggedP12) || (hasP67 && p67 != gFc.lastLoggedP67))) {
        if (hasP12) gFc.lastLoggedP12 = t.batCentiC;
        if (hasP67) gFc.lastLoggedP67 = p67;
        traceAppendLine("TEMP p12=%d(%u) p67=%d(%u) filt=%d off=%d",
                        t.batCentiC, hasP12 ? 1u : 0u, p67, hasP67 ? 1u : 0u, filt, gFc.tempFilt.offset);
    }
    if (outTemp) *outTemp = filt;
    return true;
}

__attribute__((noinline))
void applyBuckThermalCap(bool tempValid, int32_t batCentiC, bool screenOn) {
    if (!tempValid) return;
    const BuckThermalLimit lim = computeBuckThermalLimit(batCentiC, screenOn, gFc.buckThermCapped);
    gFc.buckThermCapped = lim.capped;
    if (lim.apply && (lim.fccUa != gFc.lastBuckFccUa || lim.fvMv != gFc.lastBuckFvMv)) {
        (void)opd2515_battery_soccp_set(kPropFvMv, lim.fvMv);
        (void)opd2515_battery_soccp_set(kPropFcc, lim.fccUa);
        gFc.lastBuckFccUa = lim.fccUa;
        gFc.lastBuckFvMv = lim.fvMv;
        traceAppendLine("buck-therm: t=%d scr=%u cap=%u fv=%dmV fcc=%duA",
                        batCentiC, screenOn ? 1u : 0u, lim.capped ? 1u : 0u, lim.fvMv, lim.fccUa);
    }
}

__attribute__((noinline))
void safeTeardownSession(const char *reason) {
    traceAppendLine("teardown: %s (mOn=%u sOn=%u sw=%u buck=%u)",
                    reason, gFc.masterCpOn ? 1u : 0u, gFc.slaveCpOn ? 1u : 0u,
                    gFc.wasSwitched ? 1u : 0u, gFc.buckSuspended ? 1u : 0u);
    {
        BbI2cBus sb;
        if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 2500u)) {
            sc8547ResetVoocphy(sb, gFc.slaveId, true);
        }
        sb.end();
        gFc.slaveCpOn = false;
    }
    {
        BbI2cBus mb;
        if (mb.begin(kGpioMasterSda, kGpioMasterScl, 2500u)) {
            sc8547ResetVoocphy(mb, gFc.masterId, false);
        }
        mb.end();
        gFc.masterCpOn = false;
    }
    if (gFc.wasSwitched) {
        (void)was4783SetFastChg(false);
    }
    if (gFc.cpWorkNotified) {
        (void)opd2515_battery_soccp_set(kPropCpWorkStart, 0);
        gFc.cpWorkNotified = false;
    }
    if (gFc.buckSuspended) {
        (void)opd2515_battery_soccp_set(kPropIclOrSusp, -1);
        gFc.buckSuspended = false;
        Opd2515BatteryTelemetry t = {};
        opd2515_battery_get_telemetry(&t);
        int32_t effT = t.batCentiC;
        const bool tOk = readEffectiveBatTemp(t, false, &effT);
        applyBuckThermalCap(tOk, effT, opd2515_buttons_is_screen_off() == 0);
    }
    opd2515_battery_set_fastchg_info(0u, 0u, 0u);
    gFc.dualCp = {};
    __atomic_store_n(&gFc.sessionActive, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gFc.hwTouched, 0u, __ATOMIC_RELEASE);
}

__attribute__((noinline))
uint32_t readCpStatusAndAdc(BbI2cBus &bus, Sc8547Adc &outAdc, bool readAdc) {
    uint32_t faults = 0u;
    if (bus.readBlock(kI2cAddrSc8547, kScRegConvStat, gFc.statBuf, 10u) == 0) {
        // Block read 0x06..0x0f also reads 0x07 (resets 1s WDT!)
        faults = decodeSc8547Faults(gFc.statBuf[0], gFc.statBuf[3], gFc.statBuf[7], gFc.statBuf[9]);
    }
    if (readAdc) {
        uint8_t r11 = 0u;
        if (bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &r11) == 0 && (r11 & 0x80u)) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(r11 | 0x20u));
            if (bus.readBlock(kI2cAddrSc8547, kScRegAdcIbusHi, gFc.adcBuf, 10u) == 0) {
                outAdc = decodeSc8547Adc10(gFc.adcBuf);
            }
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(r11 & ~0x20u));
        }
    }
    return faults;
}

__attribute__((noinline))
void runSvoocSession(uint8_t initLevel) {
    __atomic_store_n(&gFc.sessionActive, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&gFc.hwTouched, 1u, __ATOMIC_RELEASE);
    Opd2515BatteryTelemetry t0 = {};
    opd2515_battery_get_telemetry(&t0);
    int32_t initTemp = t0.batCentiC;
    const bool initTempOk = readEffectiveBatTemp(t0, false, &initTemp);
    const uint32_t initVbat = (t0.vbatMv > 0) ? static_cast<uint32_t>(t0.vbatMv) : 4000u;
    uint8_t sessionCap = initTempOk ? svoocCurveMaxLevel(t0.socPct, initTemp, initVbat) : 0u;
    if (sessionCap == 0u) {
        __atomic_store_n(&gFc.sessionActive, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gFc.hwTouched, 0u, __ATOMIC_RELEASE);
        return;
    }
    svoocCurveInit(gFc.curve, sessionCap);
    gFc.cgcl.idx = 0u;
    gFc.lastLoggedP12 = -9999;
    gFc.lastLoggedP67 = -9999;
    const uint8_t initCgcl = evalSvoocCgcl(gFc.cgcl, estimateShellDeciC(initTemp));
    const uint8_t initPressCap = thermalPressureMaxLevel(opd2515_thermal_get_pressure());
    uint8_t thermalCap = (initCgcl < initPressCap) ? initCgcl : initPressCap;
    uint8_t effInit = (initLevel < sessionCap) ? initLevel : sessionCap;
    if (thermalCap < effInit) effInit = thermalCap;
    uint8_t lastEffTarget = effInit;
    svoocFsmInit(gFc.fsm, effInit);
    gFc.dualCp = {};
    gFc.masterAdc = {};
    gFc.slaveAdc = {};
    traceAppendLine("session start: arm=%u00mA curve=%u00mA cgcl=%u00mA eff=%u00mA soc=%u%% t=%d",
                    initLevel, sessionCap, initCgcl, effInit, t0.socPct, initTemp);

    if (!was4783SetFastChg(true)) {
        safeTeardownSession("was4783-switch-fail");
        return;
    }

    BbI2cBus mb;
    Window wIrq;
    if (!mb.begin(kGpioMasterSda, kGpioMasterScl, 1250u) || // ~400 kHz for <0.2ms TX
        !wIrq.open(kTlmmPhys + static_cast<uint64_t>(kGpioMasterIrq) * kTlmmStride, 0x1000ULL)) {
        wIrq.close(); mb.end();
        safeTeardownSession("master-bus-open-fail");
        return;
    }
    if (!sc8547StartVoocphy(mb)) {
        wIrq.close(); mb.end();
        safeTeardownSession("voocphy-init-fail");
        return;
    }
    traceAppendLine("voocphy armed (0x2b=0x81), waiting 0xa8...");

    uint64_t lastRxMs = nowMs();
    uint64_t lastSlowMs = lastRxMs;
    uint32_t txFailCnt = 0u;
    uint32_t shiftedLogCnt = 0u;
    uint32_t lastSig = 0xffffffffu;
    uint32_t repCnt = 0u;
    const char *exitReason = "stopped";

    while (true) {
        const uint32_t arm = __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE);
        if (arm == 0u) { exitReason = "user-off"; break; }
        uint8_t effTarget = (arm < sessionCap) ? static_cast<uint8_t>(arm) : sessionCap;
        if (thermalCap < effTarget) effTarget = thermalCap;
        if (effTarget != lastEffTarget) {
            traceAppendLine("TARGET %u->%u (arm=%u curve=%u therm=%u)",
                            lastEffTarget, effTarget, arm, sessionCap, thermalCap);
            lastEffTarget = effTarget;
        }
        svoocFsmSetTargetCurr(gFc.fsm, effTarget);

        // Poll GPIO61 active-low IRQ or VOOC_FLAG
        bool justAnsweredRx = false;
        const bool irqLow = ((mmioRd32(wIrq.va, 0x04u) & 1u) == 0u);
        if (irqLow) {
            uint8_t pair[2] = { 0u, 0u };
            if (mb.readBlock(kI2cAddrSc8547, kScRegVoocRxData, pair, 2u) == 0) {
                const uint8_t rx = pair[0];
                const uint8_t flag = pair[1];
                if (flag & kVoocFlagTxFail) {
                    const bool rearmed = svoocFsmOnTxFail(gFc.fsm);
                    txFailCnt++;
                    traceAppendLine("TX_FAIL rx=%02x fl=%02x cnt=%u rearm=%u",
                                    rx, flag, txFailCnt, rearmed ? 1u : 0u);
                    if (flag == 0x0fu || txFailCnt >= 4u) { exitReason = "tx-fail"; break; }
                }
                if ((flag & kVoocFlagRxDone) && flag != 0x0fu) {
                    lastRxMs = nowMs();
                    Opd2515BatteryTelemetry t = {};
                    opd2515_battery_get_telemetry(&t);
                    const uint32_t totalIbus = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
                    const bool limPaused = (opd2515_battery_get_chg_limit_paused() != 0u);
                    const bool safeOk = t.tempValid &&
                                        (checkFastChgSafety(true, 2u, t.batCentiC,
                                                            gFc.masterAdc.vbatMv ? gFc.masterAdc.vbatMv : static_cast<uint32_t>(t.vbatMv),
                                                            t.socPct, 0u, limPaused, true) == kSafeOk);
                    const uint16_t rng = static_cast<uint16_t>(mach_absolute_time() ^ 0x5a3cu);
                    const SvoocStepOut step = svoocFsmOnRx(
                        gFc.fsm, rx, rng,
                        gFc.masterAdc.vbusMv, gFc.masterAdc.vsysMv,
                        t.vbatMv, totalIbus, safeOk);
                    int txRc = 0;
                    if (step.sendTx) {
                        txRc = mb.writeReg16Pair(kI2cAddrSc8547, kScRegVoocTxHi, step.reg2c, step.reg2d);
                        if (step.writePredataSame) {
                            (void)mb.writeReg16Pair(kI2cAddrSc8547, kScRegVoocPreHi, step.reg2c, step.reg2d);
                        }
                        justAnsweredRx = true;
                    }
                    if (step.apAllowFastchg) {
                        traceAppendLine("ALLOW_FASTCHG! model=0x%02x suspBuck+cpStart+hwSet", gFc.fsm.adapterModel);
                        (void)opd2515_battery_soccp_set(kPropIclOrSusp, 0);
                        gFc.buckSuspended = true;
                        (void)opd2515_battery_soccp_set(kPropCpWorkStart, 1);
                        gFc.cpWorkNotified = true;
                        (void)mb.writeReg16Pair(kI2cAddrSc8547, kScRegVoocPreHi, 0x02u, 0x20u); // 0x2002 LE
                        sc8547SvoocHwSetting(mb, false);
                        BbI2cBus sb;
                        if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 2500u)) {
                            sc8547SvoocHwSetting(sb, true);
                        }
                        sb.end();
                        IOSleep(15); // let ADC settle before first cmd 0x02
                    }
                    if (step.enableMasterCp && !gFc.masterCpOn) {
                        traceAppendLine("VBUS_OK! master CHG_EN=1 (vbus=%u vbat=%u)",
                                        gFc.masterAdc.vbusMv, gFc.masterAdc.vbatMv);
                        if (mb.writeReg8(kI2cAddrSc8547, kScRegChgCtrl,
                                         sc8547ChgCtrlVal(gFc.masterId, false, true)) == 0) {
                            gFc.masterCpOn = true;
                        }
                    }
                    // Refresh status (resets 1s WDT) + ADC after TX window is satisfied
                    const uint32_t mf = readCpStatusAndAdc(mb, gFc.masterAdc, gFc.fsm.fastchgAllowedTx);
                    if (mf != 0u && gFc.masterCpOn) {
                        traceAppendLine("MASTER FAULT=0x%x", mf);
                        exitReason = "master-fault";
                        break;
                    }
                    if (step.abortSession) {
                        traceAppendLine("FSM abort rx=%02x c=%02x loc=%04x far=%04x",
                                        rx, step.cmdHandled, gFc.fsm.codeIdLocal, gFc.fsm.codeIdFar);
                        exitReason = "fsm-abort";
                        break;
                    }
                    const bool shiftedRx = ((rx >> 5) != 4u && (rx >> 5) != 5u && (rx >> 5) != 3u);
                    const uint32_t sig = (static_cast<uint32_t>(rx) << 24) |
                                         (static_cast<uint32_t>(step.cmdHandled) << 16) |
                                         (static_cast<uint32_t>(step.reg2c) << 8) | step.reg2d;
                    if (sig == lastSig && txRc == 0 && step.cmdHandled != 0x01u) {
                        repCnt++;
                        if (repCnt == 1u || (repCnt % 20u) == 0u) {
                            traceAppendLine("  ...repeat rx=%02x tx=%02x%02x x%u", rx, step.reg2c, step.reg2d, repCnt);
                        }
                    } else {
                        if (repCnt > 1u) {
                            traceAppendLine("  ...repeated x%u total", repCnt);
                        }
                        lastSig = sig;
                        repCnt = 0u;
                        if (gFc.fsm.rxFrames <= 30u || (gFc.fsm.rxFrames % 10u) == 0u ||
                            step.cmdHandled != 0x01u || (shiftedRx && shiftedLogCnt < 5u) || txRc != 0) {
                            if (shiftedRx) shiftedLogCnt++;
                            traceAppendLine("rx=%02x fl=%02x c=%02x p=%u h=%u tx=%02x%02x(%d) vb=%u vs=%u ib=%u+%u",
                                            rx, flag, step.cmdHandled,
                                            static_cast<unsigned>(gFc.fsm.protoType),
                                            static_cast<unsigned>(gFc.fsm.replyHead),
                                            step.reg2c, step.reg2d, txRc,
                                            gFc.masterAdc.vbusMv, gFc.masterAdc.vbatMv,
                                            gFc.masterAdc.ibusMa, gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
                        }
                    }
                } else {
                    (void)readCpStatusAndAdc(mb, gFc.masterAdc, false);
                }
            }
        }

        const uint64_t tNow = nowMs();
        const uint64_t idleMs = tNow - lastRxMs;
        if (!gFc.fsm.firstFrameOk && idleMs > 2500ULL) { exitReason = "no-handshake"; break; }
        if (gFc.fsm.firstFrameOk && idleMs > 3000ULL) { exitReason = "rx-timeout"; break; }

        // Phase-lock slow-path I2C (slave CP reads/toggles) right after answering an RX frame
        // so it lands in the ~40 ms quiet window between heartbeats instead of colliding with
        // the 1.536 ms TX window. Fall back if idle >= 400 ms so WDT stays fed.
        const bool slowDue = ((tNow - lastSlowMs) >= 400ULL) &&
                             (justAnsweredRx || !gFc.fsm.firstFrameOk || idleMs >= 400ULL);
        if (slowDue) {
            const uint32_t dtMs = (tNow > lastSlowMs) ? static_cast<uint32_t>(tNow - lastSlowMs) : 400u;
            lastSlowMs = tNow;
            // Feed master WDT even between heartbeats
            (void)readCpStatusAndAdc(mb, gFc.masterAdc, gFc.masterCpOn);
            Opd2515BatteryTelemetry t = {};
            opd2515_battery_get_telemetry(&t);
            int32_t effTemp = t.batCentiC;
            const bool tOk = readEffectiveBatTemp(t, gFc.masterCpOn, &effTemp);
            const uint32_t refVbat = gFc.masterAdc.vbatMv ? gFc.masterAdc.vbatMv : static_cast<uint32_t>(t.vbatMv);
            const bool limPaused = (opd2515_battery_get_chg_limit_paused() != 0u);
            if (gFc.masterCpOn && (limPaused || !tOk || effTemp > kSafeMaxTempCentiC ||
                                   effTemp < kSafeMinTempCentiC || refVbat > kSafeMaxVbatMv || t.socPct >= kSafeMaxSocPct)) {
                if (tOk) thermalGateOnTrip(gFc.gate, effTemp);
                traceAppendLine("SAFETY TRIP temp=%d(v=%u) vbat=%u soc=%u lim=%u",
                                effTemp, tOk ? 1u : 0u, refVbat, t.socPct, limPaused ? 1u : 0u);
                exitReason = limPaused ? "chg-limit-80" : "safety-trip";
                break;
            }
            // 1. Monotonic cell curve (SOC x temp + time-limited peak tiers + duplicate-voltage steps)
            const uint8_t curveMax = tOk ? svoocCurveMaxLevel(t.socPct, effTemp, refVbat) : 0u;
            const uint8_t curveRow = gFc.masterCpOn
                ? svoocCurveStep(gFc.curve, refVbat, dtMs, effTemp >= 3500)
                : sessionCap;
            const uint8_t curve = (curveMax == 0u || curveRow == 0u) ? 0u
                                : (curveMax < curveRow) ? curveMax : curveRow;
            if (curve == 0u && gFc.masterCpOn) {
                if (tOk && effTemp >= 4400) thermalGateOnTrip(gFc.gate, kSafeMaxTempCentiC);
                traceAppendLine("CURVE STOP temp=%d vbat=%u soc=%u", effTemp, refVbat, t.socPct);
                exitReason = "curve-stop";
                break;
            }
            if (curve > 0u && curve < sessionCap) {
                traceAppendLine("TAPER curve %u->%u (row=%u soc=%u%% t=%d vb=%u)",
                                sessionCap, curve, gFc.curve.idx, t.socPct, effTemp, refVbat);
                sessionCap = curve;
            }
            // 2. Hysteresis thermal cap: stock cgcl shell-temp table (38..44 C) x Stage 7 thermal pressure
            if (tOk) {
                const int32_t shellDeci = estimateShellDeciC(effTemp);
                const uint8_t newCgcl = evalSvoocCgcl(gFc.cgcl, shellDeci);
                const uint8_t press = opd2515_thermal_get_pressure();
                const uint8_t newPressCap = thermalPressureMaxLevel(press);
                const uint8_t newTherm = (newCgcl < newPressCap) ? newCgcl : newPressCap;
                if (newTherm != thermalCap) {
                    traceAppendLine("THERM cap %u->%u (cgcl[%u]=%u p=%u shell=%d.%dC)",
                                    thermalCap, newTherm, gFc.cgcl.idx, newCgcl, press,
                                    shellDeci / 10, (shellDeci < 0 ? -shellDeci : shellDeci) % 10);
                    thermalCap = newTherm;
                }
            }
            if (gFc.masterCpOn) {
                const uint32_t totIbPre = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
                bool taperStuck = false;
                if (svoocFsmPollCurrWatchdog(gFc.fsm, totIbPre, &taperStuck)) {
                    traceAppendLine("CURR WDOG rearm 0x7f (sent=%u tgt=%u ib=%umA fail=%u)",
                                    gFc.fsm.sentCurrLevel, gFc.fsm.targetCurrLevel, totIbPre, gFc.fsm.adjustFailCnt);
                } else if (taperStuck) {
                    if (t.tempValid && t.batCentiC >= 4100) thermalGateOnTrip(gFc.gate, kSafeMaxTempCentiC);
                    traceAppendLine("TAPER STUCK abort (sent=%u tgt=%u ib=%umA)",
                                    gFc.fsm.sentCurrLevel, gFc.fsm.targetCurrLevel, totIbPre);
                    exitReason = "taper-stuck";
                    break;
                }
                BbI2cBus sb;
                if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 1250u)) {
                    const uint32_t sf = readCpStatusAndAdc(sb, gFc.slaveAdc, gFc.slaveCpOn);
                    if (sf != 0u && gFc.slaveCpOn) {
                        traceAppendLine("SLAVE FAULT=0x%x -> disable slave", sf);
                        (void)sb.writeReg8(kI2cAddrSc8547, kScRegChgCtrl,
                                           sc8547ChgCtrlVal(gFc.slaveId, true, false));
                        gFc.slaveCpOn = false;
                    } else {
                        const uint32_t totIb = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
                        const bool wantSlave = evalSlaveCpHyst(gFc.dualCp, totIb, 1400u, 1100u, 3u);
                        if (wantSlave && !gFc.slaveCpOn) {
                            sc8547SvoocHwSetting(sb, true);
                            if (sb.writeReg8(kI2cAddrSc8547, kScRegChgCtrl,
                                             sc8547ChgCtrlVal(gFc.slaveId, true, true)) == 0) {
                                gFc.slaveCpOn = true;
                                traceAppendLine("SLAVE CP ON (totIb=%umA)", totIb);
                            }
                        } else if (!wantSlave && gFc.slaveCpOn) {
                            (void)sb.writeReg8(kI2cAddrSc8547, kScRegChgCtrl,
                                               sc8547ChgCtrlVal(gFc.slaveId, true, false));
                            gFc.slaveCpOn = false;
                            traceAppendLine("SLAVE CP OFF (totIb=%umA)", totIb);
                        }
                    }
                }
                sb.end();
                const uint32_t totIb = gFc.masterAdc.ibusMa + (gFc.slaveCpOn ? gFc.slaveAdc.ibusMa : 0u);
                opd2515_battery_set_fastchg_info(1u, gFc.masterAdc.vbusMv, totIb);
            }
        }

        // Steady-state heartbeat period is 44..48 ms; sleep the first 32 ms of the quiet window
        // so the CPU core can enter C4 instead of hitting a 6.67 kHz timer storm, leaving >=12 ms
        // of tight 150 us polling before the next <1.536 ms TX window.
        const uint64_t afterMs = nowMs();
        const uint64_t sinceRx = (afterMs >= lastRxMs) ? (afterMs - lastRxMs) : 0ULL;
        if (gFc.masterCpOn && gFc.fsm.rxFrames > 20u &&
            gFc.fsm.currChangeReq == 0u && gFc.fsm.adjustState == 0u &&
            (!irqLow || justAnsweredRx) && sinceRx < 28ULL) {
            IOSleep(static_cast<uint32_t>(28ULL - sinceRx));
        } else {
            IODelay(150u);
        }
    }

    // Snapshot master/slave fault status before tearing down for post-mortem diagnostics
    if (gFc.masterCpOn || gFc.slaveCpOn) {
        const uint32_t mf = readCpStatusAndAdc(mb, gFc.masterAdc, false);
        const uint8_t m06 = gFc.statBuf[0], m09 = gFc.statBuf[3], m0d = gFc.statBuf[7], m0f = gFc.statBuf[9];
        uint32_t sf = 0u;
        uint8_t s06 = 0u, s0f = 0u;
        BbI2cBus sb;
        if (sb.begin(kGpioSlaveSda, kGpioSlaveScl, 1250u)) {
            sf = readCpStatusAndAdc(sb, gFc.slaveAdc, false);
            s06 = gFc.statBuf[0]; s0f = gFc.statBuf[9];
        }
        sb.end();
        traceAppendLine("pre-td n=%u m(06=%02x 09=%02x 0d=%02x 0f=%02x f=%x) s(06=%02x 0f=%02x f=%x)",
                        gFc.fsm.rxFrames, m06, m09, m0d, m0f, mf, s06, s0f, sf);
    }

    if (gFc.fsm.firstFrameOk) {
        gFc.noHsStreak = 0u;
    } else if (strcmp(exitReason, "no-handshake") == 0 && gFc.noHsStreak < 255u) {
        gFc.noHsStreak++;
        if (gFc.noHsStreak >= kMaxNoHandshakeRetries) {
            traceAppendLine("no-handshake limit (%u) reached; pausing until unplug", gFc.noHsStreak);
        }
    }
    wIrq.close();
    mb.end();
    safeTeardownSession(exitReason);
}

void svoocWorkerEntry(void *, wait_result_t) {
    traceAppendLine("worker started");
    while (__atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE) != 0u) {
        const uint32_t arm = __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE);
        if (arm == 0u) break;

        Opd2515BatteryTelemetry t = {};
        opd2515_battery_get_telemetry(&t);
        if (t.up && t.usbOnline) {
            int32_t effTemp = t.batCentiC;
            const bool tOk = readEffectiveBatTemp(t, false, &effTemp);
            applyBuckThermalCap(tOk, effTemp, opd2515_buttons_is_screen_off() == 0);
            const uint32_t vbat = static_cast<uint32_t>(t.vbatMv > 0 ? t.vbatMv : 0);
            const bool gateOk = thermalGateAllows(gFc.gate, tOk, effTemp);
            const bool curveOk = gateOk && (svoocCurveMaxLevel(t.socPct, effTemp, vbat > 0u ? vbat : 4000u) > 0u);
            // Note: op=0x32 prop=6 stays 1 even on OPPO 67W wall chargers (verified live), so rely on
            // OEM prop7/prop8 (isConfirmedWallCharger) plus kMaxNoHandshakeRetries to stop stale retries.
            if (gateOk && curveOk && gFc.noHsStreak < kMaxNoHandshakeRetries &&
                !opd2515_usb_is_host_active() && !opd2515_usb_is_own_bus()) {
                int32_t p7 = 0, p8 = 0;
                const bool ok7 = fetchSoccpPropRo(kPropChgType, &p7);
                const bool ok8 = fetchSoccpPropRo(kPropChgSubType, &p8);
                const uint32_t ctype = mapChargerType(ok7 ? static_cast<uint32_t>(p7) : 0u,
                                                      ok8 ? static_cast<uint32_t>(p8) : 0u);
                const bool wallOk = isConfirmedWallCharger(ok7, ctype);
                const bool limPaused = (opd2515_battery_get_chg_limit_paused() != 0u);
                const SafetyReject rej = wallOk
                    ? checkFastChgSafety(true, ctype, effTemp, vbat, t.socPct, 0u, limPaused, true)
                    : kSafeRejectUsbHost;
                if (rej == kSafeOk) {
                    runSvoocSession(static_cast<uint8_t>(arm));
                    const int coolSteps = (gFc.gate.overTempLocked || gFc.gate.underTempLocked) ? 150 : 30;
                    for (int i = 0; i < coolSteps && __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE) != 0u; ++i) {
                        IOSleep(100);
                    }
                    continue;
                }
            }
        } else if (t.up && !t.usbOnline) {
            gFc.buckThermCapped = false;
            gFc.lastBuckFccUa = -1;
            gFc.lastBuckFvMv = -1;
            gFc.noHsStreak = 0u;
        }
        IOSleep(500);
    }
    if (__atomic_load_n(&gFc.hwTouched, __ATOMIC_ACQUIRE)) {
        safeTeardownSession("worker-exit");
    }
    __atomic_store_n(&gFc.workerRunning, 0u, __ATOMIC_RELEASE);
    traceAppendLine("worker exited");
    thread_terminate(current_thread());
}

__attribute__((noinline))
void setArmedLevel(uint32_t level) {
    if (level > 0u) {
        if (level < 10u) level = 10u;
        if (level > 61u) level = 61u;
    }
    __atomic_store_n(&gFc.armedLevel, level, __ATOMIC_RELEASE);
    gFc.noHsStreak = 0u;
    traceAppendLine("armedLevel=%u", level);
    if (level > 0u && __atomic_exchange_n(&gFc.workerRunning, 1u, __ATOMIC_ACQ_REL) == 0u) {
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(svoocWorkerEntry, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
            thread_deallocate(th);
        } else {
            __atomic_store_n(&gFc.workerRunning, 0u, __ATOMIC_RELEASE);
        }
    }
}

// ---- Sysctl handlers (Wi-Fi SSH remote observability & control without USB serial) ----
int sysctlFastChgCtrl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int32_t val = static_cast<int32_t>(__atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE));
    int err = sysctl_io_number(req, val, sizeof(val), &val, nullptr);
    if (err == 0 && req->newptr != USER_ADDR_NULL) {
        setArmedLevel((val <= 0) ? 0u : static_cast<uint32_t>(val));
    }
    return err;
}

int sysctlFastChgLog(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    uint32_t n = 0u;
    if (gFc.logLock) IOSimpleLockLock(gFc.logLock);
    n = gFc.traceLen;
    if (n >= kTraceCap) n = kTraceCap - 1u;
    memcpy(gFc.traceOut, gFc.traceBuf, n);
    gFc.traceOut[n] = '\0';
    if (gFc.logLock) IOSimpleLockUnlock(gFc.logLock);
    return SYSCTL_OUT(req, gFc.traceOut, n + 1u);
}

// ---- Phase C0-S1 Read-Only Probes & Phase C1 Fixed PD ----
__attribute__((noinline))
void probeSc8547Ro(const char *tag, uint32_t sda, uint32_t scl, uint32_t irqGpio, uint8_t *outId) {
    BbI2cBus bus;
    const uint32_t irqLvl = readGpioInputLevel(irqGpio);
    if (!bus.begin(sda, scl)) {
        sm8845_usbcon_printf("[chg] %s (GPIO %u/%u @0x%02x): bus NOT idle (irqG%u=%u)\r\n",
                             tag, sda, scl, kI2cAddrSc8547, irqGpio, irqLvl);
        bus.end();
        return;
    }
    uint8_t id = 0u, r00 = 0u, r04 = 0u, r05 = 0u, r06 = 0u, r07 = 0u, r09 = 0u, r0d = 0u, r0f = 0u, r11 = 0u, r2b = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegDeviceId, &id) != 0) {
        sm8845_usbcon_printf("[chg] %s (GPIO %u/%u @0x%02x): NO ACK (irqG%u=%u)\r\n",
                             tag, sda, scl, kI2cAddrSc8547, irqGpio, irqLvl);
        bus.end();
        return;
    }
    if (outId && (id == kScId8547D || id == kScId8547G)) *outId = id;
    (void)bus.readReg8(kI2cAddrSc8547, kScRegVbatOvp, &r00);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegVbusOvp, &r04);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegIbusOcp, &r05);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegConvStat, &r06);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegChgCtrl, &r07);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegCtrl2Wdt, &r09);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegPmid2Out1, &r0d);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegIntFlag, &r0f);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &r11);
    (void)bus.readReg8(kI2cAddrSc8547, kScRegVoocCtrl, &r2b);
    bus.end();

    const uint32_t faults = decodeSc8547Faults(r06, r09, r0d, r0f);
    const char *chipName = (id == kScId8547D) ? "SC8547D" : (id == kScId8547G) ? "SC8547G" : "UNKNOWN";
    sm8845_usbcon_printf(
        "[chg] %s: id=0x%02x(%s) chgEn=%u sw=%u mode=%s wdt=%u adcEn=%u voocCtrl=0x%02x irqG%u=%u\r\n"
        "[chg]   prot: vbatOvp=0x%02x vbusOvp=0x%02x ibusOcp=0x%02x | stat(06=%02x 09=%02x 0d=%02x 0f=%02x) faults=0x%x\r\n",
        tag, id, chipName, (r07 >> 7) & 1u, (r06 >> 2) & 1u,
        (r09 & 0x80u) ? "1:1" : "2:1", r09 & 7u, (r11 >> 7) & 1u, r2b, irqGpio, irqLvl,
        r00, r04, r05, r06, r09, r0d, r0f, faults);
}

__attribute__((noinline))
void probeWas4783Ro() {
    BbI2cBus bus;
    if (!bus.begin(kGpioSwSda, kGpioSwScl)) {
        sm8845_usbcon_printf("[chg] was4783 (GPIO 52/53 @0x42): bus NOT idle\r\n");
        bus.end();
        return;
    }
    uint8_t id = 0u, r04 = 0u, r05 = 0u, r06 = 0u;
    if (bus.readReg8(kI2cAddrWas4783, kWasRegDeviceId, &id) != 0) {
        sm8845_usbcon_printf("[chg] was4783 (GPIO 52/53 @0x42): NO ACK\r\n");
        bus.end();
        return;
    }
    (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwEnable, &r04);
    (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwSelect, &r05);
    (void)bus.readReg8(kI2cAddrWas4783, kWasRegSwStatus0, &r06);
    bus.end();
    sm8845_usbcon_printf("[chg] was4783: id=0x%02x(%s) en(04)=0x%02x sel(05)=0x%02x st0(06)=0x%02x route=%s\r\n",
                         id, (id == kWasIdWas4783) ? "WAS4783" : "OTHER",
                         r04, r05, r06, wasRouteStr(decodeWas4783Route(r06)));
}

__attribute__((noinline))
void readSc8547AdcSafe(const char *tag, uint32_t sda, uint32_t scl) {
    BbI2cBus bus;
    if (!bus.begin(sda, scl)) { sm8845_usbcon_printf("[chg] %s adc: bus NOT idle\r\n", tag); bus.end(); return; }
    uint8_t orig11 = 0u;
    if (bus.readReg8(kI2cAddrSc8547, kScRegAdcCtrl, &orig11) != 0) {
        sm8845_usbcon_printf("[chg] %s adc: NO ACK\r\n", tag); bus.end(); return;
    }
    if ((orig11 & 0x80u) == 0u) {
        (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(orig11 | 0x80u));
        IOSleep(40);
    }
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, static_cast<uint8_t>(orig11 | 0xa0u));
    const int rc = bus.readBlock(kI2cAddrSc8547, kScRegAdcIbusHi, gFc.adcBuf, 10u);
    (void)bus.writeReg8(kI2cAddrSc8547, kScRegAdcCtrl, orig11);
    bus.end();
    if (rc != 0) { sm8845_usbcon_printf("[chg] %s adc: readBlock failed\r\n", tag); return; }
    const Sc8547Adc a = decodeSc8547Adc10(gFc.adcBuf);
    sm8845_usbcon_printf("[chg] %s adc (orig11=0x%02x): vbus=%umV ibus=%umA vac=%umV vsys=%umV vbat=%umV\r\n",
                         tag, orig11, a.vbusMv, a.ibusMa, a.vacMv, a.vsysMv, a.vbatMv);
}

__attribute__((noinline))
void dumpSc8547RegsRo(const char *tag, uint32_t sda, uint32_t scl, uint32_t count) {
    if (count > sizeof(gFc.dumpBuf)) count = sizeof(gFc.dumpBuf);
    BbI2cBus bus;
    if (!bus.begin(sda, scl)) { sm8845_usbcon_printf("[chg] %s dump: bus NOT idle\r\n", tag); bus.end(); return; }
    const int rc = bus.readBlock(kI2cAddrSc8547, 0x00u, gFc.dumpBuf, count);
    bus.end();
    if (rc != 0) { sm8845_usbcon_printf("[chg] %s dump: readBlock failed\r\n", tag); return; }
    sm8845_usbcon_printf("[chg] %s regs 0x00..0x%02x:\r\n", tag, count - 1u);
    for (uint32_t i = 0u; i < count; i += 16u) {
        sm8845_usbcon_printf("[chg]   %02x:", i);
        for (uint32_t j = 0u; j < 16u && (i + j) < count; ++j) {
            sm8845_usbcon_printf(" %02x", gFc.dumpBuf[i + j]);
        }
        sm8845_usbcon_printf("\r\n");
    }
}

__attribute__((noinline))
void querySoccpSummaryRo() {
    Opd2515BatteryTelemetry t = {};
    opd2515_battery_get_telemetry(&t);
    sm8845_usbcon_printf("[chg] soccp: up=%u valid=%u tValid=%u soc=%u%% vbat=%dmV ibat=%dmA temp=%d.%02dC usb=%u(%dmV/%dmA) pdOvr=%umV armed=%u act=%u\r\n",
                         t.up, t.valid, t.tempValid, t.socPct, t.vbatMv, t.ibatMa,
                         t.batCentiC / 100, (t.batCentiC < 0 ? -t.batCentiC : t.batCentiC) % 100,
                         t.usbOnline, t.vbusMv, t.ibusMa,
                         __atomic_load_n(&gFc.pdOverrideMv, __ATOMIC_ACQUIRE),
                         __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE),
                         __atomic_load_n(&gFc.sessionActive, __ATOMIC_ACQUIRE));
    sm8845_usbcon_printf("[chg] therm: cgcl=%u gate(hi=%u lo=%u) buckCap=%u(fv=%d fcc=%d) press=%u scr=%u\r\n",
                         gFc.cgcl.idx, gFc.gate.overTempLocked ? 1u : 0u, gFc.gate.underTempLocked ? 1u : 0u,
                         gFc.buckThermCapped ? 1u : 0u, gFc.lastBuckFvMv, gFc.lastBuckFccUa,
                         opd2515_thermal_get_pressure(), (opd2515_buttons_is_screen_off() == 0) ? 1u : 0u);
    int32_t icl = 0, p7 = 0, p8 = 0, pres = 0, pdsv = 0, cc = 0, tcm = 0;
    const bool okIcl  = fetchSoccpPropRo(kPropIclOrSusp, &icl);
    const bool ok7    = fetchSoccpPropRo(kPropChgType, &p7);
    const bool ok8    = fetchSoccpPropRo(kPropChgSubType, &p8);
    const bool okPres = fetchSoccpPropRo(kPropInputPresent, &pres);
    const bool okPdsv = fetchSoccpPropRo(kPropPdSvooc, &pdsv);
    const bool okCc   = fetchSoccpPropRo(kPropCcOrient, &cc);
    const bool okTcm  = fetchSoccpPropRo(kPropTypecMode, &tcm);
    const uint32_t mapped = mapChargerType(ok7 ? static_cast<uint32_t>(p7) : 0u,
                                           ok8 ? static_cast<uint32_t>(p8) : 0u);
    sm8845_usbcon_printf("[chg] soccp_ro: icl=%duA(%u) p7=%d p8=%d mappedType=%u(host=%u) present=%d(%u) pd_svooc=%d(%u) cc=%d(%u) mode=%d(%u)\r\n",
                         icl, okIcl ? 1u : 0u, p7, p8, mapped, isUsbDataHostType(mapped) ? 1u : 0u,
                         pres, okPres ? 1u : 0u, pdsv, okPdsv ? 1u : 0u, cc, okCc ? 1u : 0u, tcm, okTcm ? 1u : 0u);
}

__attribute__((noinline))
void queryPdoRo() {
    const int rc = opd2515_battery_req_pdo_ro();
    sm8845_usbcon_printf("[chg] pdo: req 0x10004 send_rc=%d\r\n", rc);
    if (rc != 0) return;
    IOSleep(200);
    uint32_t cnt = 0u, vmax = 0u, imax = 0u;
    if (opd2515_battery_get_pdo_cache(gFc.pdoBuf, &cnt, &vmax, &imax) != 0) {
        sm8845_usbcon_printf("[chg] pdo: no cached response yet\r\n");
        return;
    }
    sm8845_usbcon_printf("[chg] pdo: cnt=%u vmax=%u imax=%u\r\n", cnt, vmax, imax);
    for (uint32_t i = 0u; i < kPpsMaxPdos; ++i) {
        if (gFc.pdoBuf[i] == 0u) continue;
        const PdoInfo p = decodePdo(gFc.pdoBuf[i]);
        sm8845_usbcon_printf("[chg]   PDO[%u]=0x%08x type=%u(%s) %u..%umV max=%umA\r\n",
                             i, p.raw, p.type,
                             (p.type == 0u) ? "FIXED" : (p.type == 3u) ? "PPS" : "OTHER",
                             p.minMv, p.maxMv, p.maxMa);
    }
}

__attribute__((noinline))
void setFixedPdSafe(uint32_t mv) {
    if (!isValidFixedPdMv(mv)) {
        sm8845_usbcon_printf("[chg] pd: REFUSED invalid voltage %umV (allowed: 5000|9000|12000)\r\n", mv);
        return;
    }
    Opd2515BatteryTelemetry t = {};
    opd2515_battery_get_telemetry(&t);
    if (!t.up || !t.usbOnline) {
        sm8845_usbcon_printf("[chg] pd: REFUSED soccp_up=%u usbOnline=%u\r\n", t.up, t.usbOnline);
        return;
    }
    int32_t p7 = 0, p8 = 0;
    const bool ok7 = fetchSoccpPropRo(kPropChgType, &p7);
    const bool ok8 = fetchSoccpPropRo(kPropChgSubType, &p8);
    const uint32_t ctype = mapChargerType(ok7 ? static_cast<uint32_t>(p7) : 0u,
                                          ok8 ? static_cast<uint32_t>(p8) : 0u);
    if (opd2515_usb_is_host_active() || opd2515_usb_is_own_bus()) {
        sm8845_usbcon_printf("[chg] pd: REFUSED while USB host/own-bus active\r\n");
        return;
    }
    if (mv > 5000u && !isConfirmedWallCharger(ok7, ctype)) {
        sm8845_usbcon_printf("[chg] pd: REFUSED >5V on USB data host (ok7=%u type=%u)\r\n",
                             ok7 ? 1u : 0u, ctype);
        return;
    }
    const int rc = opd2515_battery_soccp_set(kPropFixedPdMv, static_cast<int32_t>(mv));
    if (rc == 0) __atomic_store_n(&gFc.pdOverrideMv, (mv == 5000u) ? 0u : mv, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[chg] pd: SET prop=0x47 val=%umV send_rc=%d (ctype=%u)\r\n", mv, rc, ctype);
}

__attribute__((noinline))
void dumpTraceLog() {
    if (gFc.logLock) IOSimpleLockLock(gFc.logLock);
    const uint32_t n = gFc.traceLen;
    memcpy(gFc.traceOut, gFc.traceBuf, n);
    gFc.traceOut[n] = '\0';
    if (gFc.logLock) IOSimpleLockUnlock(gFc.logLock);
    sm8845_usbcon_printf("\r\n[chg] === FastChg Trace (%u B) ===\r\n", n);
    // Print line-by-line to stay well below sm8845_usbcon_printf's single-call buffer (~512 B)
    uint32_t pos = 0u;
    while (pos < n) {
        uint32_t end = pos;
        while (end < n && gFc.traceOut[end] != '\n' && (end - pos) < 160u) end++;
        const char saved = gFc.traceOut[end];
        gFc.traceOut[end] = '\0';
        sm8845_usbcon_printf("%s\r\n", gFc.traceOut + pos);
        gFc.traceOut[end] = saved;
        pos = (saved == '\n') ? (end + 1u) : end;
    }
    sm8845_usbcon_printf("[chg] === End ===\r\n");
}

void fastChgResetHook(void) {
    opd2515_fastchg_emergency_restore();
}

} // namespace

extern "C" void opd2515_fastchg_get_hwmon(uint32_t *outArmed, uint8_t *outActive,
                                          uint8_t *outMasterOn, uint8_t *outSlaveOn,
                                          int32_t *outVbusMv, int32_t *outIbusMa) {
    if (outArmed) *outArmed = __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE);
    if (outActive) *outActive = __atomic_load_n(&gFc.sessionActive, __ATOMIC_ACQUIRE) ? 1u : 0u;
    if (outMasterOn) *outMasterOn = gFc.masterCpOn ? 1u : 0u;
    if (outSlaveOn) *outSlaveOn = gFc.slaveCpOn ? 1u : 0u;
    if (outVbusMv) *outVbusMv = static_cast<int32_t>(gFc.masterAdc.vbusMv);
    if (outIbusMa) *outIbusMa = static_cast<int32_t>(gFc.masterAdc.ibusMa + gFc.slaveAdc.ibusMa);
}

extern "C" void opd2515_fastchg_init(void) {
    if (gFc.inited) return;
    gFc.inited = true;
    gFc.lock = IOLockAlloc();
    gFc.logLock = IOSimpleLockAlloc();
    if (!gFc.resetHooked) {
        sm8845_usbcon_register_reset_hook(fastChgResetHook);
        gFc.resetHooked = true;
    }
    if (!gFc.sysctlRegistered) {
        memset(&gFc.oidCtrl, 0, sizeof(gFc.oidCtrl));
        gFc.oidCtrl.oid_parent  = &sysctl__kern_children;
        gFc.oidCtrl.oid_number  = OID_AUTO;
        gFc.oidCtrl.oid_kind    = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gFc.oidCtrl.oid_name    = "opd2515_fastchg";
        gFc.oidCtrl.oid_handler = sysctlFastChgCtrl;
        gFc.oidCtrl.oid_fmt     = "I";
        gFc.oidCtrl.oid_descr   = "OPD2515 SuperVOOC max current (0=OFF, 10..61 x100mA)";
        gFc.oidCtrl.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gFc.oidCtrl);

        memset(&gFc.oidLog, 0, sizeof(gFc.oidLog));
        gFc.oidLog.oid_parent  = &sysctl__kern_children;
        gFc.oidLog.oid_number  = OID_AUTO;
        gFc.oidLog.oid_kind    = static_cast<int>(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
        gFc.oidLog.oid_name    = "opd2515_fastchg_log";
        gFc.oidLog.oid_handler = sysctlFastChgLog;
        gFc.oidLog.oid_fmt     = "A";
        gFc.oidLog.oid_descr   = "OPD2515 SuperVOOC trace ring buffer";
        gFc.oidLog.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&gFc.oidLog);
        gFc.sysctlRegistered = true;
    }
    uint32_t bootLvl = 0u;
    if (PE_parse_boot_argn("opd-fastchg", &bootLvl, sizeof(bootLvl)) && bootLvl > 0u) {
        setArmedLevel(bootLvl);
    }
}

extern "C" void opd2515_fastchg_emergency_restore(void) {
    // Panic/reset-safe (lockless): stop worker, disable both CPs, restore WAS4783 to USB, resume buck.
    __atomic_store_n(&gFc.armedLevel, 0u, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&gFc.pdOverrideMv, 0u, __ATOMIC_ACQ_REL) != 0u) {
        (void)opd2515_battery_soccp_set(kPropFixedPdMv, 5000);
    }
    if (__atomic_exchange_n(&gFc.hwTouched, 0u, __ATOMIC_ACQ_REL) != 0u) {
        BbI2cBus bus;
        if (bus.begin(kGpioSlaveSda, kGpioSlaveScl, 2500u)) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, 0x01u);
        }
        bus.end();
        if (bus.begin(kGpioMasterSda, kGpioMasterScl, 2500u)) {
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegChgCtrl, 0x00u);
            (void)bus.writeReg8(kI2cAddrSc8547, kScRegVoocCtrl, 0x00u);
        }
        bus.end();
        if (bus.begin(kGpioSwSda, kGpioSwScl, 2500u)) {
            (void)bus.writeReg8(kI2cAddrWas4783, kWasRegSwSelect, kWasSelUsb);
            (void)bus.writeReg8(kI2cAddrWas4783, kWasRegSwEnable, kWasEnDefault);
        }
        bus.end();
        (void)opd2515_battery_soccp_set(kPropIclOrSusp, -1);
    }
}

extern "C" int opd2515_fastchg_handle_s6_cmd(const char *arg) {
    if (!arg) return 0;
    if (strcmp(arg, "chg") != 0 && strncmp(arg, "chg ", 4) != 0) return 0;

    opd2515_fastchg_init();
    if (gFc.lock) IOLockLock(gFc.lock);

    const char *sub = (arg[3] == ' ') ? (arg + 4) : "status";
    while (*sub == ' ') sub++;

    if (*sub == '\0' || strcmp(sub, "status") == 0 || strcmp(sub, "probe") == 0) {
        sm8845_usbcon_printf("\r\n[chg] === OPD2515 FastChg Hardware Probe ===\r\n");
        probeWas4783Ro();
        probeSc8547Ro("master_cp", kGpioMasterSda, kGpioMasterScl, kGpioMasterIrq, &gFc.masterId);
        probeSc8547Ro("slave_cp",  kGpioSlaveSda,  kGpioSlaveScl,  kGpioSlaveIrq,  &gFc.slaveId);
        querySoccpSummaryRo();
    } else if (strcmp(sub, "adc") == 0) {
        sm8845_usbcon_printf("\r\n[chg] === SC8547D ADC Read ===\r\n");
        readSc8547AdcSafe("master_cp", kGpioMasterSda, kGpioMasterScl);
        readSc8547AdcSafe("slave_cp",  kGpioSlaveSda,  kGpioSlaveScl);
    } else if (strcmp(sub, "dump") == 0) {
        sm8845_usbcon_printf("\r\n[chg] === SC8547D Full RO Register Dump ===\r\n");
        dumpSc8547RegsRo("master_cp", kGpioMasterSda, kGpioMasterScl, 0x3du);
        dumpSc8547RegsRo("slave_cp",  kGpioSlaveSda,  kGpioSlaveScl,  0x3du);
    } else if (strcmp(sub, "pdo") == 0) {
        sm8845_usbcon_printf("\r\n[chg] === SOCCP USB-PD / PPS PDO Read (0x10004) ===\r\n");
        queryPdoRo();
    } else if (strcmp(sub, "log") == 0) {
        dumpTraceLog();
    } else if (strcmp(sub, "svooc off") == 0) {
        setArmedLevel(0u);
        sm8845_usbcon_printf("\r\n[chg] svooc: OFF (disarmed)\r\n");
    } else if (strcmp(sub, "svooc on") == 0 || strncmp(sub, "svooc on ", 9) == 0) {
        uint32_t lvl = 20u; // Safe default: 2.0A (~20W)
        if (sub[8] == ' ') {
            const char *p = sub + 9;
            const uint32_t v = parseU32(p);
            if (v > 0u) lvl = v;
        }
        setArmedLevel(lvl);
        sm8845_usbcon_printf("\r\n[chg] svooc: ARMED max=%u00mA (will activate only on non-host charger)\r\n",
                             __atomic_load_n(&gFc.armedLevel, __ATOMIC_ACQUIRE));
    } else if (strncmp(sub, "soccp ", 6) == 0) {
        const char *p = sub + 6;
        const uint32_t prop = parseU32(p);
        const int rc = opd2515_battery_soccp_get_ro(prop);
        sm8845_usbcon_printf("\r\n[chg] soccp RO GET prop=%u (0x%x) send_rc=%d\r\n", prop, prop, rc);
    } else if (strncmp(sub, "pd ", 3) == 0) {
        const char *p = sub + 3;
        setFixedPdSafe(parseU32(p));
    } else {
        sm8845_usbcon_printf(
            "\r\n[chg] usage: s6 chg <probe|adc|dump|pdo|log|svooc on [10..61]|svooc off|soccp <prop>|pd <5000|9000|12000>>\r\n");
    }

    if (gFc.lock) IOLockUnlock(gFc.lock);
    return 1;
}
