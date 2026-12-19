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
