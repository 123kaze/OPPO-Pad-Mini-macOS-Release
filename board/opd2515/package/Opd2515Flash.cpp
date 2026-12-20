// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): A5.1 PM8550 MVFlash 4-CH Rear Flash / Torch Driver.
//
// Strictly verified (E3) from stock Android OPD2515_16.0.8.310(CN01):
//   - SPMI v8 Bus 0 (core=0x0c400000, map=0x0c403000, own=0x0c42a000, obs=0x0c4c0000, chn=0x0c900000)
//   - PM8550@1 led-controller@ee00: PPID=0x1ee, REV1=0x01, TYPE=0x18, SUBTYPE=0x07 (MVFlash 4-CH)
//   - led-0 (yellow:flash-0 -> camera-flash1): ch0 (0x42) & ch3 (0x45), mask=0x09, 5mA/step torch
//   - Five-layer hardware/software safety guardrails enforced via Opd2515FlashProto.h:
//       1) Hard cap <= 250 mA (below 300 mA DT max), 2) STATUS1/2/3 fault & OTST/THERM derate/refuse,
//       3) Auto-off software watchdog (default 180s, max 600s; 0 wakeups when OFF),
//       4) Forced OFF on display sleep, 5) Lockless emergency OFF on reboot/shutdown/panic.

#include "Opd2515FlashProto.h"
#include "Opd2515HwMon.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "Opd2515Flash.h"
#include <sys/systm.h>
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
}

using namespace opd2515_flash;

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

uint64_t flashNowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

struct FlashState {
    IOLock           *lock;
    bool              inited;
    bool              probed;
    bool              ownerOk;
    bool              wdogRunning;
    int32_t           apid;
    uint32_t          owner;
    FlashIdentity     id;

    IOMemoryMap      *obsMap;
    volatile uint8_t *obsVa;
    IOMemoryMap      *chnMap;
    volatile uint8_t *chnVa;

    bool              active;
    bool              displaySleeping;
    uint32_t          curMa;
    uint32_t          curLevel;
    uint32_t          timeoutSec;
    uint64_t          onSinceMs;
    uint32_t          onCount;
    uint32_t          wdogOffCount;
    uint32_t          sleepOffCount;
    uint32_t          rejectCount;
    uint32_t          lastReject;
};

static FlashState gF = {};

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
    const uint32_t cmd = (static_cast<uint32_t>(reg) << 4) | 0u; // EXT_WRITEL (0), bc=0 (1B)
    mmioWr32(chnVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(chnVa, 0x08u);
        if (st & kStatusDone) {
            return (st & kStatusErrMask) ? -3 : 0;
        }
    }
    return -4;
}

__attribute__((noinline))
bool probeHardwareLocked() {
    if (gF.probed) return gF.obsVa != nullptr && verifyIdentity(gF.id);
    gF.probed = true;
    gF.apid = -1;

    volatile uint8_t *core = nullptr, *cmap = nullptr, *own = nullptr;
    IOMemoryMap *mCore = mapMmio(kSpmiCorePhys,  0x1000u, &core, true);
    IOMemoryMap *mMap  = mapMmio(kSpmiMapPhys,   0x8000u, &cmap, true);
    IOMemoryMap *mOwn  = mapMmio(kSpmiOwnerPhys, 0x8000u, &own,  true);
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
        if (ppid == kFlashPpid) {
            const uint32_t o = mmioRd32(own, apid * 4u);
            const uint32_t ee = o & 7u;
            if (gF.apid < 0 || (ee == 0u && !gF.ownerOk)) {
                gF.apid = static_cast<int32_t>(apid);
                gF.owner = o;
                gF.ownerOk = (ee == 0u);
            }
        }
    }

    OSSafeReleaseNULL(mCore);
    OSSafeReleaseNULL(mMap);
    OSSafeReleaseNULL(mOwn);

    if (gF.apid < 0) return false;
    const uint64_t obsPa = kSpmiObsPhys + static_cast<uint64_t>(gF.apid) * kObsStrideV8;
    gF.obsMap = mapMmio(obsPa, 0x20u, &gF.obsVa, false);
    if (!gF.obsVa) return false;

    if (gF.ownerOk) {
        const uint64_t chnPa = kSpmiChnPhys + static_cast<uint64_t>(gF.apid) * kChnStrideV8;
        gF.chnMap = mapMmio(chnPa, 0x200u, &gF.chnVa, false);
        if (!gF.chnVa) gF.ownerOk = false;
    }

    (void)spmiRead8(gF.obsVa, kRegRev1,         &gF.id.rev1);
    (void)spmiRead8(gF.obsVa, kRegPerphType,    &gF.id.perphType);
    (void)spmiRead8(gF.obsVa, kRegPerphSubtype, &gF.id.perphSubtype);
    return verifyIdentity(gF.id);
}

