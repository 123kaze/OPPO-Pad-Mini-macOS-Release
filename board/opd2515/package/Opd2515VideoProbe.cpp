// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P "alor"): Stage 7D.5 S1/S2/S3 Iris 4 (1-pipe / vpu40_1v)
// Hardware Video Decoder Platform for QcomIris + AppleVideoToolboxParavirtualizationDriver.
//
// Hardware-verified on Boot #106 (vfw-4.0:rel0050 / PROD_IRIS4_1P, 0 SMMU faults):
//   - VPU MMIO:     0x02000000 (0xf0000), SPI 174 (INTID 206, level-high)
//   - VideoCC MMIO: 0x020f0000 (0x10000), PLL0/1/2 Taycan EKO_T + 3 GDSCs (CFG_GDSCR BIT 16/15)
//   - RPMh rails:   mxc.lvl NOM (256), mmcx.lvl NOM (256), MM1 enable (via Opd2515Rproc lock)
//   - apps-SMMU:    1 shared 4 KiB live CB (ArmSmmu4KLive) in [8..77], ACTLR=0x103,
//                   4 NS SIDs {0x1940, 0x1943, 0x1944, 0x1a20} in SMRs >= 10
//   - Firmware:     vpu40_1v.mbn (PAS 9, carveout 0x9c800000 / 8 MiB) + 2x MP_VIDEO_VAR(cp=1,5)
//   - Console cmds: video ro | video boot | video off | video status | video vt on | video vt status
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <string.h>

#include "Opd2515Rproc.h"
#include "Opd2515VideoProto.h"
#include "QcomIrisDevice.h"
extern "C" {
#include "ArmSmmu4KLive.h"
#include "QcomIrisMmu.h"
#include "qcom/QcomMdt.h"
#include "qcom/QcomScm.h"
void sm8845_usbcon_printf(const char *fmt, ...);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
int opd2515_vfs_fw_open(const char *path, void **handle, uint64_t *size);
int opd2515_vfs_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void opd2515_vfs_fw_close(void *handle);
int vt_paravirt_attach(void);
int vt_paravirt_publish_now(void);
extern volatile uint32_t vt_paravirt_stage, vt_paravirt_opens, vt_paravirt_messages, vt_paravirt_sent, vt_paravirt_dropped;
extern volatile uint32_t iris_media_stats[14];
extern volatile uint32_t vt_host_sessions, vt_host_frames_in, vt_host_frames_out;
extern volatile uint32_t vt_host_frames_dropped, vt_host_frames_skipped;
extern volatile uint32_t vt_host_errors, vt_host_error_stage, vt_host_replies;
extern volatile uint32_t vt_host_unknown, vt_host_last_unknown;
extern volatile int32_t  vt_host_error_value;
extern char              vt_host_trace[64][112];
extern volatile uint32_t vt_host_trace_count;
}

using namespace opd2515_video;

extern "C" {
volatile int32_t native_video_stats[24];
char native_video_text[128];
volatile int32_t native_video_alloc[5];
char native_video_fw_text[4][100];
volatile uint32_t native_video_fw_lines;
char native_video_fw_error[6][200];
volatile uint32_t native_video_fw_errors;
}

namespace {

constexpr const char *kVideoFwPaths[2] = {
    "/private/var/ngpu/firmware/vpu40_1v.mbn",
    "/Users/macos/Library/Firmware/vpu40_1v.mbn",
};
constexpr uint32_t kSmmuCbarS1 = (1u << 16);
constexpr unsigned kPollBudget = 1000u;

// Strict Gunyah EL2 ISV=1 single-instruction 32-bit MMIO helpers
static inline uint32_t mmioRd32(volatile uint8_t *base, uint64_t off) {
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(base + off) : "memory");
    return v;
}
static inline void mmioWr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(v), "r"(base + off) : "memory");
}
// Strict Gunyah EL2 ISV=1 single-instruction 64-bit MMIO store (SAS=3, no writeback).
// Required for SMMU_CB_S1_TLBIVAL (+0x620), which is a 64-bit write-only register carrying
// ASID in bits [63:48] — splitting into two 32-bit writes drops the ASID on invalidation.
static inline void mmioWr64(volatile uint8_t *base, uint64_t off, uint64_t v) {
    __asm__ volatile("str %0, [%1]" :: "r"(v), "r"(base + off) : "memory");
}
static inline void mmioRmw32(volatile uint8_t *base, uint64_t off, uint32_t mask, uint32_t val) {
    uint32_t cur = mmioRd32(base, off);
    mmioWr32(base, off, (cur & ~mask) | (val & mask));
}

static bool pollReg(volatile uint8_t *base, uint64_t off, uint32_t mask, uint32_t want,
                    uint32_t stepUs, uint32_t maxUs, uint32_t *lastOut = nullptr) {
    for (uint32_t waited = 0u;; waited += stepUs) {
        uint32_t v = mmioRd32(base, off);
        if (lastOut) *lastOut = v;
        if ((v & mask) == want) return true;
        if (waited >= maxUs) return false;
        IODelay(stepUs);
    }
}

static uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static void cleanDcache(const volatile void *ptr, size_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line  = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 0xfu);
    const uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~(line - 1u);
    const uintptr_t end   = reinterpret_cast<uintptr_t>(ptr) + len;
    for (uintptr_t a = start; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct MmioWin {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    uint64_t size = 0;
    bool open(uint64_t phys, uint64_t sz, IOOptionBits cache = kIOMapInhibitCache) {
        if (va) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, sz);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | cache);
        mem->release();
        if (!map) return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        size = sz;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
        size = 0;
    }
};

struct ScmRes { int64_t x0; uint64_t x1; };
__attribute__((noinline))
static ScmRes doScm(uint32_t svc, uint32_t cmd, unsigned nargs,
                    uint64_t a, uint64_t b, uint64_t c, uint64_t d, bool rwSecond = false) {
    ScmRes res = { -1, 0 };
    const uint32_t arginfo = qcom_scm_args(nargs, 0, rwSecond ? QCOM_SCM_RW : 0, 0);
    for (unsigned busy = 0; busy < 20u; ++busy) {
        uint64_t fn = qcom_scm_fn(svc, cmd);
        uint64_t sess = 0;
        for (unsigned tries = 0; tries < 100000u; ++tries) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = d;
            register uint64_t x6 __asm__("x6") = sess;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                               "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            res.x0 = static_cast<int64_t>(x0);
            res.x1 = x1;
            if (res.x0 != QCOM_SCM_INTERRUPTED) break;
            fn = QCOM_SCM_INTERRUPTED;
            sess = x6;
        }
        if (res.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    if (res.x0 || res.x1) {
        native_video_stats[12] = static_cast<int32_t>(res.x0);
        native_video_stats[13] = static_cast<int32_t>(res.x1);
    }
    return res;
}

static int openVideoFw(void **handle, uint64_t *size, const char **usedPath) {
    int lastRc = ENOENT;
    for (unsigned i = 0; i < 2u; ++i) {
        int rc = opd2515_vfs_fw_open(kVideoFwPaths[i], handle, size);
        if (rc == 0) {
            if (usedPath) *usedPath = kVideoFwPaths[i];
            return 0;
        }
        lastRc = rc;
    }
    return lastRc;
}

// ============================================================================
// Dynamic 4 KiB SMMU Table Page Provider for ArmSmmu4KLive
// ============================================================================
struct TablePages {
    struct Page { uint64_t physical; volatile uint64_t *mapping; IOBufferMemoryDescriptor *memory; };
    Page *pages = nullptr;
    size_t count = 0, capacity = 0;
    uint64_t limit = 0;
    ArmSmmu4KTablePages provider = {};

    size_t lowerBound(uint64_t phys) const {
        size_t lo = 0, hi = count;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (pages[mid].physical < phys) lo = mid + 1;
            else hi = mid;
        }
        return lo;
    }

    static int allocate(void *cookie, uint64_t *physical, volatile uint64_t **mapping) {
        auto *self = static_cast<TablePages *>(cookie);
        if (self->count == self->capacity) {
            const size_t ns = self->capacity ? self->capacity * 2u : 64u;
            Page *made = IONewData(Page, ns);
            if (!made) return 1;
            if (self->count) memcpy(made, self->pages, sizeof(Page) * self->count);
            if (self->pages) IODeleteData(self->pages, Page, self->capacity);
            self->pages = made;
            self->capacity = ns;
        }
        IOBufferMemoryDescriptor *page = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            4096u, (self->limit - 1ULL) & ~UINT64_C(4095));
        if (!page) return 1;
        if (page->prepare() != kIOReturnSuccess) { page->release(); return 1; }
        IOByteCount len = 0;
        const addr64_t at = page->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
        void *virt = page->getBytesNoCopy();
        if (!at || (at & 4095u) || at >= self->limit || len < 4096u || !virt) {
            page->complete(); page->release(); return 1;
        }
        bzero(virt, 4096u);
        cleanDcache(virt, 4096u);
        const size_t i = self->lowerBound(at);
        memmove(self->pages + i + 1, self->pages + i, sizeof(Page) * (self->count - i));
        self->pages[i] = { at, static_cast<volatile uint64_t *>(virt), page };
        self->count++;
        *physical = at;
        *mapping  = static_cast<volatile uint64_t *>(virt);
        return 0;
    }

    static volatile uint64_t *find(void *cookie, uint64_t phys) {
        auto *self = static_cast<TablePages *>(cookie);
        const size_t i = self->lowerBound(phys);
        return (i < self->count && self->pages[i].physical == phys) ? self->pages[i].mapping : nullptr;
    }

    static int overlaps(void *cookie, uint64_t phys, uint64_t bytes) {
        auto *self = static_cast<TablePages *>(cookie);
        if (!bytes || !self->count) return 0;
        const size_t i = self->lowerBound(phys > 4095u ? phys - 4095u : 0u);
        return (i < self->count && self->pages[i].physical < phys + bytes) ? 1 : 0;
    }
};

