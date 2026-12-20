// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): A7 Native PMK8550 Hardware RTC Driver.
//
// Hardware facts strictly verified from capture/live.dts & Boot #144 live RO probe:
//   - Controller: qcom,canoe-spmi-pmic-arb v8.0 (VER=0x80000001)
//       core=0x0c400000, chnl_map=0x0c403000, chnl_owner=0x0c42a000,
//       obsrvr=0x0c4c0000 (stride 0x20, EE=0), chnls=0x0c900000 (stride 0x200, EE=0)
//   - PMK8550 rtc@6100 (PPID 0x061): APID 91, own=0x4 (read-only via Observer)
//       * reg 0x46 (RTC_RW_CTRL): bit 7 = 0x80 (RTC_EN, running)
//       * reg 0x48..0x4b (RTC_READ_DATA): 32-bit LE hardware seconds counter
//   - PMK8550 sdam@7100 (PPID 0x071): APID 583, own=0x0 (EE=0 APPS writable)
//       * reg 0xbc..0xbf: 4-byte LE wall-clock offset cell (unix_sec - rtc_sec)
//       * Guarded by Opd2515AuxProto.h rtcClassifyCell/rtcComputeNewCell so
//         unrecognized non-zero cells are NEVER overwritten.
//
// Registers via C++ static constructor with ArmDTPlatform's armdt_platform_clock_register()
// BEFORE IOKitInitializeTime() calls getGMTTimeOfDay(), and lazily maps SPMI MMIO on first use.

#include "Opd2515AuxProto.h"
#include "Opd2515PowerProto.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

using namespace opd2515_aux;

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

// Gunyah EL2 ISV=1 compliant non-writeback 32-bit MMIO primitives.
__attribute__((noinline))
uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
    uint32_t val = 0;
    volatile uint8_t *addr = base + off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(val) : "r"(addr) : "memory");
    return val;
}

__attribute__((noinline))
void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
    volatile uint8_t *addr = base + off;
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(val), "r"(addr) : "memory");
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

struct RtcState {
    volatile uint32_t lock;
    bool              probed;
    bool              sdamWrOk;
    int32_t           rtcApid;
    int32_t           sdamApid;
    uint32_t          rtcOwner;
    uint32_t          sdamOwner;

    IOMemoryMap      *rtcObsMap;
    volatile uint8_t *rtcObsVa;
    IOMemoryMap      *sdamObsMap;
    volatile uint8_t *sdamObsVa;
    IOMemoryMap      *sdamChnMap;
    volatile uint8_t *sdamChnVa;

    uint32_t          readOk;
    uint32_t          readMiss;
    uint32_t          setOk;
    uint32_t          setRefused;
    uint32_t          lastRtcSec;
    uint32_t          lastCell;
    uint64_t          lastWallSec;
};

static RtcState gRtc = {
    0u, false, false, -1, -1, 0u, 0u,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    0u, 0u, 0u, 0u, 0u, 0u, 0ULL
};