__attribute__((noinline))
int readHealthLocked(FlashHealth *out) {
    if (!gF.obsVa || !out) return -1;
    out->status1 = 0u; out->status2 = 0u; out->status3 = 0u;
    if (spmiRead8(gF.obsVa, kRegStatus1, &out->status1) != 0) return -2;
    if (spmiRead8(gF.obsVa, kRegStatus2, &out->status2) != 0) return -3;
    if (spmiRead8(gF.obsVa, kRegStatus3, &out->status3) != 0) return -4;
    return 0;
}

__attribute__((noinline))
int hardwareTorchOffLocked(uint8_t *outModEn, uint8_t *outStrobe) {
    if (outModEn) *outModEn = 0xffu;
    if (outStrobe) *outStrobe = 0xffu;
    if (!gF.ownerOk || !gF.chnVa || !gF.obsVa) {
        gF.active = false;
        gF.curMa = 0u;
        gF.curLevel = 0u;
        return -1;
    }
    int rc = 0;
    rc |= spmiWrite8(gF.chnVa, kRegStrobeCtrl, 0x00u);
    rc |= spmiWrite8(gF.chnVa, kRegModuleEn,   0x00u);
    rc |= spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegLedItargetBase + kLed0ChA), 0x00u);
    rc |= spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegLedItargetBase + kLed0ChB), 0x00u);

    uint8_t modEn = 0xffu, strobe = 0xffu;
    (void)spmiRead8(gF.obsVa, kRegModuleEn,   &modEn);
    (void)spmiRead8(gF.obsVa, kRegStrobeCtrl, &strobe);
    if (outModEn) *outModEn = modEn;
    if (outStrobe) *outStrobe = strobe;

    gF.active = false;
    gF.curMa = 0u;
    gF.curLevel = 0u;
    gF.timeoutSec = 0u;
    return (rc == 0 && verifyOffReadback(modEn, strobe)) ? 0 : -5;
}

void watchdogThreadEntry(void *, wait_result_t) {
    while (true) {
        IOLockLock(gF.lock);
        while (!gF.active) {
            IOLockSleep(gF.lock, &gF.active, THREAD_UNINT);
        }
        const uint64_t now = flashNowMs();
        if (isWatchdogExpired(now, gF.onSinceMs, gF.timeoutSec)) {
            uint8_t modEn = 0u, strobe = 0u;
            const int rc = hardwareTorchOffLocked(&modEn, &strobe);
            gF.wdogOffCount++;
            IOLockUnlock(gF.lock);
            sm8845_usbcon_printf("[flash] watchdog auto-OFF rc=%d modEn=0x%02x strobe=0x%02x\r\n",
                                 rc, modEn, strobe);
            continue;
        }
        // Also monitor thermal fault live while torch is ON.
        FlashHealth h = {};
        if (readHealthLocked(&h) == 0 && ((h.status2 & kSt2ThermMask) != 0u || hasLed0Fault(h.status1))) {
            uint8_t modEn = 0u, strobe = 0u;
            (void)hardwareTorchOffLocked(&modEn, &strobe);
            gF.wdogOffCount++;
            IOLockUnlock(gF.lock);
            sm8845_usbcon_printf("[flash] thermal/LED fault auto-OFF st1=0x%02x st2=0x%02x modEn=0x%02x strobe=0x%02x\r\n",
                                 h.status1, h.status2, modEn, strobe);
            continue;
        }
        IOLockUnlock(gF.lock);
        IOSleep(500);
    }
}