static int publishTablePage(void *, volatile uint64_t *page, size_t bytes) {
    cleanDcache(page, bytes);
    return 0;
}

// ============================================================================
// Global Platform State (static .bss)
// ============================================================================
struct VideoPlatform {
    MmioWin gcc, vcc, vpu, smmu;
    IOLock *lock;
    IOSimpleLock *irqLock;
    struct qcom_iris_core core;
    struct qcom_iris_vpu_io vpuIo;
    struct qcom_iris_mmu mmu;
    TablePages tables;
    QcomIrisBuffer uc;
    uint32_t smmuPage, smmuNpage, smmuNsmr, smmuNcb;
    uint32_t bank;
    uint64_t cbOff;
    uint32_t smrIdx[4];
    bool     rpmhVoted;
    bool     ccInited;
    bool     ready;
    bool     initSignalled;
    unsigned irqDepth;
    volatile uint32_t irqPending;
    uint64_t suspendAt;
    uint64_t recoveryAt;
    uint32_t workPending;
};

static VideoPlatform gV = {};
static uint8_t gLoadChunk[65536];

static uint32_t vpuReadCb(void *, uint32_t off) { return mmioRd32(gV.vpu.va, off); }
static void vpuWriteCb(void *, uint32_t off, uint32_t val) { mmioWr32(gV.vpu.va, off, val); }
static void delayUsCb(void *, unsigned us) { IODelay(us); }

// Strict ISV=1 ArmSmmu4K MMIO callbacks (single ldr/str without writeback)
static int kitRead32(void *, size_t at, uint32_t *val) {
    if (at + 4u > gV.smmu.size) return 1;
    *val = mmioRd32(gV.smmu.va, at);
    return 0;
}
static int kitRead64(void *, size_t at, uint64_t *val) {
    if (at + 8u > gV.smmu.size || (at & 7u)) return 1;
    const uint32_t lo = mmioRd32(gV.smmu.va, at);
    const uint32_t hi = mmioRd32(gV.smmu.va, at + 4u);
    *val = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    return 0;
}
static int kitWrite32(void *, size_t at, uint32_t val) {
    if (at + 4u > gV.smmu.size) return 1;
    mmioWr32(gV.smmu.va, at, val);
    return 0;
}
static int kitWrite64(void *, size_t at, uint64_t val) {
    if (at + 8u > gV.smmu.size || (at & 7u)) return 1;
    mmioWr64(gV.smmu.va, at, val);
    return 0;
}
static int kitBarrier(void *) {
    __asm__ volatile("dsb sy" ::: "memory");
    return 0;
}
static void *hostAllocCb(void *, size_t bytes) { return IOMallocData(bytes); }
static void hostFreeCb(void *, void *p, size_t bytes) { IOFreeData(p, bytes); }

// ============================================================================
// VideoCC / GCC / RPMh Ops (Boot #106 hardware-verified)
// ============================================================================
__attribute__((noinline))
static bool pllLock(uint32_t base, uint32_t lVal, uint32_t alphaVal) {
    uint32_t mode = mmioRd32(gV.vcc.va, base + kPllMode);
    if ((mode & (1u << 31)) && (mode & 1u)) return true;
    mmioWr32(gV.vcc.va, base + kPllL,           lVal | (kPllCalL << 16));
    mmioWr32(gV.vcc.va, base + kPllAlpha,       alphaVal);
    mmioWr32(gV.vcc.va, base + kPllConfigCtl,   kPllCfgCtl);
    mmioWr32(gV.vcc.va, base + kPllConfigCtlU,  kPllCfgCtlU);
    mmioWr32(gV.vcc.va, base + kPllConfigCtlU1, kPllCfgCtlU1);
    mmioWr32(gV.vcc.va, base + kPllUserCtl,     kPllUsrCtl);
    mmioWr32(gV.vcc.va, base + kPllUserCtlU,    kPllUsrCtlU);
    mmioWr32(gV.vcc.va, base + kPllTestCtl,     0u);
    mmioWr32(gV.vcc.va, base + kPllTestCtlU,    0u);
    mmioRmw32(gV.vcc.va, base + kPllMode, 1u, 0u);
    mmioWr32(gV.vcc.va,  base + kPllOpmode, 0u);
    mmioRmw32(gV.vcc.va, base + kPllMode, 1u << 2, 1u << 2);
    mmioWr32(gV.vcc.va,  base + kPllOpmode, 1u);
    if (!pollReg(gV.vcc.va, base + kPllMode, 1u << 31, 1u << 31, 20u, 2000u)) return false;
    mmioRmw32(gV.vcc.va, base + kPllUserCtl, 7u, 7u);
    mmioRmw32(gV.vcc.va, base + kPllMode, 1u, 1u);
    return true;
}

static bool rcgConfig(uint32_t cmdOff, uint32_t srcCfg, uint32_t hidDiv, bool hwCtrl) {
    mmioWr32(gV.vcc.va, cmdOff + 4u, (srcCfg << 8) | (hidDiv & 0x1fu) | (hwCtrl ? (1u << 20) : 0u));
    mmioRmw32(gV.vcc.va, cmdOff, 1u, 1u);
    return pollReg(gV.vcc.va, cmdOff, 1u, 0u, 10u, 1000u);
}

static bool cbcrEnable(volatile uint8_t *base, uint32_t off, bool skipHalt) {
    mmioRmw32(base, off, 1u, 1u);
    if (skipHalt) { IODelay(5); return true; }
    return pollReg(base, off, 1u << 31, 0u, 10u, 2000u);
}