static inline void rtcLock() {
    while (__atomic_exchange_n(&gRtc.lock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static inline void rtcUnlock() {
    __atomic_store_n(&gRtc.lock, 0u, __ATOMIC_RELEASE);
}

__attribute__((noinline))
bool ensureProbedLocked() {
    if (gRtc.probed) return gRtc.rtcObsVa != nullptr && gRtc.sdamObsVa != nullptr;
    gRtc.probed = true;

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
        const uint32_t o = mmioRd32(own, apid * 4u);
        const uint32_t ee = o & 7u;
        if (ppid == kRtcPpid) {
            if (gRtc.rtcApid < 0) {
                gRtc.rtcApid = static_cast<int32_t>(apid);
                gRtc.rtcOwner = o;
            }
        } else if (ppid == kSdamPpid) {
            if (gRtc.sdamApid < 0 || (ee == 0u && !gRtc.sdamWrOk)) {
                gRtc.sdamApid = static_cast<int32_t>(apid);
                gRtc.sdamOwner = o;
                gRtc.sdamWrOk = (ee == 0u);
            }
        }
    }

    OSSafeReleaseNULL(mCore);
    OSSafeReleaseNULL(mMap);
    OSSafeReleaseNULL(mOwn);

    if (gRtc.rtcApid >= 0) {
        const uint64_t pa = kSpmiObsPhys + static_cast<uint64_t>(gRtc.rtcApid) * kObsStrideV8;
        gRtc.rtcObsMap = mapMmio(pa, 0x20u, &gRtc.rtcObsVa, false);
    }
    if (gRtc.sdamApid >= 0) {
        const uint64_t obsPa = kSpmiObsPhys + static_cast<uint64_t>(gRtc.sdamApid) * kObsStrideV8;
        gRtc.sdamObsMap = mapMmio(obsPa, 0x20u, &gRtc.sdamObsVa, false);
        if (gRtc.sdamWrOk) {
            const uint64_t chnPa = kSpmiChnPhys + static_cast<uint64_t>(gRtc.sdamApid) * kChnStrideV8;
            gRtc.sdamChnMap = mapMmio(chnPa, 0x200u, &gRtc.sdamChnVa, false);
            if (!gRtc.sdamChnVa) gRtc.sdamWrOk = false;
        }
    }
    return gRtc.rtcObsVa != nullptr && gRtc.sdamObsVa != nullptr;
}

__attribute__((noinline))
int obsRead(volatile uint8_t *obsVa, uint8_t regAddr, uint8_t byteCount, uint32_t *outVal) {
    if (!obsVa || !outVal || byteCount == 0u || byteCount > 4u) return -1;
    const uint32_t cmd = (kOpExtReadl << 27) | (static_cast<uint32_t>(regAddr) << 4) | (byteCount - 1u);
    mmioWr32(obsVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(obsVa, 0x08u);
        if (st & kStatusDone) {
            if (st & kStatusErrMask) return -3;
            *outVal = mmioRd32(obsVa, 0x18u);
            return 0;
        }
    }
    return -4;
}

// Strictly whitelisted 4-byte LE write to sdam@7100 offset 0xbc..0xbf only.
__attribute__((noinline))
int sdamWriteRtcCellLocked(uint32_t cellVal) {
    if (!gRtc.sdamWrOk || !gRtc.sdamChnVa) return -1;
    mmioWr32(gRtc.sdamChnVa, 0x10u, cellVal); // WDATA0
    const uint32_t cmd = (static_cast<uint32_t>(kSdamRtcOffCell) << 4) | 3u; // EXT_WRITEL (0), bc=3 (4B)
    mmioWr32(gRtc.sdamChnVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(gRtc.sdamChnVa, 0x08u);
        if (st & kStatusDone) {
            if (st != kStatusDone) return -3;
            return 0;
        }
    }
    return -4;
}

__attribute__((noinline))
int readRtcSecStableLocked(uint32_t *outSec, uint8_t *outCtrl) {
    uint32_t ctrl32 = 0u;
    int rc = obsRead(gRtc.rtcObsVa, kRtcRegCtrl, 1u, &ctrl32);
    if (rc != 0) return rc;
    const uint8_t ctrl = static_cast<uint8_t>(ctrl32 & 0xffu);
    if (outCtrl) *outCtrl = ctrl;
    if ((ctrl & kRtcCtrlEnable) == 0u) return -5;

    uint32_t s0 = 0u, s1 = 0u;
    for (unsigned tries = 0u; tries < 4u; ++tries) {
        rc = obsRead(gRtc.rtcObsVa, kRtcRegReadData, 4u, &s0);
        if (rc != 0) return rc;
        rc = obsRead(gRtc.rtcObsVa, kRtcRegReadData, 4u, &s1);
        if (rc != 0) return rc;
        if (rtcDualReadStable(s0, s1)) {
            *outSec = s1;
            return 0;
        }
    }
    return -6;
}

int rtcClockRead(uint64_t *seconds) {
    if (!seconds) return -1;
    rtcLock();
    if (!ensureProbedLocked()) {
        gRtc.readMiss++;
        rtcUnlock();
        return -1;
    }
    uint32_t rtcSec = 0u, cell = 0u;
    int rc1 = readRtcSecStableLocked(&rtcSec, nullptr);
    int rc2 = obsRead(gRtc.sdamObsVa, kSdamRtcOffCell, 4u, &cell);
    if (rc1 == 0 && rc2 == 0) {
        gRtc.lastRtcSec = rtcSec;
        gRtc.lastCell = cell;
        uint64_t wall = 0ULL;
        if (rtcComputeWallSeconds(rtcSec, cell, &wall)) {
            gRtc.lastWallSec = wall;
            gRtc.readOk++;
            *seconds = wall;
            rtcUnlock();
            return 0;
        }
    }
    gRtc.readMiss++;
    rtcUnlock();
    return -1;
}

int rtcSyncInternal(uint64_t targetUnix, uint32_t *outNewCell, uint32_t *outReadback) {
    rtcLock();
    if (!ensureProbedLocked() || !gRtc.sdamWrOk) {
        gRtc.setRefused++;
        rtcUnlock();
        return -1;
    }
    uint32_t rtcSec = 0u, existingCell = 0u;
    if (readRtcSecStableLocked(&rtcSec, nullptr) != 0 ||
        obsRead(gRtc.sdamObsVa, kSdamRtcOffCell, 4u, &existingCell) != 0) {
        gRtc.setRefused++;
        rtcUnlock();
        return -2;
    }
    uint32_t newCell = 0u;
    if (!rtcComputeNewCell(rtcSec, targetUnix, existingCell, &newCell)) {
        gRtc.setRefused++;
        rtcUnlock();
        return -3;
    }
    // Skip redundant flash/SDAM write when drift <= 1s
    if (existingCell != 0u) {
        const uint32_t delta = (newCell >= existingCell) ? (newCell - existingCell) : (existingCell - newCell);
        if (delta <= 1u) {
            gRtc.lastRtcSec = rtcSec;
            gRtc.lastCell = existingCell;
            gRtc.lastWallSec = static_cast<uint64_t>(rtcSec) + existingCell;
            if (outNewCell) *outNewCell = existingCell;
            if (outReadback) *outReadback = existingCell;
            rtcUnlock();
            return 0;
        }
    }
    int wrc = sdamWriteRtcCellLocked(newCell);
    uint32_t rb = 0u;
    int rrc = (wrc == 0) ? obsRead(gRtc.sdamObsVa, kSdamRtcOffCell, 4u, &rb) : -1;
    if (wrc == 0 && rrc == 0 && rb == newCell) {
        gRtc.setOk++;
        gRtc.lastRtcSec = rtcSec;
        gRtc.lastCell = rb;
        gRtc.lastWallSec = static_cast<uint64_t>(rtcSec) + rb;
        if (outNewCell) *outNewCell = newCell;
        if (outReadback) *outReadback = rb;
        rtcUnlock();
        return 0;
    }
    gRtc.setRefused++;
    rtcUnlock();
    return -4;
}

void rtcClockSet(uint64_t seconds) {
    (void)rtcSyncInternal(seconds, nullptr, nullptr);
}

// Register with ArmDTPlatform BEFORE IOKitInitializeTime() invokes getGMTTimeOfDay().
struct Opd2515RtcBootstrap {
    Opd2515RtcBootstrap() {
        armdt_platform_clock_register(rtcClockRead, rtcClockSet);
    }
};

__attribute__((used))
static Opd2515RtcBootstrap gRtcBootstrap;

} // namespace

extern "C" void opd2515_rtc_dump(void) {
    rtcLock();
    const bool ok = ensureProbedLocked();
    uint8_t ctrl = 0u;
    uint32_t rtcSec = 0u, cell = 0u;
    int rcRtc = ok ? readRtcSecStableLocked(&rtcSec, &ctrl) : -1;
    int rcCell = ok ? obsRead(gRtc.sdamObsVa, kSdamRtcOffCell, 4u, &cell) : -1;
    uint64_t wall = 0ULL;
    const bool wallOk = (rcRtc == 0 && rcCell == 0 && rtcComputeWallSeconds(rtcSec, cell, &wall));
    const RtcCellState st = (rcRtc == 0 && rcCell == 0) ? rtcClassifyCell(cell, rtcSec) : kRtcCellForeign;
    const int32_t rtcApid = gRtc.rtcApid;
    const int32_t sdamApid = gRtc.sdamApid;
    const uint32_t sdamOwn = gRtc.sdamOwner;
    const uint32_t wrOk = gRtc.sdamWrOk ? 1u : 0u;
    const uint32_t rOk = gRtc.readOk, rMiss = gRtc.readMiss, sOk = gRtc.setOk, sRef = gRtc.setRefused;
    rtcUnlock();

    static const char *const kStNames[] = { "empty", "valid", "foreign" };
    sm8845_usbcon_printf(
        "\r\n[rtc] pmk8550 rtc(0x061)=APID%d ctrl=0x%02x sec=%u(rc=%d) | sdam(0x071)=APID%d own=0x%x wr=%u cell@bc=0x%08x(%s,rc=%d)\r\n"
        "[rtc] wall=%llu(%s) stats: read(ok=%u miss=%u) set(ok=%u ref=%u)\r\n",
        rtcApid, ctrl, rtcSec, rcRtc,
        sdamApid, sdamOwn, wrOk, cell, kStNames[st <= kRtcCellForeign ? st : 2], rcCell,
        (unsigned long long)wall, wallOk ? "VALID" : "UNSET",
        rOk, rMiss, sOk, sRef);
}

extern "C" void opd2515_rtc_get_hwmon(uint8_t *outValid, uint64_t *outWallSec,
                                      uint32_t *outReadOk, uint32_t *outReadMiss) {
    // Pure memory cache read (never performs SPMI I/O in hot sysctl path).
    const uint64_t wall = gRtc.lastWallSec;
    const uint32_t rOk = gRtc.readOk;
    if (outValid) *outValid = (wall > 1700000000ULL && (rOk > 0u || gRtc.setOk > 0u)) ? 1u : 0u;
    if (outWallSec) *outWallSec = wall;
    if (outReadOk) *outReadOk = rOk;
    if (outReadMiss) *outReadMiss = gRtc.readMiss;
}

extern "C" int opd2515_rtc_sync(uint64_t unixSec) {
    uint32_t nw = 0u, rb = 0u;
    int rc = rtcSyncInternal(unixSec, &nw, &rb);
    sm8845_usbcon_printf("\r\n[rtc] sync unix=%llu -> rc=%d cell=0x%08x rb=0x%08x\r\n",
                         (unsigned long long)unixSec, rc, nw, rb);
    return rc;
}

// ============================================================================
// Serialized, strictly whitelisted PMK8550 sdam@7100 accessors for Boot Guard
// (offset 0xb8..0xbb, sharing rtcLock() so APID 583 never races with RTC 0xbc).
// ============================================================================
extern "C" int opd2515_sdam71_read_u32(uint8_t off, uint32_t *outVal,
                                       uint8_t *outSizeByte, uint8_t *outWrOk) {
    if (!outVal || (off != 0xb8u && off != kSdamRtcOffCell)) return -1;
    rtcLock();
    const bool ok = ensureProbedLocked();
    if (outWrOk) *outWrOk = (ok && gRtc.sdamWrOk) ? 1u : 0u;
    if (!ok || !gRtc.sdamObsVa) {
        rtcUnlock();
        return -2;
    }
    uint32_t szWord = 0u;
    int rcSz = obsRead(gRtc.sdamObsVa, 0x44u, 1u, &szWord);
    if (outSizeByte) *outSizeByte = (rcSz == 0) ? static_cast<uint8_t>(szWord & 0xffu) : 0u;
    uint32_t val = 0u;
    int rc = obsRead(gRtc.sdamObsVa, off, 4u, &val);
    rtcUnlock();
    if (rc != 0) return rc;
    *outVal = val;
    return 0;
}

extern "C" int opd2515_sdam71_write_u32_bg(uint32_t newVal, uint32_t *outReadback) {
    rtcLock();
    if (!ensureProbedLocked() || !gRtc.sdamWrOk || !gRtc.sdamObsVa || !gRtc.sdamChnVa) {
        rtcUnlock();
        return -1;
    }
    uint32_t szWord = 0u;
    if (obsRead(gRtc.sdamObsVa, 0x44u, 1u, &szWord) != 0 || (szWord & 0xffu) != 0x04u) {
        rtcUnlock();
        return -2;
    }
    mmioWr32(gRtc.sdamChnVa, 0x10u, newVal); // WDATA0
    const uint32_t cmd = (0xb8u << 4) | 3u;  // EXT_WRITEL (0), offset 0xb8, bc=3 (4B)
    mmioWr32(gRtc.sdamChnVa, 0x00u, cmd);
    int wrc = -4;
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(gRtc.sdamChnVa, 0x08u);
        if (st & kStatusDone) {
            wrc = (st == kStatusDone) ? 0 : -3;
            break;
        }
    }
    uint32_t rb = 0u;
    int rrc = (wrc == 0) ? obsRead(gRtc.sdamObsVa, 0xb8u, 4u, &rb) : -1;
    rtcUnlock();
    if (outReadback) *outReadback = rb;
    if (wrc != 0 || rrc != 0 || rb != newVal) return -5;
    return 0;
}