void ensureWatchdogStartedLocked() {
    if (gF.wdogRunning) return;
    thread_t t = nullptr;
    if (kernel_thread_start(watchdogThreadEntry, nullptr, &t) == KERN_SUCCESS && t != nullptr) {
        thread_deallocate(t);
        gF.wdogRunning = true;
    }
}

__attribute__((noinline))
int applyTorchLocked(uint32_t reqMa, uint32_t reqTimeoutSec, bool logLine) {
    if (!probeHardwareLocked() && reqMa > 0u) {
        gF.rejectCount++;
        gF.lastReject = kFlashErrNotProbed;
        if (logLine) sm8845_usbcon_printf("[flash] REFUSED: not probed (ppid=0x%03x)\r\n", kFlashPpid);
        return -1;
    }
    if (reqMa == 0u) {
        uint8_t modEn = 0u, strobe = 0u;
        const int rc = hardwareTorchOffLocked(&modEn, &strobe);
        if (logLine) {
            sm8845_usbcon_printf("[flash] torch OFF rc=%d modEn=0x%02x strobe=0x%02x\r\n",
                                 rc, modEn, strobe);
        }
        return rc;
    }

    FlashHealth h = {};
    if (readHealthLocked(&h) != 0) {
        gF.rejectCount++;
        gF.lastReject = kFlashErrNotProbed;
        if (logLine) sm8845_usbcon_printf("[flash] REFUSED: health read failed\r\n");
        return -2;
    }

    const TorchPlan plan = buildTorchPlan(reqMa, reqTimeoutSec, gF.displaySleeping, gF.ownerOk, gF.id, h);
    if (!plan.enable || plan.reason != kFlashOk) {
        gF.rejectCount++;
        gF.lastReject = plan.reason;
        if (logLine) {
            sm8845_usbcon_printf("[flash] REFUSED reason=%u st1=0x%02x st2=0x%02x st3=0x%02x sleep=%u own=%u\r\n",
                                 plan.reason, h.status1, h.status2, h.status3,
                                 gF.displaySleeping ? 1u : 0u, gF.ownerOk ? 1u : 0u);
        }
        return -3;
    }

    // Exact stock sequence (leds-qcom-flash.ko qcom_flash_led_brightness_set + live 0-01 diff):
    // 1. Set ITARGET on ch0 (0x42) & ch3 (0x45)
    // 2. Ensure IRES (0x49) bits [3,0] = 1 (5mA/step)
    // 3. Clear LED_TIMER on ch0 (0x3e) & ch3 (0x41)
    // 4. Enable MODULE_EN (0x46 = 0x80)
    // 5. Ensure STROBE_SEL = 0x01 (SW) on ch0 (0x4a) & ch3 (0x4d)
    // 6. Enable STROBE_CTRL (0x4e = 0x09)
    uint8_t ires = 0x0fu;
    (void)spmiRead8(gF.obsVa, kRegLedIres, &ires);
    ires |= plan.iresOrMask;

    int rc = 0;
    rc |= spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegLedItargetBase + kLed0ChA), plan.itargetCode);
    rc |= spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegLedItargetBase + kLed0ChB), plan.itargetCode);
    rc |= spmiWrite8(gF.chnVa, kRegLedIres, ires);
    rc |= spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegLedTimerBase + kLed0ChA), 0x00u);
    rc |= spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegLedTimerBase + kLed0ChB), 0x00u);
    rc |= spmiWrite8(gF.chnVa, kRegModuleEn, plan.moduleEnVal);
    rc |= spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegStrobeSelBase + kLed0ChA), plan.strobeSelVal);
    rc |= spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegStrobeSelBase + kLed0ChB), plan.strobeSelVal);
    rc |= spmiWrite8(gF.chnVa, kRegStrobeCtrl, plan.strobeCtrlVal);

    uint8_t modEn = 0u, strobe = 0u;
    (void)spmiRead8(gF.obsVa, kRegModuleEn,   &modEn);
    (void)spmiRead8(gF.obsVa, kRegStrobeCtrl, &strobe);

    if (rc != 0) {
        (void)hardwareTorchOffLocked(nullptr, nullptr);
        if (logLine) sm8845_usbcon_printf("[flash] torch write error rc=%d -> forced OFF\r\n", rc);
        return -4;
    }

    gF.active     = true;
    gF.curMa      = plan.clampedMa;
    gF.curLevel   = maToNearestLevel(plan.clampedMa);
    gF.timeoutSec = plan.clampedTimeoutSec;
    gF.onSinceMs  = flashNowMs();
    gF.onCount++;
    ensureWatchdogStartedLocked();
    IOLockWakeup(gF.lock, &gF.active, false);

    if (logLine) {
        sm8845_usbcon_printf("[flash] torch ON ma=%u(lvl=%u code=0x%02x) wdog=%us modEn=0x%02x strobe=0x%02x\r\n",
                             gF.curMa, gF.curLevel, plan.itargetCode, gF.timeoutSec, modEn, strobe);
    }
    return 0;
}