static bool gdscEnable(uint32_t gdscrOff, uint32_t waitBits) {
    mmioRmw32(gV.vcc.va, gdscrOff, 0x00fff000u, waitBits);
    mmioRmw32(gV.vcc.va, gdscrOff, 1u << 1, 0u); // ensure SW control while turning on
    mmioRmw32(gV.vcc.va, gdscrOff, 1u, 0u);
    IODelay(2);
    if (!pollReg(gV.vcc.va, gdscrOff + 4u, 1u << 16, 1u << 16, 20u, 5000u)) return false;
    mmioRmw32(gV.vcc.va, gdscrOff, 1u << 11, 1u << 11);
    IODelay(2);
    return true;
}

static void gdscDisable(uint32_t gdscrOff) {
    mmioRmw32(gV.vcc.va, gdscrOff, 1u << 1, 0u);
    mmioRmw32(gV.vcc.va, gdscrOff, 1u, 1u);
    (void)pollReg(gV.vcc.va, gdscrOff + 4u, 1u << 15, 1u << 15, 20u, 5000u);
}

__attribute__((noinline))
static int opPowerOnController(void *) {
    if (!gV.rpmhVoted) {
        uint32_t a1 = 0, i1 = 0, a2 = 0, i2 = 0;
        int r1 = opd2515_rpmh_arc_vote("mxc.lvl",  256u, &a1, &i1);
        int r2 = opd2515_rpmh_arc_vote("mmcx.lvl", 256u, &a2, &i2);
        int r3 = opd2515_rpmh_bcm_vote("MM1", (1u << 30) | (1u << 29) | 1u, 1);
        if (r1 == 0) native_video_stats[14] |= 2;
        if (r2 == 0) native_video_stats[14] |= 1;
        if (r3 == 0) native_video_stats[14] |= 4;
        if (r1 != 0 || r2 != 0 || r3 != 0) {
            sm8845_usbcon_printf("[video] opPowerOnController RPMh FAIL r1=%d r2=%d r3=%d\r\n", r1, r2, r3);
            return -EIO;
        }
        gV.rpmhVoted = true;
    }

    mmioRmw32(gV.gcc.va, kGccVideoAhbCbcr, 1u, 1u);
    mmioRmw32(gV.gcc.va, kGccVideoXoCbcr,  1u, 1u);
    IODelay(10);

    if (!gV.ccInited) {
        mmioRmw32(gV.vcc.va, kVccMiscKeepOn, 1u, 1u);
        mmioRmw32(gV.vcc.va, kVccMvs0Gdscr  + 0xcu, kGdscCfg3AccuMask, kGdscCfg3AccuMask);
        mmioRmw32(gV.vcc.va, kVccVpp1Gdscr  + 0xcu, kGdscCfg3AccuMask, kGdscCfg3AccuMask);
        mmioRmw32(gV.vcc.va, kVccVpp0Gdscr  + 0xcu, kGdscCfg3AccuMask, kGdscCfg3AccuMask);
        mmioRmw32(gV.vcc.va, kVccMvs0cGdscr + 0xcu, kGdscCfg3AccuMask, kGdscCfg3AccuMask);
        mmioRmw32(gV.vcc.va, kVccAhbCbcr,   1u, 1u);
        mmioRmw32(gV.vcc.va, kVccSleepCbcr, 1u, 1u);
        mmioRmw32(gV.vcc.va, kVccTsXoCbcr,  1u, 1u);
        mmioRmw32(gV.vcc.va, kVccXoCbcr,    1u, 1u);
        // High performance nominal rates for 4K60/120 HEVC decode:
        // PLL0 = 800 MHz (L=41, alpha=0xaaab -> mvs0c 800 MHz)
        // PLL1 = 1066 MHz (L=55, alpha=0x8555 -> mvs0/vpp0 div2 = 533 MHz)
        // PLL2 = 1066 MHz (L=55, alpha=0x8555 -> mvs0b div2 = 533 MHz)
        if (!pllLock(kVccPll0, 41u, 0xaaabu) ||
            !pllLock(kVccPll1, 55u, 0x8555u) ||
            !pllLock(kVccPll2, 55u, 0x8555u)) {
            native_video_stats[11] = 1;
            return -EIO;
        }
        if (!rcgConfig(kVccAhbRcgr,   0u, 1u, true)  ||
            !rcgConfig(kVccXoRcgr,    0u, 1u, false) ||
            !rcgConfig(kVccMvs0cRcgr, 1u, 1u, true)  ||
            !rcgConfig(kVccMvs0Rcgr,  1u, 3u, true)  ||
            !rcgConfig(kVccMvs0bRcgr, 1u, 3u, true)) {
            native_video_stats[11] = 2;
            return -EIO;
        }
        gV.ccInited = true;
    }

    const uint32_t w226 = (2u << 20) | (2u << 16) | (6u << 12);
    if (!gdscEnable(kVccMvs0cGdscr, w226)) { native_video_stats[11] = 3; return -EIO; }
    if (!cbcrEnable(gV.gcc.va, kGccVideoAxi1Cbcr, true)) return -EIO;
    if (!cbcrEnable(gV.vcc.va, kVccMvs0cFreerunCbcr, false)) return -EIO;
    if (!cbcrEnable(gV.vcc.va, kVccMvs0cCbcr, false)) return -EIO;
    return 0;
}

__attribute__((noinline))
static int opPowerOnHardware(void *) {
    const uint32_t w226 = (2u << 20) | (2u << 16) | (6u << 12);
    const uint32_t w22f = (2u << 20) | (2u << 16) | (0xfu << 12);
    if (!gdscEnable(kVccMvs0Gdscr, w226)) { native_video_stats[11] = 4; return -EIO; }
    (void)mmioRd32(gV.vpu.va, kVpuWrapHwStatus);
    if (!gdscEnable(kVccVpp0Gdscr, w22f)) { native_video_stats[11] = 5; return -EIO; }
    if (!cbcrEnable(gV.gcc.va, kGccVideoAxi0Cbcr, true)) return -EIO;
    mmioRmw32(gV.vcc.va, kVccMvs0FreerunMem, 1u << 3, 0u);
    if (!pollReg(gV.vcc.va, kVccMvs0FreerunMem, 0x0c00u, 0x0c00u, 10u, 2000u)) {
        native_video_stats[11] = 6;
        return -EIO;
    }
    if (!cbcrEnable(gV.vcc.va, kVccMvs0FreerunCbcr, false)) return -EIO;
    if (!cbcrEnable(gV.vcc.va, kVccMvs0Cbcr, false)) return -EIO;
    if (!cbcrEnable(gV.vcc.va, kVccMvs0bCbcr, false)) return -EIO;
    if (!cbcrEnable(gV.vcc.va, kVccMvs0Vpp0Cbcr, false)) return -EIO;
    return 0;
}

static int opSetHwMode(void *) {
    // Enable HW_CONTROL on mvs0 & vpp0 GDSCs so Iris4 IFPC can power-collapse VCODEC between frames
    mmioRmw32(gV.vcc.va, kVccMvs0Gdscr, 1u << 1, 1u << 1);
    mmioRmw32(gV.vcc.va, kVccVpp0Gdscr, 1u << 1, 1u << 1);
    return 0;
}

static void opPowerOffHardware(void *) {
    mmioRmw32(gV.vcc.va, kVccMvs0Vpp0Cbcr, 1u, 0u);
    mmioRmw32(gV.vcc.va, kVccMvs0bCbcr,    1u, 0u);
    mmioRmw32(gV.vcc.va, kVccMvs0Cbcr,     1u, 0u);
    gdscDisable(kVccVpp0Gdscr);
    gdscDisable(kVccMvs0Gdscr);
}