// ============================================================================
// Wave 3A (T3.1) Pure Read-Only SPMI v8 Board NTC & PMIC Temp-Alarm Probe
// Strictly maps ONLY hardware-RO obsrvr@0x0c4c0000 (NEVER chnls@0x0c900000).
// ============================================================================
namespace {
static uint8_t sNtcSdamBuf[256];
}

__attribute__((noinline))
static void dumpOneAdcSdamRoLocked(volatile uint8_t *cmap, volatile uint8_t *own,
                                   uint32_t maxApids, bool v8,
                                   const char *label, uint16_t targetPpid) {
    if (!opd2515_power::isAllowedThermalNtcPpid(targetPpid)) return;
    int32_t foundApid = -1;
    uint32_t foundOwn = 0u;
    for (uint32_t apid = 0u; apid < maxApids; ++apid) {
        const uint32_t m = mmioRd32(cmap, apid * 4u);
        if (m == 0u || m == 0xffffffffu) continue;
        const uint32_t ppid = v8 ? (m & 0xfffu) : ((m >> 8) & 0xfffu);
        if (ppid != targetPpid) continue;
        const uint32_t o = mmioRd32(own, apid * 4u);
        if (foundApid < 0 || ((o & 7u) == 0u && (foundOwn & 7u) != 0u)) {
            foundApid = static_cast<int32_t>(apid);
            foundOwn = o;
        }
    }
    if (foundApid < 0) {
        sm8845_usbcon_printf("[ntc-ro] %s (ppid=0x%03x): NOT FOUND in chnl_map\r\n", label, targetPpid);
        return;
    }

    const uint64_t obsPa = kSpmiObsPhys + static_cast<uint64_t>(foundApid) * kObsStrideV8;
    volatile uint8_t *obsVa = nullptr;
    IOMemoryMap *mObs = mapMmio(obsPa, 0x20u, &obsVa, false);
    if (!mObs || !obsVa) {
        OSSafeReleaseNULL(mObs);
        sm8845_usbcon_printf("[ntc-ro] %s (ppid=0x%03x APID=%d own=0x%x ee=%u): obs map FAIL\r\n",
                             label, targetPpid, foundApid, foundOwn, foundOwn & 7u);
        return;
    }

    memset(sNtcSdamBuf, 0, sizeof(sNtcSdamBuf));
    uint32_t rdErrs = 0u;
    for (uint32_t off = 0u; off < 256u; off += 4u) {
        uint32_t word = 0u;
        if (obsRead(obsVa, static_cast<uint8_t>(off), 4u, &word) != 0) {
            ++rdErrs;
            continue;
        }
        sNtcSdamBuf[off + 0u] = static_cast<uint8_t>(word & 0xffu);
        sNtcSdamBuf[off + 1u] = static_cast<uint8_t>((word >> 8) & 0xffu);
        sNtcSdamBuf[off + 2u] = static_cast<uint8_t>((word >> 16) & 0xffu);
        sNtcSdamBuf[off + 3u] = static_cast<uint8_t>((word >> 24) & 0xffu);
    }
    OSSafeReleaseNULL(mObs);

    opd2515_power::Adc5Gen3SdamSnapshot snap = {};
    opd2515_power::decodeAdc5Gen3SdamRo(sNtcSdamBuf, snap);
    sm8845_usbcon_printf(
        "[ntc-ro] %s ppid=0x%03x APID=%d own=0x%02x(ee=%u) rdErr=%u type=0x%02x/%02x size=%uB nz=%u\r\n"
        "[ntc-ro]   hs=0x%02x st1=0x%02x sid=0x%02x ch=0x%02x tmr=0x%02x dig=0x%02x avg=0x%02x sel=0x%02x dly=0x%02x req=0x%02x\r\n"
        "[ntc-ro]   chData[0..7]=0x%04x 0x%04x 0x%04x 0x%04x 0x%04x 0x%04x 0x%04x 0x%04x\r\n",
        label, targetPpid, foundApid, foundOwn, foundOwn & 7u, rdErrs,
        snap.perphType, snap.perphSubtype, snap.sdamSizeBytes, snap.nonZeroPayloadBytes,
        snap.hs, snap.status1, snap.sid, snap.perphCh, snap.timerSel,
        snap.digParam, snap.fastAvg, snap.chSel, snap.delayCtl, snap.convReq,
        snap.chData[0], snap.chData[1], snap.chData[2], snap.chData[3],
        snap.chData[4], snap.chData[5], snap.chData[6], snap.chData[7]);

    // Dump non-zero 16-byte payload rows (0x40..0xff) for offline verification
    for (uint32_t row = 0x40u; row < 0x100u; row += 16u) {
        bool any = false;
        for (uint32_t j = 0u; j < 16u; ++j) {
            if (sNtcSdamBuf[row + j] != 0u) { any = true; break; }
        }
        if (!any) continue;
        sm8845_usbcon_printf(
            "[ntc-ro]   @0x%02x: %02x %02x %02x %02x %02x %02x %02x %02x  %02x %02x %02x %02x %02x %02x %02x %02x\r\n",
            row,
            sNtcSdamBuf[row + 0],  sNtcSdamBuf[row + 1],  sNtcSdamBuf[row + 2],  sNtcSdamBuf[row + 3],
            sNtcSdamBuf[row + 4],  sNtcSdamBuf[row + 5],  sNtcSdamBuf[row + 6],  sNtcSdamBuf[row + 7],
            sNtcSdamBuf[row + 8],  sNtcSdamBuf[row + 9],  sNtcSdamBuf[row + 10], sNtcSdamBuf[row + 11],
            sNtcSdamBuf[row + 12], sNtcSdamBuf[row + 13], sNtcSdamBuf[row + 14], sNtcSdamBuf[row + 15]);
    }
}