__attribute__((noinline))
void dumpRegsLocked() {
    if (!probeHardwareLocked() && !gF.obsVa) {
        sm8845_usbcon_printf("[flash] regs: unavailable (apid=%d)\r\n", gF.apid);
        return;
    }
    uint8_t r00 = 0, r04 = 0, r05 = 0, r06 = 0, r07 = 0, r09 = 0, r0a = 0;
    uint8_t r42 = 0, r45 = 0, r46 = 0, r49 = 0, r4a = 0, r4d = 0, r4e = 0, red = 0;
    (void)spmiRead8(gF.obsVa, 0x00u, &r00);
    (void)spmiRead8(gF.obsVa, 0x04u, &r04);
    (void)spmiRead8(gF.obsVa, 0x05u, &r05);
    (void)spmiRead8(gF.obsVa, 0x06u, &r06);
    (void)spmiRead8(gF.obsVa, 0x07u, &r07);
    (void)spmiRead8(gF.obsVa, 0x09u, &r09);
    (void)spmiRead8(gF.obsVa, 0x0au, &r0a);
    (void)spmiRead8(gF.obsVa, 0x42u, &r42);
    (void)spmiRead8(gF.obsVa, 0x45u, &r45);
    (void)spmiRead8(gF.obsVa, 0x46u, &r46);
    (void)spmiRead8(gF.obsVa, 0x49u, &r49);
    (void)spmiRead8(gF.obsVa, 0x4au, &r4a);
    (void)spmiRead8(gF.obsVa, 0x4du, &r4d);
    (void)spmiRead8(gF.obsVa, 0x4eu, &r4e);
    (void)spmiRead8(gF.obsVa, 0xedu, &red);
    sm8845_usbcon_printf(
        "[flash] regs: 00=0x%02x 04=0x%02x 05=0x%02x st(06/07/09/0a)=%02x/%02x/%02x/%02x "
        "42=0x%02x 45=0x%02x 46=0x%02x 49=0x%02x 4a/4d=%02x/%02x 4e=0x%02x ed=0x%02x\r\n",
        r00, r04, r05, r06, r07, r09, r0a, r42, r45, r46, r49, r4a, r4d, r4e, red);
}

static uint32_t parseU32(const char *s, const char **endOut) {
    uint32_t v = 0u;
    while (*s == ' ') ++s;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + static_cast<uint32_t>(*s - '0');
        ++s;
    }
    if (endOut) *endOut = s;
    return v;
}