static void opPowerOffController(void *) {
    gdscDisable(kVccMvs0cGdscr);
    mmioRmw32(gV.vpu.va, kVpuAonPostCtlOff, 1u, 1u);
    mmioRmw32(gV.gcc.va, kGccVideoAxi1Cbcr,    1u, 0u);
    mmioRmw32(gV.gcc.va, kGccVideoAxi0Cbcr,    1u, 0u);
    mmioRmw32(gV.vcc.va, kVccMvs0cFreerunCbcr, 1u, 0u);
    mmioRmw32(gV.vcc.va, kVccMvs0FreerunCbcr,  1u, 0u);
    mmioRmw32(gV.vcc.va, kVccMvs0cCbcr,        1u, 0u);
    // Pulse 4 ARES resets (450us)
    mmioRmw32(gV.gcc.va, kGccVideoAxi1Cbcr,    1u << 2, 1u << 2);
    mmioRmw32(gV.gcc.va, kGccVideoAxi0Cbcr,    1u << 2, 1u << 2);
    mmioRmw32(gV.vcc.va, kVccMvs0cFreerunCbcr, 1u << 2, 1u << 2);
    mmioRmw32(gV.vcc.va, kVccMvs0FreerunCbcr,  1u << 2, 1u << 2);
    IODelay(450);
    mmioRmw32(gV.gcc.va, kGccVideoAxi1Cbcr,    1u << 2, 0u);
    mmioRmw32(gV.gcc.va, kGccVideoAxi0Cbcr,    1u << 2, 0u);
    mmioRmw32(gV.vcc.va, kVccMvs0cFreerunCbcr, 1u << 2, 0u);
    mmioRmw32(gV.vcc.va, kVccMvs0FreerunCbcr,  1u << 2, 0u);
}

__attribute__((noinline))
static int opLoadFirmware(void *) {
    void *fwH = nullptr;
    uint64_t fwSz = 0;
    const char *usedPath = nullptr;
    int rc = openVideoFw(&fwH, &fwSz, &usedPath);
    if (rc != 0) {
        native_video_stats[10] = -100 - rc;
        sm8845_usbcon_printf("[video] PAS: open vpu40_1v.mbn failed rc=%d\r\n", rc);
        return -ENOENT;
    }

    QcomMdtImage *mdt = IOMallocType(QcomMdtImage);
    if (!mdt) { opd2515_vfs_fw_close(fwH); return -ENOMEM; }
    int prc = qcom_mdt_parse(mdt, fwSz, opd2515_vfs_fw_read, fwH);
    if (prc != QcomMdtOk) {
        IOFreeType(mdt, QcomMdtImage);
        opd2515_vfs_fw_close(fwH);
        native_video_stats[10] = -200 + prc;
        return -EIO;
    }
    const uint64_t span = qcom_mdt_span(mdt);
    const size_t metaSz = static_cast<size_t>(qcom_mdt_metadata_size(mdt));
    if (!span || span > kCarveoutSize || !metaSz || metaSz > 0x100000u) {
        IOFreeType(mdt, QcomMdtImage);
        opd2515_vfs_fw_close(fwH);
        native_video_stats[10] = -210;
        return -EINVAL;
    }

    IOBufferMemoryDescriptor *metaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
        metaSz, 0x000000ffffffffffULL);
    if (!metaDesc || metaDesc->prepare() != kIOReturnSuccess) {
        if (metaDesc) metaDesc->release();
        IOFreeType(mdt, QcomMdtImage);
        opd2515_vfs_fw_close(fwH);
        return -ENOMEM;
    }
    uint8_t *metaVa = static_cast<uint8_t *>(metaDesc->getBytesNoCopy());
    IOByteCount mSeg = 0;
    const uint64_t metaPa = metaDesc->getPhysicalSegment(0, &mSeg, kIOMemoryMapperNone);
    bool ok = (metaVa && metaPa && mSeg >= metaSz &&
               qcom_mdt_metadata(mdt, opd2515_vfs_fw_read, fwH, metaVa, metaSz) == QcomMdtOk);
    if (ok) {
        cleanDcache(metaVa, metaSz);
        ScmRes r = doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE, 2u, kVpuPasId, metaPa, 0, 0, true);
        ok = (r.x0 == 0 && r.x1 == 0);
        if (!ok) native_video_stats[10] = -301;
    }
    metaDesc->complete();
    metaDesc->release();

    if (ok && mdt->relocatable) {
        ScmRes r = doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP, 3u, kVpuPasId, kCarveoutPhys, span, 0);
        ok = (r.x0 == 0 && r.x1 == 0);
        if (!ok) native_video_stats[10] = -302;
    }
    if (ok) {
        MmioWin carve = {};
        if (!carve.open(kCarveoutPhys, kCarveoutSize, kIOMapWriteCombineCache)) {
            ok = false; native_video_stats[10] = -303;
        } else {
            for (unsigned i = 0; i < mdt->count && ok; ++i) {
                const QcomMdtSegment &s = mdt->segment[i];
                if (!s.load || s.memory_size == 0) continue;
                uint64_t rel = 0;
                if (qcom_mdt_place(mdt, i, kCarveoutPhys, kCarveoutSize, &rel) != QcomMdtOk) { ok = false; break; }
                uint64_t done = 0;
                while (done < s.file_size) {
                    const size_t chunk = ((s.file_size - done) > sizeof(gLoadChunk))
                                         ? sizeof(gLoadChunk) : static_cast<size_t>(s.file_size - done);
                    if (opd2515_vfs_fw_read(fwH, s.file_offset + done, gLoadChunk, chunk) != 0) { ok = false; break; }
                    memcpy(const_cast<uint8_t *>(carve.va) + rel + done, gLoadChunk, chunk);
                    done += chunk;
                }
                if (ok && s.memory_size > s.file_size) {
                    memset(const_cast<uint8_t *>(carve.va) + rel + s.file_size, 0,
                           static_cast<size_t>(s.memory_size - s.file_size));
                }
            }
            __asm__ volatile("dsb sy" ::: "memory");
            carve.close();
        }
    }
    IOFreeType(mdt, QcomMdtImage);
    opd2515_vfs_fw_close(fwH);

    if (ok) {
        ScmRes r = doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET, 1u, kVpuPasId, 0, 0, 0);
        ok = (r.x0 == 0 && r.x1 == 0);
        if (!ok) native_video_stats[10] = -304;
    }
    if (ok) {
        for (unsigned i = 0; i < 2u && ok; ++i) {
            const MemProtectRegion &pr = kAlorProtectRegions[i];
            ScmRes r = doScm(kScmSvcMp, kScmMpVideoVar, 4u, pr.cpId, pr.cpStart, pr.start, pr.size);
            ok = (r.x0 == 0 && r.x1 == 0);
            if (!ok) native_video_stats[10] = -305 - static_cast<int32_t>(i);
        }
    }
    if (ok) {
        native_video_stats[10] = 1;
        sm8845_usbcon_printf("[video] PAS 9 + MP_VIDEO_VAR(1,5) loaded OK (%s)\r\n", usedPath);
    }
    return ok ? 0 : -EIO;
}

static void opUnloadFirmware(void *) {
    (void)doScm(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN, 1u, kVpuPasId, 0, 0, 0);
}

static int opSetRemoteState(void *, bool resume) {
    ScmRes r = doScm(kScmSvcBoot, kScmBootSetRemoteState, 2u, resume ? 1ULL : 0ULL, 0, 0, 0);
    return (r.x0 == 0 && r.x1 == 0) ? 0 : -EIO;
}