__attribute__((noinline))
static void dumpPmicTempAlarmRoLocked(volatile uint8_t *cmap, volatile uint8_t *own,
                                      uint32_t maxApids, bool v8,
                                      const char *label, uint16_t targetPpid) {
    if (!opd2515_power::isAllowedThermalNtcPpid(targetPpid)) return;
    int32_t foundApid = -1;
    uint32_t foundOwn = 0u;
    for (uint32_t apid = 0u; apid < maxApids; ++apid) {
        const uint32_t m = mmioRd32(cmap, apid * 4u);
        if (m == 0u || m == 0xffffffffu) continue;
        const uint32_t ppid = v8 ? (m & 0xfffu) : ((m >> 8) & 0xfffu);
        if (ppid == targetPpid) {
            foundApid = static_cast<int32_t>(apid);
            foundOwn = mmioRd32(own, apid * 4u);
            break;
        }
    }
    if (foundApid < 0) return;

    const uint64_t obsPa = kSpmiObsPhys + static_cast<uint64_t>(foundApid) * kObsStrideV8;
    volatile uint8_t *obsVa = nullptr;
    IOMemoryMap *mObs = mapMmio(obsPa, 0x20u, &obsVa, false);
    if (!mObs || !obsVa) {
        OSSafeReleaseNULL(mObs);
        return;
    }
    uint32_t idWord = 0u, stWord = 0u;
    const int rc0 = obsRead(obsVa, 0x04u, 4u, &idWord); // 0x04=TYPE, 0x05=SUBTYPE, 0x06..0x07
    const int rc1 = obsRead(obsVa, 0x08u, 4u, &stWord); // 0x08=STATUS1 (stage in bits[1:0])
    OSSafeReleaseNULL(mObs);
    const uint8_t st1 = static_cast<uint8_t>(stWord & 0xffu);
    sm8845_usbcon_printf(
        "[ntc-ro] alarm %-11s ppid=0x%03x APID=%d own=0x%02x(ee=%u) type=0x%02x/%02x st1=0x%02x(stage=%u) rc=%d/%d\r\n",
        label, targetPpid, foundApid, foundOwn, foundOwn & 7u,
        idWord & 0xffu, (idWord >> 8) & 0xffu, st1,
        opd2515_power::decodePmicTempAlarmStage(st1), rc0, rc1);
}