__attribute__((noinline))
int cmdFlash(const char *line) {
    if (!line || strncmp(line, "flash", 5) != 0) return 0;
    if (line[5] != '\0' && line[5] != ' ') return 0;

    const char *arg = line + 5;
    while (*arg == ' ') ++arg;

    IOLockLock(gF.lock);
    if (*arg == '\0' || strcmp(arg, "status") == 0) {
        const bool ok = probeHardwareLocked();
        uint64_t remSec = 0ULL;
        if (gF.active) {
            const uint64_t el = (flashNowMs() - gF.onSinceMs) / 1000ULL;
            remSec = (el < gF.timeoutSec) ? (gF.timeoutSec - el) : 0ULL;
        }
        sm8845_usbcon_printf(
            "[flash] probed=%u ppid=0x%03x apid=%d own=0x%x(wr=%u) rev=0x%02x type=0x%02x sub=0x%02x "
            "active=%u ma=%u lvl=%u rem=%llus on=%u wdogOff=%u sleepOff=%u rej=%u(last=%u)\r\n",
            ok ? 1u : 0u, kFlashPpid, gF.apid, gF.owner, gF.ownerOk ? 1u : 0u,
            gF.id.rev1, gF.id.perphType, gF.id.perphSubtype,
            gF.active ? 1u : 0u, gF.curMa, gF.curLevel, (unsigned long long)remSec,
            gF.onCount, gF.wdogOffCount, gF.sleepOffCount, gF.rejectCount, gF.lastReject);
    } else if (strcmp(arg, "regs") == 0) {
        dumpRegsLocked();
    } else if (strncmp(arg, "torch off", 9) == 0 || strcmp(arg, "off") == 0) {
        (void)applyTorchLocked(0u, 0u, true);
    } else if (strncmp(arg, "torch on", 8) == 0) {
        const char *p = arg + 8;
        while (*p == ' ') ++p;
        uint32_t ma = 100u;
        uint32_t sec = kTorchDefaultSec;
        if (*p >= '0' && *p <= '9') {
            ma = parseU32(p, &p);
            while (*p == ' ') ++p;
            if (*p >= '0' && *p <= '9') sec = parseU32(p, &p);
        }
        (void)applyTorchLocked(ma, sec, true);
    } else if (strncmp(arg, "level", 5) == 0) {
        const char *p = arg + 5;
        const uint32_t lvl = parseU32(p, nullptr);
        (void)applyTorchLocked(levelToMa(lvl), kTorchDefaultSec, true);
    } else {
        sm8845_usbcon_printf(
            "[flash] usage: flash status | flash regs | flash torch on [mA] [sec] | flash torch off | flash level <0..4>\r\n");
    }
    IOLockUnlock(gF.lock);
    return 1;
}

void sampleFlashHwMon(void *, Opd2515SubsysEntryV1 *out) {
    if (!out) return;
    IOLockLock(gF.lock);
    const bool ok = probeHardwareLocked();
    out->health = !ok ? OPD_SUBSYS_HEALTH_OFF : OPD_SUBSYS_HEALTH_OK;
    char vbuf[20];
    snprintf(vbuf, sizeof(vbuf), "%u", gF.curMa);
    opd_subsys_add_kv(out, "torch_ma", vbuf, "mA");
    snprintf(vbuf, sizeof(vbuf), "%u", gF.curLevel);
    opd_subsys_add_kv(out, "level", vbuf, "");
    snprintf(out->summary, sizeof(out->summary),
             "PM8550 0x1ee %s ma=%u lvl=%u on=%u",
             gF.active ? "ON" : "OFF", gF.curMa, gF.curLevel, gF.onCount);
    IOLockUnlock(gF.lock);
}

} // namespace