// ============================================================================
// Threaded SPI 174 (INTID 206) IRQ + Autosuspend / Recovery Work Thread
// ============================================================================
static void opEnableIrq(void *) {
    IOSimpleLockLock(gV.irqLock);
    if (gV.irqDepth && --gV.irqDepth == 0u) (void)armcpu_spi_mask(kVpuIntId, false);
    IOSimpleLockUnlock(gV.irqLock);
}
static void opDisableIrq(void *) {
    IOSimpleLockLock(gV.irqLock);
    if (gV.irqDepth++ == 0u) (void)armcpu_spi_mask(kVpuIntId, true);
    IOSimpleLockUnlock(gV.irqLock);
}
static bool opWaitInit(void *, unsigned ms) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!gV.initSignalled && mach_absolute_time() < deadline) {
        IOLockSleepDeadline(gV.lock, &gV.initSignalled, deadline, THREAD_UNINT);
    }
    const bool got = gV.initSignalled;
    gV.initSignalled = false;
    return got;
}
static void opSignalInit(void *) {
    gV.initSignalled = true;
    IOLockWakeup(gV.lock, &gV.initSignalled, false);
}
static void opScheduleRecovery(void *, unsigned ms) {
    gV.recoveryAt = nowMs() + ms;
    __atomic_store_n(&gV.workPending, 1u, __ATOMIC_RELEASE);
    thread_wakeup(&gV.workPending);
}
static void opScheduleSuspend(void *, unsigned ms) {
    gV.suspendAt = nowMs() + ms;
    __atomic_store_n(&gV.workPending, 1u, __ATOMIC_RELEASE);
    thread_wakeup(&gV.workPending);
}
static uint64_t opNowMs(void *) { return nowMs(); }
static bool hasSubstr(const char *hay, const char *needle) {
    if (!hay || !needle) return false;
    const size_t nl = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        if (strncmp(p, needle, nl) == 0) return true;
    }
    return false;
}

static void opLog(void *, const char *text) {
    if (!text) return;
    if (hasSubstr(text, "VFW_E") || hasSubstr(text, "iris:")) {
        uint32_t idx = __atomic_fetch_add(&native_video_fw_errors, 1u, __ATOMIC_RELAXED);
        uint32_t slot = (idx < 2u) ? idx : (2u + ((idx - 2u) % 4u));
        strlcpy(native_video_fw_error[slot], text, sizeof(native_video_fw_error[0]));
        sm8845_usbcon_printf("[video] fw: %s\r\n", text);
    } else {
        uint32_t idx = __atomic_fetch_add(&native_video_fw_lines, 1u, __ATOMIC_RELAXED);
        strlcpy(native_video_fw_text[idx & 3u], text, sizeof(native_video_fw_text[0]));
    }
}

static const struct qcom_iris_core_ops kCoreOps = {
    nullptr,
    opPowerOnController, opPowerOnHardware, opSetHwMode,
    opPowerOffHardware, opPowerOffController,
    opLoadFirmware, opUnloadFirmware, opSetRemoteState,
    opEnableIrq, opDisableIrq,
    opWaitInit, opSignalInit,
    opScheduleRecovery, opScheduleSuspend,
    opNowMs, opLog,
};

static void primaryIrq(void *) {
    (void)armcpu_spi_mask(kVpuIntId, true);
    native_video_stats[3] = native_video_stats[3] + 1;
    __atomic_store_n(&gV.irqPending, 1u, __ATOMIC_RELEASE);
    thread_wakeup(const_cast<uint32_t *>(&gV.irqPending));
}

static void irqThread(void *, wait_result_t) {
    for (;;) {
        assert_wait(const_cast<uint32_t *>(&gV.irqPending), THREAD_UNINT);
        if (!__atomic_exchange_n(&gV.irqPending, 0u, __ATOMIC_ACQ_REL)) {
            thread_block(THREAD_CONTINUE_NULL);
            continue;
        }
        clear_wait(current_thread(), THREAD_AWAKENED);
        IOLockLock(gV.lock);
        const bool reenable = qcom_iris_core_thread(&gV.core);
        native_video_stats[4] = native_video_stats[4] + 1;
        native_video_stats[5] = static_cast<int32_t>(gV.core.state);
        native_video_stats[6] = static_cast<int32_t>(gV.core.last_error);
        native_video_stats[7] = static_cast<int32_t>(gV.core.recoveries);
        if (gV.core.version[0]) strlcpy(native_video_text, gV.core.version, sizeof(native_video_text));
        IOLockUnlock(gV.lock);
        if (reenable) {
            IOSimpleLockLock(gV.irqLock);
            if (gV.irqDepth == 0u) (void)armcpu_spi_mask(kVpuIntId, false);
            IOSimpleLockUnlock(gV.irqLock);
        }
    }
}

static void workThread(void *, wait_result_t) {
    for (;;) {
        uint64_t nextAt = 0;
        IOLockLock(gV.lock);
        const uint64_t now = nowMs();
        if (gV.recoveryAt && now >= gV.recoveryAt) {
            gV.recoveryAt = 0;
            qcom_iris_core_recover(&gV.core);
        }
        if (gV.suspendAt && now >= gV.suspendAt) {
            gV.suspendAt = 0;
            const bool wasSusp = gV.core.suspended;
            qcom_iris_core_autosuspend(&gV.core);
            if (!wasSusp && gV.core.suspended) native_video_stats[8] = native_video_stats[8] + 1;
        }
        if (gV.recoveryAt) nextAt = gV.recoveryAt;
        if (gV.suspendAt && (!nextAt || gV.suspendAt < nextAt)) nextAt = gV.suspendAt;
        IOLockUnlock(gV.lock);

        if (nextAt) {
            const uint64_t rem = (nextAt > now) ? (nextAt - now) : 1ULL;
            uint64_t dl = 0;
            clock_interval_to_deadline(static_cast<uint32_t>(rem), kMillisecondScale, &dl);
            assert_wait_deadline(&gV.workPending, THREAD_UNINT, dl);
        } else {
            assert_wait(&gV.workPending, THREAD_UNINT);
        }
        if (__atomic_exchange_n(&gV.workPending, 0u, __ATOMIC_ACQ_REL)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
        } else {
            thread_block(THREAD_CONTINUE_NULL);
            __atomic_store_n(&gV.workPending, 0u, __ATOMIC_RELEASE);
        }
    }
}

// ============================================================================
// Dynamic Scatter-Gather SMMU Mapping Helper
// ============================================================================
__attribute__((noinline))
static int mapPrepared(IOMemoryDescriptor *memory, uint64_t first, uint64_t end, uint32_t align, uint32_t *iova) {
    size_t count = 0;
    const uint64_t limit = UINT64_C(1) << gV.mmu.arena.config.output_bits;
    for (uint64_t at = first; at < end;) {
        IOByteCount length = 0;
        const addr64_t pa = memory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
        if (!pa || (pa & 4095u) || !length) return -EFAULT;
        if (pa + length > limit) return -EFAULT;
        at += (length > end - at) ? (end - at) : length;
        ++count;
    }
    auto *segs = IONewData(struct qcom_iris_segment, count);
    if (!segs) return -ENOMEM;
    size_t n = 0;
    for (uint64_t at = first; at < end; ++n) {
        IOByteCount length = 0;
        const addr64_t pa = memory->getPhysicalSegment(at, &length, kIOMemoryMapperNone);
        const uint64_t take = (length > end - at) ? (end - at) : length;
        segs[n] = { pa, (take + 4095u) & ~UINT64_C(4095) };
        at += take;
    }
    const int rc = qcom_iris_mmu_map(&gV.mmu, segs, count, align, iova);
    native_video_stats[15] = static_cast<int32_t>(gV.mmu.last_status);
    IODeleteData(segs, struct qcom_iris_segment, count);
    return rc;
}