extern "C" void opd2515_spmi_dump_thermal_ntc_ro(void) {
    rtcLock();
    volatile uint8_t *core = nullptr, *cmap = nullptr, *own = nullptr;
    IOMemoryMap *mCore = mapMmio(kSpmiCorePhys,  0x1000u, &core, true);
    IOMemoryMap *mMap  = mapMmio(kSpmiMapPhys,   0x8000u, &cmap, true);
    IOMemoryMap *mOwn  = mapMmio(kSpmiOwnerPhys, 0x8000u, &own,  true);
    if (!mCore || !mMap || !mOwn) {
        OSSafeReleaseNULL(mCore); OSSafeReleaseNULL(mMap); OSSafeReleaseNULL(mOwn);
        rtcUnlock();
        sm8845_usbcon_printf("\r\n[ntc-ro] SPMI MMIO map failed\r\n");
        return;
    }

    const uint32_t ver  = mmioRd32(core, 0x0000u);
    const uint32_t feat = mmioRd32(core, 0x0004u);
    const bool v8 = ((ver >> 28) & 0xfu) >= 8u;
    uint32_t maxApids = v8 ? (feat & 0x1fffu) : (feat & 0x7ffu);
    if (maxApids == 0u || maxApids > 4096u) maxApids = 2048u;

    sm8845_usbcon_printf("\r\n[ntc-ro] === SPMI v%u (ver=0x%08x maxApids=%u) Pure Read-Only Thermal Probe ===\r\n",
                         v8 ? 8u : 7u, ver, maxApids);

    dumpOneAdcSdamRoLocked(cmap, own, maxApids, v8, "adc-sdam0", opd2515_power::kSpmiPpidAdcSdam0);
    dumpOneAdcSdamRoLocked(cmap, own, maxApids, v8, "adc-sdam1", opd2515_power::kSpmiPpidAdcSdam1);

    static const struct { const char *name; uint16_t ppid; } kAlarms[] = {
        { "pm8550",    opd2515_power::kSpmiPpidPm8550Alarm    },
        { "pm8550ve_d",opd2515_power::kSpmiPpidPm8550veDAlarm },
        { "pm8550ve_f",opd2515_power::kSpmiPpidPm8550veFAlarm },
        { "pm8550ve_g",opd2515_power::kSpmiPpidPm8550veGAlarm },
        { "pm7550ba",  opd2515_power::kSpmiPpidPm7550baAlarm  },
        { "pm8550ve_i",opd2515_power::kSpmiPpidPm8550veIAlarm },
    };
    for (unsigned i = 0u; i < sizeof(kAlarms) / sizeof(kAlarms[0]); ++i) {
        dumpPmicTempAlarmRoLocked(cmap, own, maxApids, v8, kAlarms[i].name, kAlarms[i].ppid);
    }

    OSSafeReleaseNULL(mCore);
    OSSafeReleaseNULL(mMap);
    OSSafeReleaseNULL(mOwn);
    rtcUnlock();
}