extern "C" void opd2515_flash_init(void) {
    if (gF.inited) return;
    gF.inited = true;
    gF.lock = IOLockAlloc();
    if (!gF.lock) return;

    IOLockLock(gF.lock);
    const bool ok = probeHardwareLocked();
    // Read-only startup check: NEVER turn torch on at boot; only report identity.
    IOLockUnlock(gF.lock);

    sm8845_usbcon_register_cmd(cmdFlash);
    sm8845_usbcon_register_reset_hook(opd2515_flash_emergency_off);

    static const Opd2515HwMonProvider kProv = {
        "flash", "PM8550 后置闪光灯/手电筒", OPD_SUBSYS_CAT_BUS, -1, nullptr, sampleFlashHwMon
    };
    (void)opd2515_hwmon_register(&kProv);

    sm8845_usbcon_printf("[flash] init: probed=%u ppid=0x%03x apid=%d own=0x%x(wr=%u) type=0x%02x sub=0x%02x (default OFF)\r\n",
                         ok ? 1u : 0u, kFlashPpid, gF.apid, gF.owner, gF.ownerOk ? 1u : 0u,
                         gF.id.perphType, gF.id.perphSubtype);
}

extern "C" int opd2515_flash_set_torch_level(uint32_t level) {
    if (!gF.lock) return -1;
    IOLockLock(gF.lock);
    const int rc = applyTorchLocked(levelToMa(level), kTorchDefaultSec, true);
    IOLockUnlock(gF.lock);
    return rc;
}

extern "C" int opd2515_flash_set_torch_ma(uint32_t ma, uint32_t timeout_sec) {
    if (!gF.lock) return -1;
    IOLockLock(gF.lock);
    const int rc = applyTorchLocked(ma, timeout_sec, true);
    IOLockUnlock(gF.lock);
    return rc;
}

extern "C" uint32_t opd2515_flash_get_torch_level(void) {
    return gF.curLevel;
}

extern "C" uint32_t opd2515_flash_get_torch_ma(void) {
    return gF.curMa;
}

extern "C" void opd2515_flash_format_status(char *buf, uint32_t buf_len) {
    if (!buf || buf_len == 0u) return;
    if (!gF.lock) {
        snprintf(buf, buf_len, "probed=0");
        return;
    }
    IOLockLock(gF.lock);
    const bool ok = probeHardwareLocked();
    snprintf(buf, buf_len,
             "probed=%u apid=%d wr=%u active=%u ma=%u lvl=%u on=%u wdogOff=%u sleepOff=%u rej=%u",
             ok ? 1u : 0u, gF.apid, gF.ownerOk ? 1u : 0u,
             gF.active ? 1u : 0u, gF.curMa, gF.curLevel,
             gF.onCount, gF.wdogOffCount, gF.sleepOffCount, gF.rejectCount);
    IOLockUnlock(gF.lock);
}

extern "C" void opd2515_flash_set_screen_off(int off) {
    if (!gF.lock) return;
    IOLockLock(gF.lock);
    gF.displaySleeping = (off != 0);
    if (off != 0 && gF.active) {
        uint8_t modEn = 0u, strobe = 0u;
        (void)hardwareTorchOffLocked(&modEn, &strobe);
        gF.sleepOffCount++;
        IOLockUnlock(gF.lock);
        sm8845_usbcon_printf("[flash] display sleep forced OFF modEn=0x%02x strobe=0x%02x\r\n",
                             modEn, strobe);
        return;
    }
    IOLockUnlock(gF.lock);
}

// Lockless emergency shutoff for reboot/shutdown/panic hooks.
extern "C" void opd2515_flash_emergency_off(void) {
    if (!gF.ownerOk || !gF.chnVa) return;
    (void)spmiWrite8(gF.chnVa, kRegStrobeCtrl, 0x00u);
    (void)spmiWrite8(gF.chnVa, kRegModuleEn,   0x00u);
    (void)spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegLedItargetBase + kLed0ChA), 0x00u);
    (void)spmiWrite8(gF.chnVa, static_cast<uint8_t>(kRegLedItargetBase + kLed0ChB), 0x00u);
    gF.active = false;
    gF.curMa = 0u;
    gF.curLevel = 0u;
}