// ============================================================================
// One-Time Platform Initialization (SMMU Live Domain + UC Region + IRQ + Threads)
// ============================================================================
__attribute__((noinline))
static bool setupPlatform() {
    if (gV.ready) return true;
    if (!gV.vpu.open(kVpuBase, kVpuSize) ||
        !gV.gcc.open(kGccBase, kGccSize) ||
        !gV.vcc.open(kVideoCcBase, kVideoCcSize) ||
        !gV.smmu.open(kAppsSmmuBase, kAppsSmmuSize)) {
        native_video_stats[0] = -1;
        return false;
    }
    gV.lock    = IOLockAlloc();
    gV.irqLock = IOSimpleLockAlloc();
    if (!gV.lock || !gV.irqLock) { native_video_stats[0] = -1; return false; }
    gV.vpuIo = { nullptr, vpuReadCb, vpuWriteCb, delayUsCb };
    native_video_stats[0] = 1;

    // Pick a free CB in [8..77] and program live 4 KiB SMMU domain via ArmSmmu4KLive
    const uint32_t id0 = mmioRd32(gV.smmu.va, 0x20u);
    const uint32_t id1 = mmioRd32(gV.smmu.va, 0x24u);
    const uint32_t id2 = mmioRd32(gV.smmu.va, 0x28u);
    gV.smmuNsmr  = id0 & 0xffu;
    gV.smmuNcb   = id1 & 0xffu;
    gV.smmuPage  = (id1 >> 31) ? 0x10000u : 0x1000u;
    gV.smmuNpage = 1u << (((id1 >> 28) & 7u) + 1u);

    uint32_t bank = 0u;
    for (uint32_t b = 8u; b < gV.smmuNcb && b <= 77u; ++b) {
        const uint64_t off = static_cast<uint64_t>(gV.smmuNpage + b) * gV.smmuPage;
        if (off + gV.smmuPage > kAppsSmmuSize) break;
        bool busy = false;
        for (uint32_t i = 0; i < gV.smmuNsmr && i < 128u; ++i) {
            const uint32_t smr  = mmioRd32(gV.smmu.va, 0x800u + 4u * i);
            const uint32_t s2cr = mmioRd32(gV.smmu.va, 0xc00u + 4u * i);
            if ((smr >> 31) && (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 0xffu) == b)) { busy = true; break; }
        }
        if (busy) continue;
        const uint32_t sctlr = mmioRd32(gV.smmu.va, off);
        const uint32_t cbar  = mmioRd32(gV.smmu.va, gV.smmuPage + 4u * b);
        const uint32_t fsr   = mmioRd32(gV.smmu.va, off + 0x58u);
        if ((sctlr & 1u) == 0u && (cbar == 0u || cbar == kSmmuCbarS1) && (fsr & 0xc00001feu) == 0u) {
            bank = b;
            break;
        }
    }
    if (!bank) { native_video_stats[0] = -2; return false; }
    gV.bank  = bank;
    gV.cbOff = static_cast<uint64_t>(gV.smmuNpage + bank) * gV.smmuPage;

    static const uint8_t kOas[6] = { 32, 36, 40, 42, 44, 48 };
    const unsigned oasCode = (id2 >> 4) & 0xfu;
    const unsigned outputBits = (oasCode < 6u) ? kOas[oasCode] : 0u;
    if (!outputBits) { native_video_stats[0] = -2; return false; }

    gV.tables.limit    = UINT64_C(1) << outputBits;
    gV.tables.provider = { &gV.tables, TablePages::allocate, TablePages::find, TablePages::overlaps };
    const struct qcom_iris_mmu_memory mmuMem = { nullptr, hostAllocCb, hostFreeCb };
    const ArmSmmu4KLiveVisibility vis = { nullptr, publishTablePage };
    const ArmSmmu4KIo kit = { nullptr, static_cast<size_t>(kAppsSmmuSize), kitRead32, kitRead64, kitWrite32, kitWrite64, kitBarrier };

    int rc = qcom_iris_mmu_prepare(&gV.mmu, &mmuMem, &gV.tables.provider, &vis, outputBits);
    if (rc == 0) {
        // Set Alor VPU ACTLR = 0x103 on the CB before enabling translation
        mmioWr32(gV.smmu.va, gV.cbOff + 0x04u, kVpuSmmuActlr);
        rc = qcom_iris_mmu_program(&gV.mmu, &kit, bank, bank, kPollBudget);
    }
    native_video_stats[2]  = static_cast<int32_t>(bank | (bank << 8) | (outputBits << 24));
    native_video_stats[15] = static_cast<int32_t>(gV.mmu.last_status);
    if (rc != 0) {
        sm8845_usbcon_printf("[video] SMMU live setup FAILED rc=%d status=%d\r\n", rc, native_video_stats[15]);
        native_video_stats[0] = -2;
        return false;
    }

    // Route all 4 NS VPU SIDs {0x1940, 0x1943, 0x1944, 0x1a20} into free SMRs >= 10
    uint32_t found = 0u;
    const uint32_t lim = gV.smmuNsmr < 128u ? gV.smmuNsmr : 128u;
    for (uint32_t at = 10u; at < lim && found < 4u; ++at) {
        const uint32_t fSmr = mmioRd32(gV.smmu.va, 0x800u + 4u * at);
        if (fSmr >> 31) continue;
        const uint32_t fS2cr = mmioRd32(gV.smmu.va, 0xc00u + 4u * at);
        const uint32_t wantSmr = (1u << 31) | static_cast<uint32_t>(kVpuNsSids[found]);
        mmioWr32(gV.smmu.va, 0xc00u + 4u * at, bank);
        mmioWr32(gV.smmu.va, 0x800u + 4u * at, wantSmr);
        if (mmioRd32(gV.smmu.va, 0x800u + 4u * at) == wantSmr) {
            gV.smrIdx[found++] = at;
        } else {
            mmioWr32(gV.smmu.va, 0x800u + 4u * at, fSmr);
            mmioWr32(gV.smmu.va, 0xc00u + 4u * at, fS2cr);
        }
    }
    if (found < 4u) { native_video_stats[0] = -2; return false; }
    native_video_stats[0] = 2;

    // Allocate 3 MiB UC region (1 MiB aligned IOVA)
    const uint32_t ucBytes = qcom_iris_uc_region_size(); // 0x300000
    IOBufferMemoryDescriptor *ucMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut),
        ucBytes, (gV.tables.limit - 1ULL) & ~UINT64_C(4095));
    if (!ucMem || ucMem->prepare() != kIOReturnSuccess) {
        if (ucMem) ucMem->release();
        native_video_stats[0] = -3;
        return false;
    }
    bzero(ucMem->getBytesNoCopy(), ucBytes);
    uint32_t ucIova = 0;
    rc = mapPrepared(ucMem, 0, ucBytes, 1u << 20, &ucIova);
    if (rc != 0) {
        ucMem->complete(); ucMem->release();
        native_video_stats[0] = -3;
        return false;
    }
    gV.uc = { ucMem, ucIova, 0, ucBytes, ucMem->getBytesNoCopy(), nullptr };
    uint8_t *base = static_cast<uint8_t *>(gV.uc.cpu);
    const struct qcom_iris_queues queues = { base, gV.uc.iova };
    qcom_iris_core_setup(&gV.core, &kCoreOps, &gV.vpuIo, &queues,
                         reinterpret_cast<volatile uint32_t *>(base + QCOM_IRIS_QUEUE_BYTES),
                         gV.uc.iova + static_cast<uint32_t>(QCOM_IRIS_QUEUE_BYTES),
                         kVpuNumPipes); // 1-pipe alor!
    uint32_t logVideo = 0;
    if (PE_parse_boot_argn("log-video", &logVideo, sizeof(logVideo)) && logVideo) {
        gV.core.debug_level = 1u | 2u | 8u;
    }
    native_video_stats[0] = 3;

    // Attach SPI 174 (INTID 206) masked until core powers on
    gV.irqDepth = 1u;
    if (armcpu_spi_attach(kVpuIntId, false, primaryIrq, nullptr, nullptr, nullptr) != kIOReturnSuccess) {
        native_video_stats[0] = -4;
        return false;
    }
    (void)armcpu_spi_mask(kVpuIntId, true);
    native_video_stats[0] = 4;

    thread_t th = nullptr;
    if (kernel_thread_start(irqThread, nullptr, &th) != KERN_SUCCESS) { native_video_stats[0] = -5; return false; }
    thread_deallocate(th);
    if (kernel_thread_start(workThread, nullptr, &th) != KERN_SUCCESS) { native_video_stats[0] = -5; return false; }
    thread_deallocate(th);

    __atomic_store_n(&gV.ready, true, __ATOMIC_RELEASE);
    native_video_stats[0] = 6;
    IOLog("OPD2515-VIDEO: QcomIris Iris4 platform READY (CB%u ACTLR=0x%x UC=0x%08x/3MiB pipes=%u)\n",
          bank, mmioRd32(gV.smmu.va, gV.cbOff + 0x04u), ucIova, kVpuNumPipes);
    return true;
}