// ============================================================================
// Wave 3B (docs/34 T3.1) SPMI v8 ADC5-Gen3 Live Chassis/Board NTC Reader
// Uses APPS-exclusive adc-sdam0 (PPID=0x090, APID=592, own=0x00, ee=0) with
// strict write-offset whitelist isAllowedAdc5Sdam0WriteOff().
// Verified byte-for-byte against OPD2515 qcom-spmi-adc5-gen3.ko & qcom-vadc-common.ko.
// ============================================================================
namespace {

struct AdcSdam0State {
    volatile uint32_t busy;
    bool              probed;
    bool              wrOk;
    int32_t           apid;
    uint32_t          owner;
    IOMemoryMap      *obsMap;
    volatile uint8_t *obsVa;
    IOMemoryMap      *chnMap;
    volatile uint8_t *chnVa;
    uint32_t          okCount;
    uint32_t          errCount;
    uint32_t          consecErrs;
};

static AdcSdam0State gAdc = {
    0u, false, false, -1, 0u,
    nullptr, nullptr, nullptr, nullptr,
    0u, 0u, 0u
};

static bool adcTryLock() {
    for (unsigned i = 0u; i < 200u; ++i) {
        if (__atomic_exchange_n(&gAdc.busy, 1u, __ATOMIC_ACQUIRE) == 0u) return true;
        IOSleep(1);
    }
    return false;
}

static inline void adcUnlock() {
    __atomic_store_n(&gAdc.busy, 0u, __ATOMIC_RELEASE);
}

__attribute__((noinline))
static bool adcEnsureProbedLocked() {
    if (gAdc.probed) return gAdc.obsVa != nullptr && gAdc.chnVa != nullptr && gAdc.wrOk;
    gAdc.probed = true;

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
        if (ppid != opd2515_power::kSpmiPpidAdcSdam0) continue;
        const uint32_t o = mmioRd32(own, apid * 4u);
        const uint32_t ee = o & 7u;
        if (gAdc.apid < 0 || (ee == 0u && !gAdc.wrOk)) {
            gAdc.apid  = static_cast<int32_t>(apid);
            gAdc.owner = o;
            gAdc.wrOk  = (ee == 0u);
        }
    }