// ============================================================================
// Console Commands (`video ro|boot|off|status|vt on|vt status`)
// ============================================================================
__attribute__((noinline))
static void doVideoRo() {
    if (!gV.gcc.open(kGccBase, kGccSize) || !gV.smmu.open(kAppsSmmuBase, kAppsSmmuSize)) return;
    const uint32_t ahb  = mmioRd32(gV.gcc.va, kGccVideoAhbCbcr);
    const uint32_t axi0 = mmioRd32(gV.gcc.va, kGccVideoAxi0Cbcr);
    const uint32_t axi1 = mmioRd32(gV.gcc.va, kGccVideoAxi1Cbcr);
    const uint32_t xo   = mmioRd32(gV.gcc.va, kGccVideoXoCbcr);
    sm8845_usbcon_printf("\r\n[video] RO GCC: ahb=0x%08x axi0=0x%08x axi1=0x%08x xo=0x%08x\r\n", ahb, axi0, axi1, xo);
    void *fwH = nullptr;
    uint64_t fwSz = 0;
    const char *used = nullptr;
    int rc = openVideoFw(&fwH, &fwSz, &used);
    if (rc == 0) {
        opd2515_vfs_fw_close(fwH);
        sm8845_usbcon_printf("[video] RO FW: %s OK (%llu B)\r\n", used, (unsigned long long)fwSz);
    } else {
        sm8845_usbcon_printf("[video] RO FW: NOT FOUND (rc=%d)\r\n", rc);
    }
}

__attribute__((noinline))
static void doVideoBoot() {
    if (!setupPlatform()) {
        sm8845_usbcon_printf("\r\n[video] boot: setupPlatform FAILED (stage=%d)\r\n", native_video_stats[0]);
        return;
    }
    IOLockLock(gV.lock);
    int rc = qcom_iris_core_get(&gV.core);
    if (rc == 0) rc = qcom_iris_core_init(&gV.core);
    if (rc == 0) qcom_iris_core_put(&gV.core);
    const uint32_t fsr = mmioRd32(gV.smmu.va, gV.cbOff + 0x58u);
    sm8845_usbcon_printf("\r\n[video] QcomIris boot rc=%d state=%u irqs=%d CB%u_FSR=0x%x ver='%s'\r\n",
                         rc, static_cast<unsigned>(gV.core.state), native_video_stats[3],
                         gV.bank, fsr, gV.core.version);
    IOLockUnlock(gV.lock);
}

__attribute__((noinline))
static void doVideoOff() {
    if (!gV.ready) return;
    IOLockLock(gV.lock);
    qcom_iris_core_deinit(&gV.core);
    IOLockUnlock(gV.lock);
    sm8845_usbcon_printf("\r\n[video] QcomIris deinit OK (state=%u)\r\n", static_cast<unsigned>(gV.core.state));
}

__attribute__((noinline))
static void doVideoStatus() {
    const uint32_t fsr = (gV.ready && gV.smmu.va) ? mmioRd32(gV.smmu.va, gV.cbOff + 0x58u) : 0u;
    sm8845_usbcon_printf(
        "\r\n[video] status: ready=%u stage=%d CB%u(fsr=0x%x) core=%u powered=%u susp=%u irqs=%d "
        "bufs=%d allocFail=%d ver='%s'\r\n",
        gV.ready ? 1u : 0u, native_video_stats[0], gV.bank, fsr,
        static_cast<unsigned>(gV.core.state), gV.core.powered ? 1u : 0u, gV.core.suspended ? 1u : 0u,
        native_video_stats[3], native_video_stats[17], native_video_alloc[0], native_video_text);
    sm8845_usbcon_printf(
        "[video] vt: stage=%u opens=%u msgs=%u sent=%u drop=%u | media: open=%u close=%u srcChg=%u "
        "inQ=%u outQ=%u outDone=%u errBuf=%u fail=%u(last=0x%x) | host: sess=%u in=%u out=%u drop=%u skip=%u err=%u(stg=%u val=%d) unk=%u(0x%x) rep=%u\r\n",
        vt_paravirt_stage, vt_paravirt_opens, vt_paravirt_messages, vt_paravirt_sent, vt_paravirt_dropped,
        iris_media_stats[0], iris_media_stats[1], iris_media_stats[2],
        iris_media_stats[9], iris_media_stats[10], iris_media_stats[11], iris_media_stats[12],
        iris_media_stats[4], iris_media_stats[5],
        vt_host_sessions, vt_host_frames_in, vt_host_frames_out, vt_host_frames_dropped, vt_host_frames_skipped,
        vt_host_errors, vt_host_error_stage, vt_host_error_value, vt_host_unknown, vt_host_last_unknown, vt_host_replies);
    const uint32_t tc = vt_host_trace_count;
    if (tc > 0 && (vt_host_errors > 0 || native_video_fw_errors > 0)) {
        const uint32_t start = tc > 4 ? tc - 4 : 0;
        for (uint32_t i = start; i < tc; ++i)
            sm8845_usbcon_printf("[video] trace[%u]: %s\r\n", i, vt_host_trace[i % 64]);
        for (uint32_t i = 0; i < native_video_fw_errors && i < 6; ++i)
            sm8845_usbcon_printf("[video] fwerr[%u]: %s\r\n", i, native_video_fw_error[i]);
    }
}

__attribute__((noinline))
static void doVideoVtOn() {
    if (!setupPlatform()) {
        sm8845_usbcon_printf("\r\n[video] vt on: platform setup FAILED\r\n");
        return;
    }
    int rc = vt_paravirt_publish_now();
    sm8845_usbcon_printf("\r\n[video] vt publish rc=%d stage=%u (AppleVideoToolboxParavirtualizationDriver)\r\n",
                         rc, vt_paravirt_stage);
}

enum VideoCmd : uint32_t { kCmdNone = 0, kCmdRo = 1, kCmdBoot = 2, kCmdOff = 3, kCmdStatus = 4, kCmdVtOn = 5 };
static volatile uint32_t gPending = kCmdNone;
static volatile uint32_t gBusy    = 0u;

static void videoWorker(void *, wait_result_t) {
    const uint32_t cmd = __atomic_exchange_n(&gPending, kCmdNone, __ATOMIC_ACQ_REL);
    switch (cmd) {
    case kCmdRo:     doVideoRo();     break;
    case kCmdBoot:   doVideoBoot();   break;
    case kCmdOff:    doVideoOff();    break;
    case kCmdStatus: doVideoStatus(); break;
    case kCmdVtOn:   doVideoVtOn();   break;
    default: break;
    }
    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

static void dispatchVideo(uint32_t cmd) {
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        sm8845_usbcon_printf("\r\n[video] busy\r\n");
        return;
    }
    __atomic_store_n(&gPending, cmd, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(videoWorker, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
    else __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
}

static int parseVideoCmd(const char *line) {
    if (strcmp(line, "video ro") == 0)        { dispatchVideo(kCmdRo);     return 1; }
    if (strcmp(line, "video boot") == 0)      { dispatchVideo(kCmdBoot);   return 1; }
    if (strcmp(line, "video off") == 0)       { dispatchVideo(kCmdOff);    return 1; }
    if (strcmp(line, "video status") == 0 || strcmp(line, "video vt status") == 0) {
        dispatchVideo(kCmdStatus); return 1;
    }
    if (strcmp(line, "video vt on") == 0)     { dispatchVideo(kCmdVtOn);   return 1; }
    return 0;
}

static void videoBootInitThread(void *, wait_result_t) {
    // Wait briefly so Audio/WiFi/Touch SMMU banks settle before we pick a free CB in [8..77]
    IOSleep(8000);
    if (setupPlatform()) {
        (void)vt_paravirt_attach();
        if (vt_paravirt_stage == 2u) {
            IOLog("OPD2515-VIDEO: vt-paravirt=1 auto-published AppleVideoToolboxParavirtualizationDriver\n");
        }
    }
    thread_terminate(current_thread());
}

} // namespace

// ============================================================================
// QcomIrisDevice Interface (called by IrisMedia.cpp under QcomIrisDeviceLock)
// ============================================================================
bool QcomIrisDeviceReady(void) { return __atomic_load_n(&gV.ready, __ATOMIC_ACQUIRE); }
IOLock *QcomIrisDeviceLock(void) { return gV.lock; }
struct qcom_iris_core *QcomIrisDeviceCore(void) { return QcomIrisDeviceReady() ? &gV.core : nullptr; }

int QcomIrisDeviceAllocate(uint64_t bytes, QcomIrisBuffer *b) {
    *b = {};
    bytes = (bytes + 4095u) & ~UINT64_C(4095);
    const uint64_t limit = UINT64_C(1) << gV.mmu.arena.config.output_bits;
    IOBufferMemoryDescriptor *mem = (limit >= (UINT64_C(1) << 36))
        ? IOBufferMemoryDescriptor::inTaskWithOptions(
              kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPageable, bytes, 4096u)
        : IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
              kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), bytes, (limit - 1ULL) & ~UINT64_C(4095));
    auto refused = [&](int step, int res) {
        native_video_alloc[0] = native_video_alloc[0] + 1;
        native_video_alloc[1] = static_cast<int32_t>(bytes >> 12);
        native_video_alloc[2] = step;
        native_video_alloc[3] = res;
        native_video_alloc[4] = static_cast<int32_t>(gV.mmu.arena.config.output_bits);
    };
    if (!mem) { refused(1, 0); return -ENOMEM; }
    IOReturn wired = mem->prepare();
    if (wired != kIOReturnSuccess) { refused(2, static_cast<int>(wired)); mem->release(); return -ENOMEM; }
    bzero(mem->getBytesNoCopy(), static_cast<size_t>(bytes));
    uint32_t iova = 0;
    int rc = mapPrepared(mem, 0, bytes, 4096u, &iova);
    if (rc != 0) { refused(3, rc); mem->complete(); mem->release(); return rc; }
    *b = { mem, iova, 0, bytes, mem->getBytesNoCopy(), nullptr };
    native_video_stats[17] = native_video_stats[17] + 1;
    return 0;
}

int QcomIrisDeviceMap(IOMemoryDescriptor *memory, uint64_t offset, uint64_t length, QcomIrisBuffer *b) {
    *b = {};
    if (!memory || !length || offset + length > memory->getLength() || offset + length < offset) return -EINVAL;
    const uint64_t first = offset & ~UINT64_C(4095);
    const uint64_t end   = (offset + length + 4095u) & ~UINT64_C(4095);
    if (memory->prepare(kIODirectionInOut) != kIOReturnSuccess) return -ENOMEM;
    memory->retain();
    uint32_t iova = 0;
    const uint64_t mapEnd = (end > memory->getLength()) ? memory->getLength() : end;
    int rc = mapPrepared(memory, first, mapEnd, 4096u, &iova);
    if (rc != 0) { memory->complete(kIODirectionInOut); memory->release(); return rc; }
    *b = { memory, iova, first, end - first, nullptr, nullptr };
    native_video_stats[17] = native_video_stats[17] + 1;
    return 0;
}

void QcomIrisDeviceRelease(QcomIrisBuffer *b) {
    if (!b->memory) return;
    if (qcom_iris_mmu_unmap(&gV.mmu, b->iova, (b->bytes + 4095u) & ~UINT64_C(4095)) != 0) { *b = {}; return; }
    b->memory->complete(kIODirectionInOut);
    b->memory->release();
    native_video_stats[17] = native_video_stats[17] - 1;
    *b = {};
}

int QcomIrisDeviceSend(const void *message, uint32_t size) { return qcom_iris_core_send(&gV.core, message, size); }

bool QcomIrisDeviceWait(struct qcom_iris_session *s, unsigned ms) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!s->responded && s->state != QcomIrisError && mach_absolute_time() < deadline) {
        IOLockSleepDeadline(gV.lock, s, deadline, THREAD_UNINT);
    }
    return s->responded;
}

void QcomIrisDeviceSignal(struct qcom_iris_session *s) { IOLockWakeup(gV.lock, s, false); }

int QcomIrisDeviceAllocateInternal(uint32_t bytes, uint64_t *device_addr, void **handle) {
    auto *b = IOMallocType(QcomIrisBuffer);
    int rc = QcomIrisDeviceAllocate(bytes, b);
    if (rc != 0) { IOFreeType(b, QcomIrisBuffer); return rc; }
    *device_addr = b->iova;
    *handle = b;
    return 0;
}

void QcomIrisDeviceReleaseInternal(void *handle) {
    auto *b = static_cast<QcomIrisBuffer *>(handle);
    if (!b) return;
    QcomIrisDeviceRelease(b);
    IOFreeType(b, QcomIrisBuffer);
}

extern "C" void opd2515_video_get_hwmon(uint8_t *outReady, uint8_t *outPowered, uint8_t *outSuspended,
                                        uint32_t *outDecSessions, uint32_t *outEncSessions,
                                        uint64_t *outFramesOut, uint64_t *outErrors, uint32_t *outCbFsr) {
    if (outReady) *outReady = gV.ready ? 1u : 0u;
    if (outPowered) *outPowered = gV.core.powered ? 1u : 0u;
    if (outSuspended) *outSuspended = gV.core.suspended ? 1u : 0u;
    uint32_t dec = 0u, enc = 0u;
    if (gV.ready && gV.lock && IOLockTryLock(gV.lock)) {
        for (unsigned i = 0u; i < QcomIrisMaxSessions; ++i) {
            struct qcom_iris_session *s = gV.core.sessions[i];
            if (s) {
                if (s->encoder) enc++;
                else dec++;
            }
        }
        IOLockUnlock(gV.lock);
    } else if (gV.ready && gV.core.usage > 0u) {
        dec = static_cast<uint32_t>(gV.core.usage);
    }
    if (outDecSessions) *outDecSessions = dec;
    if (outEncSessions) *outEncSessions = enc;
    if (outFramesOut) *outFramesOut = vt_host_frames_out;
    if (outErrors) *outErrors = vt_host_errors;
    if (outCbFsr) *outCbFsr = (gV.ready && gV.smmu.va) ? mmioRd32(gV.smmu.va, gV.cbOff + 0x58u) : 0xffffffffu;
}

extern "C" void opd2515_video_init(void) {
    sm8845_usbcon_register_cmd(parseVideoCmd);
    thread_t th = nullptr;
    if (kernel_thread_start(videoBootInitThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
    IOLog("OPD2515-VIDEO: Iris4 QcomIris + VideoToolbox paravirt registered (cmds: video ro|boot|off|status|vt on)\n");
}