    OSSafeReleaseNULL(mCore);
    OSSafeReleaseNULL(mMap);
    OSSafeReleaseNULL(mOwn);

    if (gAdc.apid >= 0 && gAdc.wrOk) {
        const uint64_t obsPa = kSpmiObsPhys + static_cast<uint64_t>(gAdc.apid) * kObsStrideV8;
        const uint64_t chnPa = kSpmiChnPhys + static_cast<uint64_t>(gAdc.apid) * kChnStrideV8;
        gAdc.obsMap = mapMmio(obsPa, 0x20u,  &gAdc.obsVa, false);
        gAdc.chnMap = mapMmio(chnPa, 0x200u, &gAdc.chnVa, false);
        if (!gAdc.obsVa || !gAdc.chnVa) gAdc.wrOk = false;
    }
    return gAdc.obsVa != nullptr && gAdc.chnVa != nullptr && gAdc.wrOk;
}

__attribute__((noinline))
static int adcWriteByteLocked(uint8_t off, uint8_t val) {
    if (!gAdc.wrOk || !gAdc.chnVa) return -1;
    if (!opd2515_power::isAllowedAdc5Sdam0WriteOff(off)) return -2;
    mmioWr32(gAdc.chnVa, 0x10u, static_cast<uint32_t>(val));
    const uint32_t cmd = (static_cast<uint32_t>(off) << 4) | 0u; // EXT_WRITEL, 1 byte
    mmioWr32(gAdc.chnVa, 0x00u, cmd);
    for (uint32_t i = 0u; i < 20000u; ++i) {
        const uint32_t st = mmioRd32(gAdc.chnVa, 0x08u);
        if (st & kStatusDone) {
            return (st == kStatusDone) ? 0 : -3;
        }
    }
    return -4;
}

static inline int adcReadByteLocked(uint8_t off, uint8_t *out) {
    uint32_t v = 0u;
    int rc = obsRead(gAdc.obsVa, off, 1u, &v);
    if (rc == 0 && out) *out = static_cast<uint8_t>(v & 0xffu);
    return rc;
}

__attribute__((noinline))
static int adcReadChannelLocked(uint16_t channelSpec, uint16_t *outRaw, int32_t *outDeciC) {
    if (!adcEnsureProbedLocked()) return -1;

    // 1. Wait HS ready (0x45 == 0x01 && 0xe5 == 0x00), up to 15 ms
    bool ready = false;
    for (unsigned i = 0u; i < 150u; ++i) {
        uint8_t hs = 0u, req = 0xffu;
        if (adcReadByteLocked(0x45u, &hs) == 0 &&
            adcReadByteLocked(0xe5u, &req) == 0 &&
            hs == 0x01u && req == 0x00u) {
            ready = true;
            break;
        }
        IODelay(100);
    }
    if (!ready) return -5;

    // 2. RMW 0x4f..0x55 (exact qcom-spmi-adc5-gen3.ko immediate PBS sequence)
    uint8_t cur[7] = {};
    for (uint8_t i = 0u; i < 7u; ++i) {
        int rc = adcReadByteLocked(static_cast<uint8_t>(0x4fu + i), &cur[i]);
        if (rc != 0) return rc;
    }
    opd2515_power::Adc5Gen3ImmediateCfg cfg = {};
    opd2515_power::buildAdc5Gen3ImmediateCfg(channelSpec, cur, cfg);
    for (uint8_t i = 0u; i < 7u; ++i) {
        int rc = adcWriteByteLocked(static_cast<uint8_t>(0x4fu + i), cfg.regs[i]);
        if (rc != 0) {
            if (i > 1u) {
                (void)adcWriteByteLocked(0x50u, 0x00u);
            }
            return rc;
        }
    }

    // 3. Trigger immediate PBS conversion (0xe5 = 0x01)
    int trc = adcWriteByteLocked(0xe5u, 0x01u);
    if (trc != 0) {
        (void)adcWriteByteLocked(0x50u, 0x00u);
        return trc;
    }

    // 4. Poll EOC (0x4a & 0x01) or fault (0x46 & 0x80), up to 50 ms
    bool eocDone = false;
    for (unsigned i = 0u; i < 250u; ++i) {
        uint8_t st1 = 0u, eoc = 0u;
        if (adcReadByteLocked(0x46u, &st1) != 0 || adcReadByteLocked(0x4au, &eoc) != 0) {
            break;
        }
        if (st1 & 0x80u) {
            uint8_t err = 0u;
            (void)adcReadByteLocked(0x6eu, &err);
            (void)adcWriteByteLocked(0x4eu, err);
            (void)adcWriteByteLocked(0x50u, 0x00u);
            (void)adcWriteByteLocked(0xe5u, 0x01u);
            return -10;
        }
        if (eoc & 0x01u) {
            eocDone = true;
            break;
        }
        IODelay(200);
    }
    if (!eocDone) {
        (void)adcWriteByteLocked(0x4bu, 0x01u);
        (void)adcWriteByteLocked(0x50u, 0x00u);
        (void)adcWriteByteLocked(0xe5u, 0x01u);
        return -11;
    }

    // 5. Read 16-bit LE code from 0x5c..0x5d, then ALWAYS run mandatory cleanup!
    uint8_t lo = 0u, hi = 0u;
    int rcLo = adcReadByteLocked(0x5cu, &lo);
    int rcHi = adcReadByteLocked(0x5du, &hi);
    (void)adcWriteByteLocked(0x4bu, 0x01u); // EOC_CLR
    (void)adcWriteByteLocked(0x50u, 0x00u); // PERPH_CH = 0
    (void)adcWriteByteLocked(0xe5u, 0x01u); // PBS_TRIG_SET cleanup
    if (rcLo != 0 || rcHi != 0) return -12;

    const uint16_t raw = static_cast<uint16_t>(lo) | (static_cast<uint16_t>(hi) << 8);
    if (outRaw) *outRaw = raw;
    int32_t deci = 0;
    if (!opd2515_power::scaleVadc7ThermDeciC(raw, deci)) return -13;
    if (outDeciC) *outDeciC = deci;
    return 0;
}

} // namespace

extern "C" int opd2515_spmi_adc5_read_shell_ntc(int32_t *outBoardDeciC,
                                                int32_t *outOledDeciC,
                                                uint8_t *outValidMask) {
    uint8_t mask = 0u;
    int32_t bDeci = opd2515_power::kTsensInvalidDeciC;
    int32_t oDeci = opd2515_power::kTsensInvalidDeciC;
    if (!adcTryLock()) {
        if (outValidMask) *outValidMask = 0u;
        return -20;
    }
    uint16_t rawB = 0u, rawO = 0u;
    int rcB = adcReadChannelLocked(opd2515_power::kAdc5ChBoardNtc, &rawB, &bDeci);
    int rcO = adcReadChannelLocked(opd2515_power::kAdc5ChOledNtc,  &rawO, &oDeci);
    if (rcB == 0) { mask |= 1u; gAdc.okCount++; } else { gAdc.errCount++; }
    if (rcO == 0) { mask |= 2u; gAdc.okCount++; } else { gAdc.errCount++; }
    if (mask != 0u) gAdc.consecErrs = 0u;
    else gAdc.consecErrs++;
    adcUnlock();
    if (outBoardDeciC) *outBoardDeciC = bDeci;
    if (outOledDeciC)  *outOledDeciC  = oDeci;
    if (outValidMask)  *outValidMask  = mask;
    return (mask != 0u) ? 0 : ((rcB != 0) ? rcB : rcO);
}

extern "C" void opd2515_spmi_dump_thermal_ntc_live(void) {
    if (!adcTryLock()) {
        sm8845_usbcon_printf("\r\n[ntc-live] adc-sdam0 busy\r\n");
        return;
    }
    const bool ok = adcEnsureProbedLocked();
    sm8845_usbcon_printf(
        "\r\n[ntc-live] === SPMI v8 ADC5-Gen3 Live NTCs (adc-sdam0 APID=%d own=0x%02x wrOk=%u ok=%u err=%u) ===\r\n",
        gAdc.apid, gAdc.owner, gAdc.wrOk ? 1u : 0u, gAdc.okCount, gAdc.errCount);
    if (!ok) {
        adcUnlock();
        return;
    }
    static const struct { const char *name; uint16_t ch; } kChs[] = {
        { "board_ntc_usr", opd2515_power::kAdc5ChBoardNtc  },
        { "oled_ntc_usr",  opd2515_power::kAdc5ChOledNtc   },
        { "sys-therm-0",   opd2515_power::kAdc5ChSysTherm0 },
        { "sys-therm-3",   opd2515_power::kAdc5ChSysTherm3 },
        { "wlan_ntc_usr",  opd2515_power::kAdc5ChWlanNtc   },
        { "sys-therm-8",   opd2515_power::kAdc5ChSysTherm8 },
    };
    for (unsigned i = 0u; i < sizeof(kChs) / sizeof(kChs[0]); ++i) {
        uint16_t raw = 0u;
        int32_t deci = 0;
        const int rc = adcReadChannelLocked(kChs[i].ch, &raw, &deci);
        if (rc == 0) {
            int32_t q10 = 0;
            (void)opd2515_power::scaleVadc7ThermQ10(raw, q10);
            const int32_t w = deci / 10;
            const int32_t f = (deci >= 0) ? (deci % 10) : (-(deci % 10));
            sm8845_usbcon_printf("[ntc-live]   %-14s ch=0x%03x raw=0x%04x q10=%6d temp=%d.%dC\r\n",
                                 kChs[i].name, kChs[i].ch, raw, q10, w, f);
            gAdc.okCount++;
        } else {
            sm8845_usbcon_printf("[ntc-live]   %-14s ch=0x%03x ERR=%d raw=0x%04x\r\n",
                                 kChs[i].name, kChs[i].ch, rc, raw);
            gAdc.errCount++;
        }
    }
    adcUnlock();
}
