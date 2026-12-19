// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P) Stage 5B: Goodix GT9966 Touch Bring-up.
//
// Boot args:
//   touchprobe=1 : Strictly Read-Only hardware survey (ZERO MMIO writes).
//   touchprobe=2 : RO survey + power L4B_E0(1.8V)/L9B_E0(2.96V) via RPMh + GCC S4 clock
//                  + TLMM SPI4/IRQ/RESET + apps-smmu CB79/SID 0xa3 bypass + GeniSpi SE-DMA
//                  loopback + Goodix GT9966 SPI chip ID / ic_info / live coordinate thread.
//
// All physical addresses verified on live OPD2515 (capture/live.dts + Boot #34):
//   - GCC:            0x00100000 (vote1=0x52008, m_ahb=0x23140, s_ahb=0x23144,
//                     core=0x23148, core2x=0x2315c, s4=0x183cc, s4_rcg=0x183dc)
//   - QUPv3_1 wrap:   0x00ac0000 (0x2000), hw_ver=0x40030000, SMMU SID 0xa3
//   - QUPv3_1 SE4:    0x00a90000 (0x4000), proto=1(SPI), if_dis=1 (SE-DMA)
//   - TLMM:           0x0f100000 (0x0f000000 + REG_BASE 0x100000), stride 0x1000
//                     SPI4: gpio48(MISO), gpio49(MOSI), gpio50(CLK), gpio51(CS), func=1
//                     Touch: gpio55(IRQ), gpio161(RESET)
//   - apps-smmu:      0x15000000 (0xd0000), cb=80 (CB79 bypass), smrg=128 (free0=5)
//   - apps_rsc drv-2: 0x18920000 (0x10000), v4.3 (v3 layout), tcs_offset=0xd00, stride=672
//   - cmd-db:         0x81c60000 (0x20000): L4B_E0=0x40700 (vddi), L9B_E0=0x41400 (avdd)

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSSharedPtr.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Opd2515TouchProto.h"
#include "Opd2515TouchHbp.h"
#include "Opd2515StylusProto.h"

extern "C" {
#include "GeniSpi.h"
}

extern "C" {
void opd2515_touch_hid_start(void);
void opd2515_touch_hid_set_mode(uint32_t mode); // 1=touch, 2=mouse, 3=both, 4=trackpad
uint32_t opd2515_touch_hid_get_mode(void);
void opd2515_touch_hid_tick(void);
void opd2515_touch_hid_print_status(void);
void opd2515_touch_hid_print_gesture_status(void);
void opd2515_touch_hid_get_kbd_perf(uint32_t *p50Us, uint32_t *p95Us, uint32_t *cnt);
void opd2515_touch_hid_sim_gesture(uint32_t kind);
void opd2515_touch_hid_dump_ioreg(void);
void opd2515_touch_hid_sync_uuid(void);
void opd2515_touch_hid_inject_tap(int32_t x, int32_t y);
void opd2515_touch_hid_inject_move(int32_t x, int32_t y);
void opd2515_touch_hid_inject_dblclick(int32_t x, int32_t y);
void opd2515_touch_hid_inject_rclick(int32_t x, int32_t y);
void opd2515_touch_hid_inject_drag(int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t durMs);
void opd2515_touch_hid_inject_drag2(int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t durMs);
void opd2515_touch_hid_inject_pinch(int32_t cx, int32_t cy, int32_t r1, int32_t r2, uint32_t durMs);
void opd2515_touch_hid_inject_hold(int32_t x, int32_t y, uint32_t durMs);
void opd2515_touch_hid_inject_scroll(int32_t x, int32_t y, int32_t dy, uint32_t steps, uint32_t durMs);
void opd2515_touch_hid_inject_frame(uint32_t flags, uint32_t n, const int32_t *ids, const int32_t *xs, const int32_t *ys);
void opd2515_touch_hid_inject_multi(uint32_t flags, uint32_t durMs, uint32_t n,
                                    const int32_t *ids,
                                    const int32_t *x0, const int32_t *y0,
                                    const int32_t *x1, const int32_t *y1);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
extern volatile uint32_t native_legacy_stage;
extern volatile uint32_t native_legacy_retirement_calls;

volatile uint32_t opd2515_touch_seq = 0;
volatile uint32_t opd2515_touch_count = 0;
volatile int32_t  opd2515_touch_x[10] = {};
volatile int32_t  opd2515_touch_y[10] = {};
volatile int32_t  opd2515_touch_id[10] = {};
volatile int32_t  opd2515_touch_w[10] = {};
volatile uint8_t  opd2515_touch_ew[10] = {};
volatile uint8_t  opd2515_touch_eh[10] = {};
volatile uint32_t opd2515_touch_cancel_mask = 0u;
volatile uint32_t opd2515_touch_rotation = 0u;
volatile uint64_t opd2515_touch_capture_abs = 0;
volatile uint32_t opd2515_touch_max_x = 1680;
volatile uint32_t opd2515_touch_max_y = 2520;
static volatile uint32_t gTouchSleeping = 0;
void opd2515_touch_set_sleep(int sleep) {
    __atomic_store_n(&gTouchSleeping, sleep ? 1u : 0u, __ATOMIC_RELEASE);
}
static void (*volatile gTouchHidSink)(void *) = nullptr;
static void *volatile gTouchHidCtx = nullptr;
void opd2515_touch_set_sink(void (*sink)(void *), void *ctx) {
    gTouchHidCtx = ctx;
    __atomic_store_n(&gTouchHidSink, sink, __ATOMIC_RELEASE);
}
}

namespace {

constexpr uint64_t kGccPhys       = 0x00100000ULL;
constexpr uint64_t kQupWrap1Phys  = 0x00ac0000ULL;
constexpr uint64_t kQupSe4Phys    = 0x00a90000ULL;
constexpr uint64_t kTlmmPhys      = 0x0f100000ULL;
constexpr uint64_t kAppsSmmuPhys  = 0x15000000ULL;
constexpr uint64_t kAppsSmmuSize  = 0x000d0000ULL;
constexpr uint64_t kAppsRscDrv2   = 0x18920000ULL;
constexpr uint64_t kCmdDbPhys     = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize     = 0x00020000ULL;

constexpr uint32_t kTlmmStride    = 0x1000u;
constexpr uint32_t kCmdDbMagic    = 0x0c0330dbu;
constexpr uint16_t kQup1SmmuSid   = 0x00a3u;
constexpr size_t   kDmaHalfBytes  = 16 * 1024;

// Goodix Berlin-D (GT9966) SPI protocol constants (from Linux goodix_berlin_spi / core)
constexpr uint8_t  kGoodixSpiWriteFlag   = 0xF0;
constexpr uint8_t  kGoodixSpiReadFlag    = 0xF1;
constexpr uint32_t kGoodixBootOptAddr    = 0x10000u;
constexpr uint32_t kGoodixFwVerAddrD     = 0x10014u;
constexpr uint32_t kGoodixIcInfoAddrD    = 0x10070u;
constexpr uint32_t kGoodixFwVerAddrA     = 0x1000Cu;
constexpr uint32_t kGoodixIcInfoAddrA    = 0x10068u;

struct __attribute__((packed)) GoodixFwVersion {
    uint8_t  rom_pid[6];
    uint8_t  rom_vid[3];
    uint8_t  rom_vid_reserved;
    uint8_t  patch_pid[8];
    uint8_t  patch_vid[4];
    uint8_t  patch_vid_reserved;
    uint8_t  sensor_id;
    uint8_t  reserved[2];
    uint16_t checksum;
};

struct __attribute__((packed)) GoodixIcInfoVersion {
    uint8_t  info_customer_id;
    uint8_t  info_version_id;
    uint8_t  ic_die_id;
    uint8_t  ic_version_id;
    uint32_t config_id;
    uint8_t  config_version;
    uint8_t  frame_data_customer_id;
    uint8_t  frame_data_version_id;
    uint8_t  touch_data_customer_id;
    uint8_t  touch_data_version_id;
    uint8_t  reserved[3];
};

struct __attribute__((packed)) GoodixIcInfoFeature {
    uint16_t freqhop_feature;
    uint16_t calibration_feature;
    uint16_t gesture_feature;
    uint16_t side_touch_feature;
    uint16_t stylus_feature;
};

struct __attribute__((packed)) GoodixIcInfoMisc {
    uint32_t cmd_addr;
    uint16_t cmd_max_len;
    uint32_t cmd_reply_addr;
    uint16_t cmd_reply_len;
    uint32_t fw_state_addr;
    uint16_t fw_state_len;
    uint32_t fw_buffer_addr;
    uint16_t fw_buffer_max_len;
    uint32_t frame_data_addr;
    uint16_t frame_data_head_len;
    uint16_t fw_attr_len;
    uint16_t fw_log_len;
    uint8_t  pack_max_num;
    uint8_t  pack_compress_version;
    uint16_t stylus_struct_len;
    uint16_t mutual_struct_len;
    uint16_t self_struct_len;
    uint16_t noise_struct_len;
    uint32_t touch_data_addr;
    uint16_t touch_data_head_len;
    uint16_t point_struct_len;
};

struct Region {
    OSSharedPtr<IOMemoryMap> map;
    uintptr_t va = 0;

    bool open(uint64_t phys, uint64_t len) {
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, len);
        if (!mem) return false;
        map = OSSharedPtr<IOMemoryMap>(mem->map(kIOMapAnywhere | kIOMapInhibitCache), OSNoRetain);
        mem->release();
        va = map ? static_cast<uintptr_t>(map->getVirtualAddress()) : 0;
        return va != 0;
    }

    uint32_t rd32(uint32_t off) const {
        uint32_t v;
        uintptr_t addr = va + off;
        // Explicit non-writeback ldr guarantees ESR_EL2.ISV=1 for Gunyah-trapped MMIO (apps-smmu).
        __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
        return v;
    }

    void wr32(uint32_t off, uint32_t v) const {
        uintptr_t addr = va + off;
        __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
    }
};

uint16_t le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t le32(const uint8_t *p) {
    return static_cast<uint32_t>(le16(p)) | (static_cast<uint32_t>(le16(p + 2)) << 16);
}

void cmdDbCopy(void *dst, const volatile uint8_t *src, size_t n) {
    uint8_t *d = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i) d[i] = src[i];
}

void cacheRange(void *p, size_t len, int op) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    size_t line = 4u << ((ctr >> 16) & 15u);
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1u);
    uintptr_t end = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < end; a += line) {
        if (op == 0) __asm__ volatile("dc cvac, %0" :: "r"(a) : "memory");
        else if (op == 1) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
        else __asm__ volatile("dc ivac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

void dmaClean(void *, void *p, size_t len)      { cacheRange(p, len, 0); }
void dmaCleanInval(void *, void *p, size_t len) { cacheRange(p, len, 1); }
void dmaInval(void *, void *p, size_t len)      { cacheRange(p, len, 2); }

uint32_t geniIoRd(void *ctx, uint32_t reg) {
    uint32_t v;
    uintptr_t addr = reinterpret_cast<uintptr_t>(ctx) + reg;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

void geniIoWr(void *ctx, uint32_t reg, uint32_t v) {
    uintptr_t addr = reinterpret_cast<uintptr_t>(ctx) + reg;
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

static volatile uint32_t gSpiSleepUs      = 250u;  // 0=cntpct_el0 spin, 50..2000=tail sleep during frame DMA
static volatile uint32_t gSpiFirstSleepUs = 2000u; // first-poll sleep when >=2KB @ >=9.6MHz (0=use gSpiSleepUs)
static volatile uint32_t gInFrameDma      = 0u;    // 1 only while touchBringupThread executes full-frame geni_spi_transfer
static volatile uint32_t gFrameDmaSleeps  = 0u;    // cap so error recovery never sleeps past 64 polls
static volatile uint32_t gFrameDmaFirstUs = 0u;    // active first-poll sleep for current transfer

void geniDelayUs(void *, unsigned us) {
    if (us <= 50u && __atomic_load_n(&gInFrameDma, __ATOMIC_RELAXED) != 0u) {
        const uint32_t slp = __atomic_load_n(&gSpiSleepUs, __ATOMIC_RELAXED);
        if (slp >= 50u) {
            const uint32_t n = __atomic_load_n(&gFrameDmaSleeps, __ATOMIC_RELAXED);
            if (n < 64u) {
                __atomic_store_n(&gFrameDmaSleeps, n + 1u, __ATOMIC_RELAXED);
                const uint32_t firstUs = (n == 0u) ? __atomic_load_n(&gFrameDmaFirstUs, __ATOMIC_RELAXED) : 0u;
                const uint32_t useUs = (firstUs >= 50u) ? firstUs : slp;
                uint64_t stepAbs = 0ULL;
                nanoseconds_to_absolutetime(static_cast<uint64_t>(useUs) * 1000ULL, &stepAbs);
                clock_delay_until(mach_absolute_time() + stepAbs);
                return;
            }
        }
    }
    if (us > 50) { IODelay(us); return; }
    uint64_t freq = 0, start = 0, now = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(start));
    uint64_t ticks = ((freq ? freq : 19200000ULL) * us) / 1000000ULL + 1ULL;
    do { __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now)); } while (now - start < ticks);
}

uint64_t srcHz(unsigned sel) {
    if (sel == 0) return 19200000ULL;
    if (sel == 1) return 600000000ULL;
    if (sel == 6) return 300000000ULL;
    return 0;
}

uint64_t dfsLevelHz(uint32_t cfg, uint32_t mreg, uint32_t nreg) {
    unsigned src = (cfg >> 8) & 7u;
    unsigned mode = (cfg >> 12) & 3u;
    unsigned hid = cfg & 0x1fu;
    uint64_t rate = srcHz(src);
    if (!rate) return 0;
    if (hid) rate = (rate * 2ULL) / (hid + 1u);
    if (mode) {
        uint32_t m = mreg & 0xffffu;
        uint32_t n = ((~nreg) & 0xffffu) + m;
        if (n) rate = (rate * m) / n;
    }
    return rate;
}

bool nameContainsCI(const char *name8, const char *needle) {
    size_t nlen = strlen(needle);
    for (size_t i = 0; i < 8 && name8[i]; ++i) {
        size_t j = 0;
        while (j < nlen && (i + j) < 8 && name8[i + j]) {
            char a = name8[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
            if (a != b) break;
            ++j;
        }
        if (j == nlen) return true;
    }
    return false;
}

void dumpTlmmPin(const char *label, uint32_t gpio, bool dumpIntr) {
    Region r;
    if (!r.open(kTlmmPhys + static_cast<uint64_t>(gpio) * kTlmmStride, 0x1000)) {
        IOLog("OPD2515-TOUCH: TLMM gpio%u (%s): map failed\n", gpio, label);
        return;
    }
    uint32_t ctl = r.rd32(0x00);
    uint32_t io  = r.rd32(0x04);
    unsigned pull = ctl & 3u;
    unsigned func = (ctl >> 2) & 0xfu;
    unsigned drv  = (ctl >> 6) & 7u;
    unsigned oe   = (ctl >> 9) & 1u;
    unsigned in   = io & 1u;
    unsigned out  = (io >> 1) & 1u;
    if (dumpIntr) {
        uint32_t icfg = r.rd32(0x08);
        uint32_t ist  = r.rd32(0x0c);
        IOLog("OPD2515-TOUCH: TLMM gpio%u (%s): ctl=0x%08x(func=%u drv=%umA pull=%u oe=%u) io=0x%x(in=%u out=%u) icfg=0x%08x ist=0x%x\n",
              gpio, label, ctl, func, (drv + 1u) * 2u, pull, oe, io, in, out, icfg, ist);
    } else {
        IOLog("OPD2515-TOUCH: TLMM gpio%u (%s): ctl=0x%08x(func=%u drv=%umA pull=%u oe=%u) io=0x%x(in=%u out=%u)\n",
              gpio, label, ctl, func, (drv + 1u) * 2u, pull, oe, io, in, out);
    }
}

void dumpGccAndQup() {
    Region gccLow, gccS4, gccHalt, gccVote;
    if (!gccLow.open(kGccPhys + 0x00000, 0x1000) ||
        !gccS4.open(kGccPhys + 0x18000, 0x1000) ||
        !gccHalt.open(kGccPhys + 0x23000, 0x1000) ||
        !gccVote.open(kGccPhys + 0x52000, 0x1000)) {
        IOLog("OPD2515-TOUCH: GCC map failed\n");
        return;
    }
    uint32_t gpll0Mode = gccLow.rd32(0x000);
    uint32_t vote1     = gccVote.rd32(0x008);
    uint32_t gpllVote  = gccVote.rd32(0x018);
    IOLog("OPD2515-TOUCH: GCC gpll0_mode=0x%08x gpll_vote=0x%08x vote1(0x52008)=0x%08x (w1 bits: c2x=%u c=%u mahb=%u sahb=%u s4=%u)\n",
          gpll0Mode, gpllVote, vote1,
          (vote1 >> 18) & 1u, (vote1 >> 19) & 1u, (vote1 >> 20) & 1u, (vote1 >> 21) & 1u, (vote1 >> 26) & 1u);

    uint32_t c23140 = gccHalt.rd32(0x140);
    uint32_t c23144 = gccHalt.rd32(0x144);
    uint32_t c23148 = gccHalt.rd32(0x148);
    uint32_t c2315c = gccHalt.rd32(0x15c);
    uint32_t s183cc = gccS4.rd32(0x3cc);
    IOLog("OPD2515-TOUCH: GCC wrap1 CBCRs: m_ahb=0x%08x s_ahb=0x%08x core=0x%08x core2x=0x%08x s4=0x%08x\n",
          c23140, c23144, c23148, c2315c, s183cc);

    uint32_t dfsr = gccS4.rd32(0x3dc + 0x14);
    IOLog("OPD2515-TOUCH: GCC s4 RCG @0x183dc: dfsr=0x%08x(en=%u lvl=%u) DFS[0..7]=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu kHz\n",
          dfsr, dfsr & 1u, (dfsr >> 1) & 0xfu,
          static_cast<unsigned long long>(dfsLevelHz(gccS4.rd32(0x3dc + 0x1c + 0),  gccS4.rd32(0x3dc + 0x5c + 0),  gccS4.rd32(0x3dc + 0x9c + 0))  / 1000ULL),
          static_cast<unsigned long long>(dfsLevelHz(gccS4.rd32(0x3dc + 0x1c + 4),  gccS4.rd32(0x3dc + 0x5c + 4),  gccS4.rd32(0x3dc + 0x9c + 4))  / 1000ULL),
          static_cast<unsigned long long>(dfsLevelHz(gccS4.rd32(0x3dc + 0x1c + 8),  gccS4.rd32(0x3dc + 0x5c + 8),  gccS4.rd32(0x3dc + 0x9c + 8))  / 1000ULL),
          static_cast<unsigned long long>(dfsLevelHz(gccS4.rd32(0x3dc + 0x1c + 12), gccS4.rd32(0x3dc + 0x5c + 12), gccS4.rd32(0x3dc + 0x9c + 12)) / 1000ULL),
          static_cast<unsigned long long>(dfsLevelHz(gccS4.rd32(0x3dc + 0x1c + 16), gccS4.rd32(0x3dc + 0x5c + 16), gccS4.rd32(0x3dc + 0x9c + 16)) / 1000ULL),
          static_cast<unsigned long long>(dfsLevelHz(gccS4.rd32(0x3dc + 0x1c + 20), gccS4.rd32(0x3dc + 0x5c + 20), gccS4.rd32(0x3dc + 0x9c + 20)) / 1000ULL),
          static_cast<unsigned long long>(dfsLevelHz(gccS4.rd32(0x3dc + 0x1c + 24), gccS4.rd32(0x3dc + 0x5c + 24), gccS4.rd32(0x3dc + 0x9c + 24)) / 1000ULL),
          static_cast<unsigned long long>(dfsLevelHz(gccS4.rd32(0x3dc + 0x1c + 28), gccS4.rd32(0x3dc + 0x5c + 28), gccS4.rd32(0x3dc + 0x9c + 28)) / 1000ULL));

    bool mahbOn = (c23140 != 0) && ((c23140 & (1u << 31)) == 0);
    bool sahbOn = (c23144 != 0) && ((c23144 & (1u << 31)) == 0);
    if (mahbOn && sahbOn) {
        Region wrap, se;
        if (wrap.open(kQupWrap1Phys, 0x2000) && se.open(kQupSe4Phys, 0x4000)) {
            uint32_t hwVer = wrap.rd32(0x004);
            uint32_t fwRev = se.rd32(0x068);
            uint32_t ifDis = se.rd32(0x064);
            uint32_t gStat = se.rd32(0x040);
            uint32_t hwP0  = se.rd32(0xe24);
            IOLog("OPD2515-TOUCH: QUP1/SE4 (AHB ON): hw_ver=0x%08x fw=0x%08x(proto=%u) if_dis=0x%x status=0x%x hwp0=0x%08x\n",
                  hwVer, fwRev, (fwRev >> 8) & 0xffu, ifDis, gStat, hwP0);
        }
    } else {
        IOLog("OPD2515-TOUCH: QUP1 AHB clocks OFF — skipping QUP MMIO read safely\n");
    }
}

uint32_t findCmdDbAddr(const char *target) {
    Region db;
    if (!db.open(kCmdDbPhys, kCmdDbSize)) return 0;
    const volatile uint8_t *p = reinterpret_cast<const volatile uint8_t *>(db.va);
    uint8_t hdr[8] = {};
    cmdDbCopy(hdr, p, 8);
    if (le32(hdr + 4) != kCmdDbMagic) return 0;
    for (unsigned s = 0; s < 8; ++s) {
        uint8_t sl[16] = {};
        cmdDbCopy(sl, p + 8 + 16 * s, 16);
        uint16_t sid = le16(sl + 0);
        if (!sid) break;
        size_t heads = 144u + le16(sl + 2);
        size_t cnt   = le16(sl + 6);
        if (cnt > 512 || heads + cnt * 24u > kCmdDbSize) continue;
        for (size_t e = 0; e < cnt; ++e) {
            uint8_t ent[24] = {};
            cmdDbCopy(ent, p + heads + 24u * e, 24);
            char id[9];
            memcpy(id, ent, 8);
            id[8] = 0;
            if (strcmp(id, target) == 0) return le32(ent + 16);
        }
    }
    return 0;
}

void dumpCmdDbAndRsc() {
    Region db;
    if (db.open(kCmdDbPhys, kCmdDbSize)) {
        const volatile uint8_t *p = reinterpret_cast<const volatile uint8_t *>(db.va);
        uint8_t hdr[8] = {};
        cmdDbCopy(hdr, p, 8);
        uint32_t ver   = le32(hdr + 0);
        uint32_t magic = le32(hdr + 4);
        IOLog("OPD2515-TOUCH: cmd-db @0x%llx: ver=%u magic=0x%08x (%s)\n",
              static_cast<unsigned long long>(kCmdDbPhys), ver, magic, magic == kCmdDbMagic ? "OK" : "BAD");
        if (magic == kCmdDbMagic) {
            for (unsigned s = 0; s < 8; ++s) {
                uint8_t sl[16] = {};
                cmdDbCopy(sl, p + 8 + 16 * s, 16);
                uint16_t sid = le16(sl + 0);
                if (!sid) break;
                size_t heads = 144u + le16(sl + 2);
                size_t cnt   = le16(sl + 6);
                if (cnt > 512 || heads + cnt * 24u > kCmdDbSize) continue;
                for (size_t e = 0; e < cnt; ++e) {
                    uint8_t ent[24] = {};
                    cmdDbCopy(ent, p + heads + 24u * e, 24);
                    char id[9];
                    memcpy(id, ent, 8);
                    id[8] = 0;
                    if (strcmp(id, "L9B_E0") == 0 || strcmp(id, "L4B_E0") == 0 ||
                        strcmp(id, "QUP1") == 0 || nameContainsCI(id, "clk") || nameContainsCI(id, "bb")) {
                        IOLog("OPD2515-TOUCH:   cmd-db [%u] '%s' addr=0x%05x\n", sid, id, le32(ent + 16));
                    }
                }
            }
        }
    }
    Region rsc;
    if (rsc.open(kAppsRscDrv2, 0x2000)) {
        IOLog("OPD2515-TOUCH: apps_rsc drv-2: r0=0x%08x r4=0x%08x drv_id=0x%08x\n",
              rsc.rd32(0x000), rsc.rd32(0x004), rsc.rd32(0x00c));
    }
}

void dumpSmmuSid() {
    Region smmu;
    if (!smmu.open(kAppsSmmuPhys, 0x10000)) return;
    uint32_t idr0 = smmu.rd32(0x020);
    uint32_t idr1 = smmu.rd32(0x024);
    uint32_t idr2 = smmu.rd32(0x028);
    unsigned numSmrg = idr0 & 0xffu;
    if (numSmrg > 128) numSmrg = 128;
    int firstFree = -1;
    unsigned matches = 0, used = 0;
    for (unsigned i = 0; i < numSmrg; ++i) {
        uint32_t smr = smmu.rd32(0x800 + 4u * i);
        if ((smr & (1u << 31)) == 0) { if (firstFree < 0) firstFree = static_cast<int>(i); continue; }
        ++used;
        uint32_t id = smr & 0x7fffu, mask = (smr >> 16) & 0x7fffu;
        if (((kQup1SmmuSid ^ id) & ~mask) == 0) ++matches;
    }
    IOLog("OPD2515-TOUCH: apps-smmu IDR0=0x%08x IDR1=0x%08x IDR2=0x%08x (used=%u free0=%d cb=%u sidA3=%u)\n",
          idr0, idr1, idr2, used, firstFree, idr1 & 0xffu, matches);
}

// ============================================================================
// Stage 5B.2: RPMh VRM LDO enable, SMMU safe bypass bank, GeniSpi SE-DMA, GT9966
// ============================================================================

bool rpmhSendActiveTcs2(const Region &rsc, uint32_t addr, uint32_t val, uint32_t *outCmdStat) {
    // apps_rsc drv-2 v4.3 uses RSC v3 register layout (verified from rpmh-rsc.c + Boot #34):
    //   tcs_base = 0xd00, tcs_stride = 672 (0x2a0), tcs = 2 (active TCS #2)
    constexpr uint32_t kTcsBase   = 0xd00u;
    constexpr uint32_t kTcsId     = 2u;
    constexpr uint32_t kTcsStride = 672u;
    constexpr uint32_t kBase      = kTcsBase + kTcsStride * kTcsId;
    constexpr uint32_t kIrqStat   = kTcsBase + 0x04u;
    constexpr uint32_t kIrqClr    = kTcsBase + 0x08u;
    constexpr uint32_t kWaitCmpl  = kBase + 0x20u;
    constexpr uint32_t kControl   = kBase + 0x24u;
    constexpr uint32_t kStatus    = kBase + 0x28u;
    constexpr uint32_t kCmdEn     = kBase + 0x2cu;
    constexpr uint32_t kMsgId     = kBase + 0x34u;
    constexpr uint32_t kCmdAddr   = kBase + 0x38u;
    constexpr uint32_t kCmdData   = kBase + 0x3cu;
    constexpr uint32_t kCmdStat   = kBase + 0x40u;
    constexpr uint32_t kMsgWriteResp = 8u | (1u << 8) | (1u << 16);

    rsc.wr32(kControl, 0);
    rsc.wr32(kIrqClr, 1u << kTcsId);
    rsc.wr32(kMsgId, kMsgWriteResp);
    rsc.wr32(kCmdAddr, addr);
    rsc.wr32(kCmdData, val);
    rsc.wr32(kWaitCmpl, 1u);
    rsc.wr32(kCmdEn, 1u);
    rsc.wr32(kControl, 1u << 16);                  // ACTIVE_MODE
    rsc.wr32(kControl, (1u << 16) | (1u << 24));   // ACTIVE_MODE | TRIGGER

    bool done = false;
    for (unsigned i = 0; i < 200; ++i) {
        if ((rsc.rd32(kIrqStat) & (1u << kTcsId)) != 0 || (rsc.rd32(kStatus) & 1u) != 0) {
            done = true;
            break;
        }
        IODelay(50);
    }
    if (outCmdStat) *outCmdStat = rsc.rd32(kCmdStat);
    rsc.wr32(kIrqClr, 1u << kTcsId);
    rsc.wr32(kControl, 0);
    rsc.wr32(kCmdEn, 0);
    return done;
}

bool enableTouchRails(uint32_t vddiAddr, uint32_t avddAddr) {
    Region rsc;
    if (!rsc.open(kAppsRscDrv2, 0x2000)) {
        IOLog("OPD2515-TOUCH: RPMh apps_rsc map failed\n");
        return false;
    }
    uint32_t st = 0;
    auto setRail = [&](const char *name, uint32_t base, uint32_t mv) -> bool {
        bool ok1 = rpmhSendActiveTcs2(rsc, base + 8u, 7u, &st); // HPM mode
        bool ok2 = rpmhSendActiveTcs2(rsc, base + 0u, mv, &st); // voltage in mV
        bool ok3 = rpmhSendActiveTcs2(rsc, base + 4u, 1u, &st); // enable
        IOLog("OPD2515-TOUCH: RPMh %s (0x%05x) %umV HPM+EN -> ok=%u/%u/%u cmd_stat=0x%x\n",
              name, base, mv, ok1 ? 1u : 0u, ok2 ? 1u : 0u, ok3 ? 1u : 0u, st);
        return ok1 && ok2 && ok3;
    };
    // Goodix Berlin power-on sequence: VDDIO (1.8V) first -> 5ms -> AVDD (2.96V) -> 15ms
    if (!setRail("L4B_E0(vddi)", vddiAddr, 1800)) return false;
    IOSleep(5);
    if (!setRail("L9B_E0(avdd)", avddAddr, 2960)) return false;
    // Also enable bb_clk4 if present in cmd-db (live.dts goodix_gt9966@0: clocks = <&rpmhcc 0x11> "bb_clk4")
    const char *clkNames[] = { "lnbbclka4", "clka9", "bbclka4", "lnbbclk4" };
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t caddr = findCmdDbAddr(clkNames[i]);
        if (caddr) {
            bool cok = rpmhSendActiveTcs2(rsc, caddr + 4u, 1u, &st);
            IOLog("OPD2515-TOUCH: RPMh %s (0x%05x) clk EN -> ok=%u cmd_stat=0x%x\n",
                  clkNames[i], caddr, cok ? 1u : 0u, st);
            break;
        }
    }
    IOSleep(15);
    return true;
}

bool configureSmmuBypassForQup1(uint64_t dmaPhys, size_t dmaBytes) {
    Region smmu;
    if (!smmu.open(kAppsSmmuPhys, kAppsSmmuSize)) {
        IOLog("OPD2515-TOUCH: SMMU map failed\n");
        return false;
    }
    uint32_t idr0 = smmu.rd32(0x020);
    uint32_t idr1 = smmu.rd32(0x024);
    uint32_t idr2 = smmu.rd32(0x028);
    unsigned numSmrg = idr0 & 0xffu;
    unsigned numCb   = idr1 & 0xffu;
    unsigned numPg   = 1u << (((idr1 >> 28) & 7u) + 1u);
    if (numSmrg > 128) numSmrg = 128;
    if ((idr1 >> 31) || numCb < 2 || (numPg + numCb) * 4096u > kAppsSmmuSize) {
        IOLog("OPD2515-TOUCH: SMMU unexpected geometry IDR1=0x%08x\n", idr1);
        return false;
    }
    // Check 36-bit DMA address bound (IDR2 IAS/OAS = 1 -> 36 bits = 64 GiB)
    if (dmaPhys + dmaBytes > (1ULL << 36)) {
        IOLog("OPD2515-TOUCH: DMA phys 0x%llx exceeds 36-bit SMMU width\n", static_cast<unsigned long long>(dmaPhys));
        return false;
    }

    // Use last context bank (CB79) as shared bypass bank (SCTLR=0, CBA2R=1, CBAR=0x10000).
    // NEVER write S2CR TYPE=BYPASS (0x10000); always use TYPE=TRANSLATE (0) -> CB79!
    unsigned bank = numCb - 1u;
    unsigned cbOff = (numPg + bank) * 4096u;
    int slot = -1;
    bool reuse = false;
    for (unsigned i = 0; i < numSmrg; ++i) {
        uint32_t smr = smmu.rd32(0x800u + 4u * i);
        if ((smr & 0x80000000u) == 0) {
            if (slot < 0) slot = static_cast<int>(i);
            continue;
        }
        uint32_t s2cr = smmu.rd32(0xc00u + 4u * i);
        uint32_t id   = smr & 0x7fffu;
        uint32_t mask = (smr >> 16) & 0x7fffu;
        if (((kQup1SmmuSid ^ id) & ~mask) == 0) {
            if (mask == 0 && ((s2cr >> 16) & 3u) == 0 && (s2cr & 0xffu) == bank) {
                slot = static_cast<int>(i);
                reuse = true;
                break;
            }
            IOLog("OPD2515-TOUCH: SMMU conflicting mapping slot=%u SMR=0x%08x S2CR=0x%08x\n", i, smr, s2cr);
            return false;
        }
    }
    if (slot < 0) {
        IOLog("OPD2515-TOUCH: SMMU no free SMR slot\n");
        return false;
    }

    uint32_t sctlr = smmu.rd32(cbOff);
    uint32_t cbar  = smmu.rd32(0x1000u + 4u * bank);
    uint32_t cba2r = smmu.rd32(0x1800u + 4u * bank);
    if ((sctlr & 1u) != 0) {
        IOLog("OPD2515-TOUCH: SMMU CB%u already enabled (SCTLR=0x%08x)\n", bank, sctlr);
        return false;
    }
    if (!(sctlr == 0 && cbar == 0x10000u && cba2r == 1u)) {
        smmu.wr32(cbOff, 0);
        smmu.wr32(0x1800u + 4u * bank, 1u);
        smmu.wr32(0x1000u + 4u * bank, 0x10000u);
    }
    if (smmu.rd32(cbOff) != 0 || smmu.rd32(0x1800u + 4u * bank) != 1u || smmu.rd32(0x1000u + 4u * bank) != 0x10000u) {
        IOLog("OPD2515-TOUCH: SMMU CB%u readback mismatch\n", bank);
        return false;
    }
    if (!reuse) {
        smmu.wr32(0xc00u + 4u * static_cast<unsigned>(slot), bank);
        if (smmu.rd32(0xc00u + 4u * static_cast<unsigned>(slot)) != bank) {
            IOLog("OPD2515-TOUCH: SMMU S2CR[%d] readback mismatch\n", slot);
            return false;
        }
        smmu.wr32(0x800u + 4u * static_cast<unsigned>(slot), 0x80000000u | kQup1SmmuSid);
    }
    uint32_t smrRb = smmu.rd32(0x800u + 4u * static_cast<unsigned>(slot));
    uint32_t s2crRb = smmu.rd32(0xc00u + 4u * static_cast<unsigned>(slot));
    IOLog("OPD2515-TOUCH: apps-smmu SID 0xa3 -> slot=%d CB%u (SMR=0x%08x S2CR=0x%08x IDR2=0x%08x)\n",
          slot, bank, smrRb, s2crRb, idr2);
    return smrRb == (0x80000000u | kQup1SmmuSid) && s2crRb == bank;
}

struct GoodixSession {
    Region tlmmSpi, tlmmIrq, tlmmRst, gccS4, gccVote, wrap, se;
    IOBufferMemoryDescriptor *dmaMem = nullptr;
    uint8_t *dmaVirt = nullptr;
    uint64_t dmaPhys = 0;
    struct geni_spi spi = {};
    unsigned dummyLen = 3;
    uint32_t touchDataAddr = 0;
    uint32_t frameDataAddr = 0;
    uint32_t cmdAddr = 0;
    uint32_t cfgId = 0;
    uint8_t  drvNum = 32, senNum = 48, btnNum = 0, forceNum = 0;
    uint16_t headLen = 8;
    uint16_t pointLen = 8;
    uint32_t maxX = 1680;
    uint32_t maxY = 2520;

    // Heap-resident HBP 32x48 capacitive frame buffers & tracker state (zero kernel stack bloat)
    static constexpr uint32_t kFrameHdrLen = 20u;
    static constexpr uint32_t kMaxTaxels   = 32u * 48u; // 1536
    static constexpr uint32_t kFrameReadLen    = kFrameHdrLen + kMaxTaxels * 2u; // 3092 bytes
    static constexpr uint32_t kFrameMaxReadLen = 4096u; // for stylus/tail diagnostic dump
    uint8_t  frameTx[kFrameMaxReadLen + 16] = {};
    uint8_t  frameRx[kFrameMaxReadLen + 16] = {};
    int32_t  baseFp[kMaxTaxels] = {};   // Q4 fixed-point baseline (val << 4)
    int32_t  delta[kMaxTaxels] = {};    // signed/active touch signal per taxel
    uint8_t  claimed[kMaxTaxels] = {};
    bool     baseReady = false;
    uint32_t baseCount = 0;
    uint16_t lastFrameSeq = 0xffffu;
    int32_t  smoothX[5] = {};
    int32_t  smoothY[5] = {};
    opd2515_touch::TouchOneEuroSlot oneEuro[5] = {};
    bool     prevSlotActive[5] = {};
    uint32_t downStreak = 0;
    opd2515_touch::TouchPerfRing dtPerf = {};
    uint64_t lastFrameAbs = 0;
    opd2515_touch::HbpEngineState hbp = {};
    opd2515_touch::HbpFrameOutput hbpOut = {};
    int32_t  recBuf[kMaxTaxels] = {};
};

static uint32_t gPerfScratch[opd2515_touch::TouchPerfRing::kCap] = {};
static volatile uint32_t gPalmRejectEnable = 1u; // Stage 1/2: 32x48 capacitive palm rejection
static volatile uint32_t gPalmRejects      = 0u;
static volatile uint32_t gEdgeMarginPx     = 56u; // logical L/R bezel guard band (~4.0 mm; corners exempt; 0=off)
static volatile uint32_t gRecordFramesLeft = 0u;  // `touch record [N]` live HBP frame dumper
static volatile uint32_t gTargetPeriodUs   = 8333u; // 120.0 Hz OLED-locked cadence (hot-tunable via `touch hz`)

static GoodixSession *gSession = nullptr;

// Runtime-tunable touch config & telemetry (modifiable live via USB-C serial `touch ...` commands)
static volatile uint32_t gTouchReady     = 0;
static volatile uint32_t gSwapXY         = 0;
static volatile uint32_t gFlipX          = 0;
static volatile uint32_t gFlipY          = 0;
static volatile int32_t  gDivOverride    = 0; // unused in HBP mode, kept for compat
static volatile int32_t  gAutoDiv        = 1;
static volatile uint32_t gCsumStrict     = 1;
static volatile uint32_t gRawLog         = 0; // 0=quiet, 1=finger summary, 2=verbose peak/frame info
static volatile uint32_t gLogBudget      = 60;
static volatile uint32_t gHidEnable      = 1;

// HBP 32x48 capacitive tracker parameters (live-calibrated on Boot #42; all hot-tunable via USB-C serial!)
static volatile int32_t  gThresh         = 120; // detection threshold (~6x above +-20 noise, ~0.47x of -255 finger peak)
static volatile int32_t  gSign           = -1;  // -1=(base-raw) confirmed on BOE XN254 GT9966; 0=auto, +1=(raw-base)
static volatile uint32_t gLayout         = 0;   // 0=32x48 (row=0..31->X, col=0..47->Y), 1=48x32 (row=0..47->Y, col=0..31->X)
static volatile uint32_t gSmooth         = 2;   // EMA weight / 8 (0=raw, 2=25% prev + 75% new)
static volatile uint32_t gCmrMode        = 2;   // common-mode rejection: 0=off, 1=row, 2=row+col trimmed mean (+-8 idle noise)
static volatile uint32_t gRecalReq       = 0;
static volatile uint32_t gPenTrace       = 0;
static volatile uint32_t gPenTraceAll    = 0;
static volatile uint32_t gPenFrameCnt    = 0;
static volatile uint32_t gPenUplinkCnt   = 0;
static volatile uint32_t gPenLastType    = 0;
static volatile uint32_t gPenLastLen     = 0;
static volatile uint32_t gPenLastFlags   = 0;
static volatile uint32_t gPenUplinkSeq   = 0;
static volatile uint32_t gPenUplinkLen   = 0;
static uint8_t           gPenUplinkBuf[32] = {};
static volatile uint32_t gPenPressure    = 0;
struct PenCmdSlot { uint8_t len; uint8_t data[16]; };
static PenCmdSlot        gPenCmdQ[8]     = {};
static volatile uint32_t gPenCmdHead     = 0;
static volatile uint32_t gPenCmdTail     = 0;
static int32_t           gStylusAmpScratch[48] = {};
static opd2515_stylus::StylusFilter gStylusFilter{};
static volatile uint64_t gStylusLastAbs  = 0;
static volatile uint32_t gStylusValidCnt = 0;
static volatile uint32_t gStylusEmitCnt  = 0;
static volatile uint32_t gStylusLastX    = 0;
static volatile uint32_t gStylusLastY    = 0;
static volatile int32_t  gStylusLastTx   = 0;
static volatile int32_t  gStylusLastTy   = 0;
static volatile uint32_t gStylusLastInR  = 0;
static volatile uint32_t gStylusLastTip  = 0;
static volatile uint32_t gPenCompCnt     = 0;
extern "C" void opd2515_touch_hid_stylus(uint8_t flags, uint16_t x, uint16_t y,
                                         uint16_t pressure, int8_t tiltX, int8_t tiltY,
                                         uint64_t captureAbs) __attribute__((visibility("hidden")));
extern "C" void opd2515_touch_hid_set_pen_click(uint32_t mode) __attribute__((visibility("hidden")));
extern "C" uint32_t opd2515_touch_hid_get_pen_click(void) __attribute__((visibility("hidden")));
extern "C" void opd2515_touch_hid_set_pen_palm(uint32_t mode) __attribute__((visibility("hidden")));
extern "C" uint32_t opd2515_touch_hid_get_pen_palm(void) __attribute__((visibility("hidden")));
static volatile uint32_t gHeatmapReq     = 0;
static volatile int32_t  gLastMaxPos     = 0;
static volatile int32_t  gLastMaxNeg     = 0;
static volatile int32_t  gPeakEverPos    = 0;
static volatile int32_t  gPeakEverNeg    = 0;
static volatile int32_t  gPeakEverR      = -1;
static volatile int32_t  gPeakEverC      = -1;
static volatile int32_t  gLastPeakR      = -1;
static volatile int32_t  gLastPeakC      = -1;
static volatile uint32_t gHbpFrames      = 0;
static volatile int32_t  gHbpAutoSign    = 0;

// Queued SPI/HW actions executed safely on touchBringupThread (never race SPI from usbcon thread!)
enum TouchActionKind : uint32_t {
    kActNone = 0,
    kActDump = 1,
    kActSpiRead = 2,
    kActSpiWrite = 3,
    kActSendCmd = 4,
    kActReset = 5,
    kActRpmh = 6,
    kActPenOn = 7,
    kActPenOff = 8,
};
static volatile uint32_t gActKind = kActNone;
static uint32_t gActAddr = 0;
static uint32_t gActLen = 0;
static uint8_t  gActBuf[24] = {};
static char     gActName[16] = {};
static uint32_t gActVal = 0;
static uint32_t gActOff = 4;

static volatile uint32_t gTouchEvents    = 0;
static volatile uint32_t gTouchValid     = 0;
static volatile uint32_t gTouchSpiErr    = 0;
static volatile uint32_t gSpiActiveKhz   = 4800u;
static volatile uint32_t gSpiActiveDfs   = 0u;
static volatile uint32_t gLastSpiUs      = 0u;
static volatile uint32_t gHdrPollMisses  = 0u;
static volatile int32_t  gLastRawX       = -1;
static volatile int32_t  gLastRawY       = -1;
static volatile int32_t  gLastPxX        = -1;
static volatile int32_t  gLastPxY        = -1;
static volatile uint32_t gLastCnt        = 0;
static volatile uint32_t gLastIrqIo      = 0;
static volatile uint32_t gLastRstIo      = 0;

static const char *skipSpaces(const char *p) {
    while (*p == ' ' || *p == '\t') ++p;
    return p;
}

static bool parseIntArg(const char *p, int32_t *out) {
    p = skipSpaces(p);
    if (!*p) return false;
    bool neg = false;
    if (*p == '-') { neg = true; ++p; }
    if (*p < '0' || *p > '9') return false;
    int32_t v = 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        ++p;
    }
    *out = neg ? -v : v;
    return true;
}

static bool parseHexArg(const char *&p, uint32_t *out) {
    p = skipSpaces(p);
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint32_t v = 0;
    bool any = false;
    while (*p) {
        char c = *p;
        uint32_t d;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(c - 'A' + 10);
        else break;
        v = (v << 4) | d;
        any = true;
        ++p;
    }
    if (!any) return false;
    *out = v;
    return true;
}

static bool parseTwoInts(const char *p, int32_t *a, int32_t *b) {
    p = skipSpaces(p);
    if (!parseIntArg(p, a)) return false;
    while (*p && *p != ' ' && *p != '\t' && *p != ',') ++p;
    if (*p == ',') ++p;
    return parseIntArg(p, b);
}

static unsigned parseIntList(const char *p, int32_t *out, unsigned maxN) {
    unsigned n = 0;
    while (n < maxN) {
        p = skipSpaces(p);
        if (!*p) break;
        if (!parseIntArg(p, &out[n])) break;
        ++n;
        while (*p && *p != ' ' && *p != '\t' && *p != ',') ++p;
        if (*p == ',') ++p;
    }
    return n;
}

static uint32_t gMultiStageN = 0u;
static int32_t  gMultiStageId[5] = {};
static int32_t  gMultiStageX[5] = {};
static int32_t  gMultiStageY[5] = {};

static int parseTouchRoute(const char **pp, bool allowKeepDown) {
    const char *p = skipSpaces(*pp);
    int flags = -1;
    size_t len = 0;
    if (allowKeepDown && strncmp(p, "hid+", 4) == 0 && (p[4] == ' ' || p[4] == '\t' || p[4] == '\0')) {
        flags = 2; len = 4;
    } else if (allowKeepDown && strncmp(p, "gest+", 5) == 0 && (p[5] == ' ' || p[5] == '\t' || p[5] == '\0')) {
        flags = 3; len = 5;
    } else if (strncmp(p, "hid", 3) == 0 && (p[3] == ' ' || p[3] == '\t' || p[3] == '\0')) {
        flags = 0; len = 3;
    } else if (strncmp(p, "gest", 4) == 0 && (p[4] == ' ' || p[4] == '\t' || p[4] == '\0')) {
        flags = 1; len = 4;
    }
    if (flags >= 0) *pp = p + len;
    return flags;
}

__attribute__((noinline))
static void handleTouchFrameCmd(const char *p) {
    int flags = parseTouchRoute(&p, false);
    if (flags < 0) {
        sm8845_usbcon_printf("\r\n[touch] usage: touch frame <hid|gest> <0..5> [id x y ...]\r\n");
        return;
    }
    int32_t v[16] = {};
    unsigned got = parseIntList(p, v, 16);
    if (got < 1 || v[0] < 0 || v[0] > 5 || got < 1u + static_cast<unsigned>(v[0]) * 3u) {
        sm8845_usbcon_printf("\r\n[touch] usage: touch frame <hid|gest> <0..5> [id x y ...]\r\n");
        return;
    }
    unsigned n = static_cast<unsigned>(v[0]);
    int32_t ids[5] = {}, xs[5] = {}, ys[5] = {};
    for (unsigned i = 0; i < n; ++i) {
        ids[i] = v[1 + i * 3];
        xs[i]  = v[2 + i * 3];
        ys[i]  = v[3 + i * 3];
    }
    opd2515_touch_hid_inject_frame(static_cast<uint32_t>(flags), n, ids, xs, ys);
}

__attribute__((noinline))
static void handleTouchM0Cmd(const char *p) {
    int32_t v[16] = {};
    unsigned got = parseIntList(p, v, 16);
    if (got < 1 || v[0] < 1 || v[0] > 5 || got < 1u + static_cast<unsigned>(v[0]) * 3u) {
        sm8845_usbcon_printf("\r\n[touch] usage: touch m0 <1..5> <id x y ...>\r\n");
        return;
    }
    unsigned n = static_cast<unsigned>(v[0]);
    gMultiStageN = n;
    for (unsigned i = 0; i < n; ++i) {
        gMultiStageId[i] = v[1 + i * 3];
        gMultiStageX[i]  = v[2 + i * 3];
        gMultiStageY[i]  = v[3 + i * 3];
    }
    sm8845_usbcon_printf("\r\n[touch] m0 n=%u\r\n", n);
}

__attribute__((noinline))
static void handleTouchMgoCmd(const char *p) {
    int flags = parseTouchRoute(&p, true);
    if (flags < 0 || gMultiStageN < 1u || gMultiStageN > 5u) {
        sm8845_usbcon_printf("\r\n[touch] usage: touch mgo <hid|gest|hid+|gest+> <dur_ms> <x0 y0 ...> (stage with m0 first)\r\n");
        return;
    }
    int32_t v[11] = {};
    unsigned got = parseIntList(p, v, 11);
    unsigned n = gMultiStageN;
    if (got < 1u + n * 2u || v[0] < 0) {
        sm8845_usbcon_printf("\r\n[touch] usage: touch mgo <hid|gest|hid+|gest+> <dur_ms> <%u x y pairs>\r\n", n);
        return;
    }
    uint32_t dur = static_cast<uint32_t>(v[0]);
    int32_t x1[5] = {}, y1[5] = {};
    for (unsigned i = 0; i < n; ++i) {
        x1[i] = v[1 + i * 2];
        y1[i] = v[2 + i * 2];
    }
    opd2515_touch_hid_inject_multi(static_cast<uint32_t>(flags), dur, n,
                                   gMultiStageId, gMultiStageX, gMultiStageY, x1, y1);
    if ((flags & 2) != 0) {
        // Keep-down chaining: advance staged start frame to current endpoints.
        for (unsigned i = 0; i < n; ++i) {
            gMultiStageX[i] = x1[i];
            gMultiStageY[i] = y1[i];
        }
    }
}

static void printCmdDbClks() {
    Region db;
    if (!db.open(kCmdDbPhys, kCmdDbSize)) {
        sm8845_usbcon_printf("\r\n[touch] cmd-db map failed\r\n");
        return;
    }
    const volatile uint8_t *p = reinterpret_cast<const volatile uint8_t *>(db.va);
    uint8_t hdr[8] = {};
    cmdDbCopy(hdr, p, 8);
    if (le32(hdr + 4) != kCmdDbMagic) {
        sm8845_usbcon_printf("\r\n[touch] cmd-db bad magic\r\n");
        return;
    }
    sm8845_usbcon_printf("\r\n[touch] cmd-db clk/bb/L4/L9/QUP entries:\r\n");
    for (unsigned s = 0; s < 8; ++s) {
        uint8_t sl[16] = {};
        cmdDbCopy(sl, p + 8 + 16 * s, 16);
        uint16_t sid = le16(sl + 0);
        if (!sid) break;
        size_t heads = 144u + le16(sl + 2);
        size_t cnt   = le16(sl + 6);
        if (cnt > 512 || heads + cnt * 24u > kCmdDbSize) continue;
        for (size_t e = 0; e < cnt; ++e) {
            uint8_t ent[24] = {};
            cmdDbCopy(ent, p + heads + 24u * e, 24);
            char id[9];
            memcpy(id, ent, 8);
            id[8] = 0;
            if (nameContainsCI(id, "clk") || nameContainsCI(id, "bb") ||
                strcmp(id, "L4B_E0") == 0 || strcmp(id, "L9B_E0") == 0 || strcmp(id, "QUP1") == 0) {
                sm8845_usbcon_printf("  [%u] '%s' addr=0x%05x\r\n", sid, id, le32(ent + 16));
            }
        }
    }
}

static const char *modeName(uint32_t m) {
    if (m == 2) return "mouse";
    if (m == 3) return "both";
    if (m == 4) return "trackpad";
    return "touch";
}

static int opd2515TouchUsbconCmd(const char *line) {
    if (strncmp(line, "touch", 5) != 0) return 0;
    if (line[5] != '\0' && line[5] != ' ' && line[5] != '\t') return 0;
    const char *arg = skipSpaces(line + 5);

    if (*arg == '\0' || strcmp(arg, "status") == 0) {
        sm8845_usbcon_printf(
            "\r\n[touch] ready=%u frm=0x%x(%ux%u) irq=0x%x rst=0x%x | hbpFr=%u ev=%u ok=%u spiErr=%u\r\n"
            "[touch] peak: cnt=%u now=(+%d/-%d) ever=(+%d/-%d @%d,%d) rc=(%d,%d) px=(%d,%d) autoSign=%d\r\n"
            "[touch] cfg: thresh=%d cmr=%u sign=%d layout=%u smooth=%u swap=%u flipx=%u flipy=%u raw=%u(left=%u) hid=%u retire=%u mode=%s\r\n",
            gTouchReady,
            gSession ? gSession->frameDataAddr : 0u,
            gSession ? gSession->drvNum : 0u,
            gSession ? gSession->senNum : 0u,
            gLastIrqIo, gLastRstIo,
            gHbpFrames, gTouchEvents, gTouchValid, gTouchSpiErr,
            gLastCnt, gLastMaxPos, gLastMaxNeg, gPeakEverPos, gPeakEverNeg, gPeakEverR, gPeakEverC,
            gLastPeakR, gLastPeakC, gLastPxX, gLastPxY, gHbpAutoSign,
            gThresh, gCmrMode, gSign, gLayout, gSmooth,
            gSwapXY, gFlipX, gFlipY, gRawLog, gLogBudget, gHidEnable, native_legacy_retirement_calls,
            modeName(opd2515_touch_hid_get_mode()));
        opd2515_touch_hid_print_status();
        return 1;
    }
    if (strcmp(arg, "help") == 0) {
        sm8845_usbcon_printf(
            "\r\n[touch] commands:\r\n"
            "  touch status | heatmap | cal - status, top taxels, recalibrate baseline\r\n"
            "  touch thresh <N>             - detection threshold (default 120)\r\n"
            "  touch cmr <0|1|2>            - common-mode rejection (default 2=row+col)\r\n"
            "  touch sign <0|1|-1>          - -1=base-raw (default), 1=raw-base, 0=auto\r\n"
            "  touch layout <0|1>           - 0=32x48 (r->X,c->Y), 1=48x32 (c->X,r->Y)\r\n"
            "  touch smooth <0..7>          - EMA smoothing weight / 8 (default 2)\r\n"
            "  touch swap/flipx/flipy <0|1> - live axis transform\r\n"
            "  touch raw <0-2> | hid <0|1>  - logging & HID enable\r\n"
            "  touch mode <touch|mouse|both|trackpad> - hot-switch HID mode\r\n"
            "  touch gesture | sim <move_tap|rclick|scroll|3f_up|4f_toggle|drag>\r\n"
            "  touch tap <x> <y>            - inject 80ms tap/click\r\n"
            "  touch frame <hid|gest> <n> [id x y...] - raw 0..5-finger frame (n=0 release)\r\n"
            "  touch m0/mgo ...             - staged 1..5-finger 120Hz multi-drag (hid/gest[+])\r\n"
            "  touch ioreg | syncuuid       - dump/sync HID IORegistry\r\n"
            "  touch dump | icinfo | cmddb  - dump touch/frame/cmd, ic_info, cmd-db\r\n"
            "  touch spi r/w | cmd | rpmh | reset\r\n");
        return 1;
    }
    int32_t val = 0;
    if (strncmp(arg, "swap", 4) == 0 && parseIntArg(arg + 4, &val)) {
        gSwapXY = val ? 1u : 0u;
        sm8845_usbcon_printf("\r\n[touch] swap=%u\r\n", gSwapXY);
        return 1;
    }
    if (strncmp(arg, "flipx", 5) == 0 && parseIntArg(arg + 5, &val)) {
        gFlipX = val ? 1u : 0u;
        sm8845_usbcon_printf("\r\n[touch] flipx=%u\r\n", gFlipX);
        return 1;
    }
    if (strncmp(arg, "flipy", 5) == 0 && parseIntArg(arg + 5, &val)) {
        gFlipY = val ? 1u : 0u;
        sm8845_usbcon_printf("\r\n[touch] flipy=%u\r\n", gFlipY);
        return 1;
    }
    if (strncmp(arg, "thresh", 6) == 0 && parseIntArg(arg + 6, &val)) {
        if (val < 10) val = 10;
        if (val > 4000) val = 4000;
        gThresh = val;
        sm8845_usbcon_printf("\r\n[touch] thresh=%d\r\n", gThresh);
        return 1;
    }
    if (strncmp(arg, "sign", 4) == 0 && parseIntArg(arg + 4, &val)) {
        gSign = (val > 0) ? 1 : (val < 0 ? -1 : 0);
        sm8845_usbcon_printf("\r\n[touch] sign=%d\r\n", gSign);
        return 1;
    }
    if (strncmp(arg, "layout", 6) == 0 && parseIntArg(arg + 6, &val)) {
        gLayout = val ? 1u : 0u;
        sm8845_usbcon_printf("\r\n[touch] layout=%u (%s)\r\n", gLayout, gLayout ? "48x32" : "32x48");
        return 1;
    }
    if (strncmp(arg, "smooth", 6) == 0 && parseIntArg(arg + 6, &val)) {
        if (val < 0) val = 0;
        if (val > 7) val = 7;
        gSmooth = static_cast<uint32_t>(val);
        sm8845_usbcon_printf("\r\n[touch] smooth=%u/8\r\n", gSmooth);
        return 1;
    }
    if (strncmp(arg, "cmr", 3) == 0 && parseIntArg(arg + 3, &val)) {
        gCmrMode = (val <= 0) ? 0u : (val >= 2 ? 2u : 1u);
        gPeakEverPos = 0; gPeakEverNeg = 0; gHbpAutoSign = 0;
        sm8845_usbcon_printf("\r\n[touch] cmr=%u (0=off,1=row,2=row+col)\r\n", gCmrMode);
        return 1;
    }
    if (strcmp(arg, "cal") == 0) {
        gPeakEverPos = 0; gPeakEverNeg = 0; gHbpAutoSign = 0;
        __atomic_store_n(&gRecalReq, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[touch] baseline recalibration queued\r\n");
        return 1;
    }
    if (strcmp(arg, "heatmap") == 0) {
        __atomic_store_n(&gHeatmapReq, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[touch] heatmap snapshot queued\r\n");
        return 1;
    }
    if (strncmp(arg, "edge", 4) == 0 && parseIntArg(arg + 4, &val)) {
        if (val < 0) val = 0;
        if (val > 240) val = 240;
        __atomic_store_n(&gEdgeMarginPx, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[touch] hbp edgeMargin=%d px (~%d.%d mm)\r\n", val, (val * 121) / 1680, ((val * 1210) / 1680) % 10);
        return 1;
    }
    if (strcmp(arg, "hbp") == 0) {
        if (!gSession) {
            sm8845_usbcon_printf("\r\n[touch] hbp not ready\r\n");
            return 1;
        }
        const auto &st = gSession->hbp.stats;
        sm8845_usbcon_printf(
            "\r\n[touch] hbp frames=%u rawPk=%u merged=%u palm=%u sat=%u edgeDrop=%u edgePromo=%u cornerPass=%u edgeTap=%u cancel=%u zClamp=%u rot=%u edgePx=%u\r\n",
            st.frames, st.peaksRaw, st.peaksMerged, st.palmRejects, st.palmSatRejects,
            st.edgeGuardDrops, st.edgeGuardPromotes, st.edgeCornerPasses, st.edgeTapReplays,
            st.singleCancels, st.zInstabilityClamps,
            __atomic_load_n(&opd2515_touch_rotation, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gEdgeMarginPx, __ATOMIC_ACQUIRE));
        static const char kRoleCh[] = { '.', 'F', 'E', 'P', 'S', 'C' };
        for (uint32_t i = 0; i < opd2515_touch::kHbpInternalSlots; ++i) {
            const auto &sl = gSession->hbp.slots[i];
            if (!sl.active) continue;
            char rc = (sl.role < sizeof(kRoleCh)) ? kRoleCh[sl.role] : '?';
            sm8845_usbcon_printf("  slot%u[%c] hid=%d (%d,%d) %u.%ux%u.%umm area=%u pk=%d age=%u\r\n",
                                 i, rc, static_cast<int>(sl.hidSlot), sl.smoothX, sl.smoothY,
                                 sl.minor01Mm / 10u, sl.minor01Mm % 10u,
                                 sl.major01Mm / 10u, sl.major01Mm % 10u,
                                 sl.areaTaxels, sl.lastPeak, sl.ageFrames);
        }
        return 1;
    }
    if (strncmp(arg, "record", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ' || arg[6] == '\t')) {
        int32_t n = 15;
        if (arg[6] != '\0') parseIntArg(arg + 6, &n);
        if (n < 1) n = 1;
        if (n > 60) n = 60;
        __atomic_store_n(&gRecordFramesLeft, static_cast<uint32_t>(n), __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[touch] recording next %d raw 32x48 HBP frames (replay with scripts/run_touch_bench.sh --replay)...\r\n", n);
        return 1;
    }
    if (strncmp(arg, "div", 3) == 0 && parseIntArg(arg + 3, &val)) {
        if (val == 0 || val == 1 || val == 10 || val == 16) {
            gDivOverride = val;
            if (val == 0) gAutoDiv = 1;
            sm8845_usbcon_printf("\r\n[touch] div override=%d (auto=%d)\r\n", gDivOverride, gAutoDiv);
        } else {
            sm8845_usbcon_printf("\r\n[touch] invalid div=%d (use 0, 1, 10, or 16)\r\n", val);
        }
        return 1;
    }
    if (strncmp(arg, "csum", 4) == 0 && parseIntArg(arg + 4, &val)) {
        gCsumStrict = val ? 1u : 0u;
        sm8845_usbcon_printf("\r\n[touch] csum strict=%u\r\n", gCsumStrict);
        return 1;
    }
    if (strncmp(arg, "raw", 3) == 0 && parseIntArg(arg + 3, &val)) {
        gRawLog = (val <= 0) ? 0u : (val >= 2 ? 2u : 1u);
        gLogBudget = (gRawLog == 2) ? 32u : 120u;
        sm8845_usbcon_printf("\r\n[touch] rawlog=%u (budget=%u)\r\n", gRawLog, gLogBudget);
        return 1;
    }
    if (strncmp(arg, "hid", 3) == 0 && parseIntArg(arg + 3, &val)) {
        gHidEnable = val ? 1u : 0u;
        sm8845_usbcon_printf("\r\n[touch] hid=%u\r\n", gHidEnable);
        return 1;
    }
    if (strncmp(arg, "mode", 4) == 0) {
        const char *m = skipSpaces(arg + 4);
        if (strcmp(m, "touch") == 0) {
            opd2515_touch_hid_set_mode(1);
        } else if (strcmp(m, "mouse") == 0) {
            opd2515_touch_hid_set_mode(2);
        } else if (strcmp(m, "both") == 0) {
            opd2515_touch_hid_set_mode(3);
        } else if (strcmp(m, "trackpad") == 0) {
            opd2515_touch_hid_set_mode(4);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch mode <touch|mouse|both|trackpad> (current=%s)\r\n",
                                 modeName(opd2515_touch_hid_get_mode()));
            return 1;
        }
        sm8845_usbcon_printf("\r\n[touch] mode=%s\r\n", modeName(opd2515_touch_hid_get_mode()));
        return 1;
    }
    if (strcmp(arg, "gesture") == 0) {
        sm8845_usbcon_printf("\r\n");
        opd2515_touch_hid_print_gesture_status();
        return 1;
    }
    if (strcmp(arg, "perf") == 0) {
        uint32_t p50 = 0, p95 = 0, p99 = 0;
        if (gSession) {
            opd2515_touch::computeTouchPerfPercentiles(gSession->dtPerf, gPerfScratch, p50, p95, p99);
        }
        uint32_t kp50 = 0, kp95 = 0, kcnt = 0;
        opd2515_touch_hid_get_kbd_perf(&kp50, &kp95, &kcnt);
        uint32_t hz10 = (p50 > 0u) ? (10000000u / p50) : 0u;
        uint32_t mode = opd2515_touch_hid_get_mode();
        const char *mname = (mode == 4u) ? "trackpad" : (mode == 1u ? "touch" : (mode == 2u ? "mouse" : "both"));
        sm8845_usbcon_printf(
            "\r\n[touch] perf: dt_p50=%u dt_p95=%u dt_p99=%u hz=%u.%u target_us=%u spi_khz=%u(dfs=%u) spi_us=%u hdrPoll=%u kbdWakeP50=%u kbdWakeP95=%u kbdWakeCnt=%u palm=%u(en=%u) spiErr=%u mode=%s\r\n",
            p50, p95, p99, hz10 / 10u, hz10 % 10u, gTargetPeriodUs,
            gSpiActiveKhz, gSpiActiveDfs, gLastSpiUs, gHdrPollMisses,
            kp50, kp95, kcnt, gPalmRejects, gPalmRejectEnable, gTouchSpiErr, mname);
        return 1;
    }
    if (strncmp(arg, "palm", 4) == 0 && parseIntArg(arg + 4, &val)) {
        gPalmRejectEnable = (val != 0) ? 1u : 0u;
        sm8845_usbcon_printf("\r\n[touch] palmReject=%u (rejects=%u)\r\n", gPalmRejectEnable, gPalmRejects);
        return 1;
    }
    if (strncmp(arg, "hz", 2) == 0 && parseIntArg(arg + 2, &val)) {
        if (val >= 30 && val <= 240) {
            gTargetPeriodUs = 1000000u / static_cast<uint32_t>(val);
        }
        sm8845_usbcon_printf("\r\n[touch] target_us=%u (~%u Hz)\r\n", gTargetPeriodUs, gTargetPeriodUs ? (1000000u / gTargetPeriodUs) : 0u);
        return 1;
    }
    if (strncmp(arg, "spi_sleep", 9) == 0 && (arg[9] == '\0' || arg[9] == ' ' || arg[9] == '\t')) {
        const char *m = skipSpaces(arg + 9);
        if (strcmp(m, "off") == 0) {
            __atomic_store_n(&gSpiSleepUs, 0u, __ATOMIC_RELEASE);
        } else if (strncmp(m, "first", 5) == 0 && (m[5] == ' ' || m[5] == '\t') && parseIntArg(m + 5, &val)) {
            if (val <= 0) __atomic_store_n(&gSpiFirstSleepUs, 0u, __ATOMIC_RELEASE);
            else if (val >= 50 && val <= 3000) __atomic_store_n(&gSpiFirstSleepUs, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
        } else if (strncmp(m, "on", 2) == 0 && (m[2] == '\0' || m[2] == ' ' || m[2] == '\t')) {
            uint32_t usVal = (parseIntArg(m + 2, &val) && val >= 50 && val <= 2000) ? static_cast<uint32_t>(val) : 250u;
            __atomic_store_n(&gSpiSleepUs, usVal, __ATOMIC_RELEASE);
        } else if (*m != '\0' && parseIntArg(m, &val)) {
            if (val <= 0) {
                __atomic_store_n(&gSpiSleepUs, 0u, __ATOMIC_RELEASE);
            } else if (val >= 50 && val <= 2000) {
                __atomic_store_n(&gSpiSleepUs, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
            }
        }
        sm8845_usbcon_printf("\r\n[touch] spi_sleep=%u us first=%u us (0=spin, 50..2000=sleep)\r\n",
                             __atomic_load_n(&gSpiSleepUs, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gSpiFirstSleepUs, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(arg, "sim", 3) == 0 && (arg[3] == ' ' || arg[3] == '\t')) {
        const char *m = skipSpaces(arg + 3);
        uint32_t kind = 0;
        if (strcmp(m, "move_tap") == 0)      kind = 1;
        else if (strcmp(m, "rclick") == 0)   kind = 2;
        else if (strcmp(m, "scroll") == 0)   kind = 3;
        else if (strcmp(m, "3f_up") == 0)    kind = 4;
        else if (strcmp(m, "4f_toggle") == 0 || strcmp(m, "3f_toggle") == 0) kind = 5;
        else if (strcmp(m, "drag") == 0)     kind = 6;
        if (kind) {
            sm8845_usbcon_printf("\r\n[touch] sim '%s' queued\r\n", m);
            opd2515_touch_hid_sim_gesture(kind);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch sim <move_tap|rclick|scroll|3f_up|4f_toggle|drag>\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "tap", 3) == 0 && (arg[3] == '\0' || arg[3] == ' ' || arg[3] == '\t')) {
        int32_t tx = 0, ty = 0;
        if (parseTwoInts(arg + 3, &tx, &ty)) {
            sm8845_usbcon_printf("\r\n[touch] injecting tap at (%d,%d) mode=%s...\r\n",
                                 tx, ty, modeName(opd2515_touch_hid_get_mode()));
            opd2515_touch_hid_inject_tap(tx, ty);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch tap <x> <y>\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "move", 4) == 0 && (arg[4] == '\0' || arg[4] == ' ' || arg[4] == '\t')) {
        int32_t tx = 0, ty = 0;
        if (parseTwoInts(arg + 4, &tx, &ty)) {
            opd2515_touch_hid_inject_move(tx, ty);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch move <x> <y>\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "dblclick", 8) == 0 && (arg[8] == '\0' || arg[8] == ' ' || arg[8] == '\t')) {
        int32_t tx = 0, ty = 0;
        if (parseTwoInts(arg + 8, &tx, &ty)) {
            opd2515_touch_hid_inject_dblclick(tx, ty);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch dblclick <x> <y>\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "rclick", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ' || arg[6] == '\t')) {
        int32_t tx = 0, ty = 0;
        if (parseTwoInts(arg + 6, &tx, &ty)) {
            opd2515_touch_hid_inject_rclick(tx, ty);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch rclick <x> <y>\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "drag2", 5) == 0 && (arg[5] == '\0' || arg[5] == ' ' || arg[5] == '\t')) {
        int32_t v[5] = {};
        unsigned n = parseIntList(arg + 5, v, 5);
        if (n >= 4) {
            uint32_t dur = (n >= 5 && v[4] > 0) ? static_cast<uint32_t>(v[4]) : 280u;
            opd2515_touch_hid_inject_drag2(v[0], v[1], v[2], v[3], dur);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch drag2 <x1> <y1> <x2> <y2> [dur_ms]\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "pinch", 5) == 0 && (arg[5] == '\0' || arg[5] == ' ' || arg[5] == '\t')) {
        int32_t v[5] = {};
        unsigned n = parseIntList(arg + 5, v, 5);
        if (n >= 4) {
            uint32_t dur = (n >= 5 && v[4] > 0) ? static_cast<uint32_t>(v[4]) : 280u;
            opd2515_touch_hid_inject_pinch(v[0], v[1], v[2], v[3], dur);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch pinch <cx> <cy> <r1> <r2> [dur_ms]\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "hold", 4) == 0 && (arg[4] == '\0' || arg[4] == ' ' || arg[4] == '\t')) {
        int32_t v[3] = {};
        unsigned n = parseIntList(arg + 4, v, 3);
        if (n >= 2) {
            uint32_t dur = (n >= 3 && v[2] > 0) ? static_cast<uint32_t>(v[2]) : 500u;
            opd2515_touch_hid_inject_hold(v[0], v[1], dur);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch hold <x> <y> [dur_ms]\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "drag", 4) == 0 && (arg[4] == '\0' || arg[4] == ' ' || arg[4] == '\t')) {
        int32_t v[5] = {};
        unsigned n = parseIntList(arg + 4, v, 5);
        if (n >= 4) {
            uint32_t dur = (n >= 5 && v[4] > 0) ? static_cast<uint32_t>(v[4]) : 240u;
            opd2515_touch_hid_inject_drag(v[0], v[1], v[2], v[3], dur);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch drag <x1> <y1> <x2> <y2> [dur_ms]\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "scroll", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ' || arg[6] == '\t')) {
        int32_t v[5] = {};
        unsigned n = parseIntList(arg + 6, v, 5);
        if (n >= 3) {
            uint32_t steps = (n >= 4 && v[3] > 0) ? static_cast<uint32_t>(v[3]) : 8u;
            uint32_t dur = (n >= 5 && v[4] > 0) ? static_cast<uint32_t>(v[4]) : 160u;
            opd2515_touch_hid_inject_scroll(v[0], v[1], v[2], steps, dur);
        } else {
            sm8845_usbcon_printf("\r\n[touch] usage: touch scroll <x> <y> <dy> [steps] [dur_ms]\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "frame", 5) == 0 && (arg[5] == '\0' || arg[5] == ' ' || arg[5] == '\t')) {
        handleTouchFrameCmd(arg + 5);
        return 1;
    }
    if (strncmp(arg, "m0", 2) == 0 && (arg[2] == '\0' || arg[2] == ' ' || arg[2] == '\t')) {
        handleTouchM0Cmd(arg + 2);
        return 1;
    }
    if (strncmp(arg, "mgo", 3) == 0 && (arg[3] == '\0' || arg[3] == ' ' || arg[3] == '\t')) {
        handleTouchMgoCmd(arg + 3);
        return 1;
    }
    if (strcmp(arg, "ioreg") == 0) {
        opd2515_touch_hid_dump_ioreg();
        return 1;
    }
    if (strcmp(arg, "syncuuid") == 0) {
        opd2515_touch_hid_sync_uuid();
        return 1;
    }
    if (strcmp(arg, "cmddb") == 0) {
        printCmdDbClks();
        return 1;
    }
    if (strcmp(arg, "icinfo") == 0) {
        if (!gSession) {
            sm8845_usbcon_printf("\r\n[touch] session not ready\r\n");
        } else {
            sm8845_usbcon_printf(
                "\r\n[touch] ic_info: cfg_id=0x%08x drv=%u sen=%u btn=%u force=%u\r\n"
                "  touch_data=0x%x(hdr=%u pt=%u) frame_data=0x%x cmd_addr=0x%x\r\n",
                gSession->cfgId, gSession->drvNum, gSession->senNum, gSession->btnNum, gSession->forceNum,
                gSession->touchDataAddr, gSession->headLen, gSession->pointLen,
                gSession->frameDataAddr, gSession->cmdAddr);
        }
        return 1;
    }
    if (strcmp(arg, "dump") == 0) {
        if (!gTouchReady) {
            sm8845_usbcon_printf("\r\n[touch] GT9966 not ready yet\r\n");
        } else if (__atomic_load_n(&gActKind, __ATOMIC_ACQUIRE) != kActNone) {
            sm8845_usbcon_printf("\r\n[touch] busy\r\n");
        } else {
            __atomic_store_n(&gActKind, kActDump, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[touch] dump queued\r\n");
        }
        return 1;
    }
    if (strcmp(arg, "reset") == 0) {
        if (!gTouchReady) {
            sm8845_usbcon_printf("\r\n[touch] GT9966 not ready yet\r\n");
        } else if (__atomic_load_n(&gActKind, __ATOMIC_ACQUIRE) != kActNone) {
            sm8845_usbcon_printf("\r\n[touch] busy\r\n");
        } else {
            __atomic_store_n(&gActKind, kActReset, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[touch] reset queued\r\n");
        }
        return 1;
    }
    if (strncmp(arg, "spi", 3) == 0 && (arg[3] == ' ' || arg[3] == '\t')) {
        if (!gTouchReady || __atomic_load_n(&gActKind, __ATOMIC_ACQUIRE) != kActNone) {
            sm8845_usbcon_printf("\r\n[touch] not ready or busy\r\n");
            return 1;
        }
        const char *p = skipSpaces(arg + 3);
        if (p[0] == 'r' && (p[1] == ' ' || p[1] == '\t')) {
            p += 1;
            uint32_t addr = 0; int32_t len = 16;
            if (!parseHexArg(p, &addr)) {
                sm8845_usbcon_printf("\r\n[touch] usage: touch spi r <hex_addr> [dec_len<=64]\r\n");
                return 1;
            }
            parseIntArg(p, &len);
            if (len < 1) len = 1;
            if (len > 64) len = 64;
            gActAddr = addr;
            gActLen = static_cast<uint32_t>(len);
            __atomic_store_n(&gActKind, kActSpiRead, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[touch] spi read 0x%x len=%u queued\r\n", addr, gActLen);
            return 1;
        }
        if (p[0] == 'w' && (p[1] == ' ' || p[1] == '\t')) {
            p += 1;
            uint32_t addr = 0;
            if (!parseHexArg(p, &addr)) {
                sm8845_usbcon_printf("\r\n[touch] usage: touch spi w <hex_addr> <hex_b0> [hex_b1...]\r\n");
                return 1;
            }
            uint32_t n = 0, bv = 0;
            while (n < 16 && parseHexArg(p, &bv)) {
                gActBuf[n++] = static_cast<uint8_t>(bv & 0xffu);
            }
            if (n == 0) {
                sm8845_usbcon_printf("\r\n[touch] need at least 1 hex byte\r\n");
                return 1;
            }
            gActAddr = addr;
            gActLen = n;
            __atomic_store_n(&gActKind, kActSpiWrite, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[touch] spi write 0x%x len=%u queued\r\n", addr, n);
            return 1;
        }
        sm8845_usbcon_printf("\r\n[touch] usage: touch spi r|w ...\r\n");
        return 1;
    }
    if (strncmp(arg, "cmd", 3) == 0 && (arg[3] == ' ' || arg[3] == '\t')) {
        if (!gTouchReady || __atomic_load_n(&gActKind, __ATOMIC_ACQUIRE) != kActNone) {
            sm8845_usbcon_printf("\r\n[touch] not ready or busy\r\n");
            return 1;
        }
        const char *p = arg + 3;
        uint32_t n = 0, bv = 0;
        while (n < 16 && parseHexArg(p, &bv)) {
            gActBuf[n++] = static_cast<uint8_t>(bv & 0xffu);
        }
        if (n == 0) {
            sm8845_usbcon_printf("\r\n[touch] usage: touch cmd <hex_cmd> [hex_d0] [hex_d1...]\r\n");
            return 1;
        }
        gActLen = n;
        __atomic_store_n(&gActKind, kActSendCmd, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[touch] goodix cmd 0x%02x (data=%u B) queued\r\n", gActBuf[0], n - 1);
        return 1;
    }
    if (strncmp(arg, "rpmh", 4) == 0 && (arg[4] == ' ' || arg[4] == '\t')) {
        if (__atomic_load_n(&gActKind, __ATOMIC_ACQUIRE) != kActNone) {
            sm8845_usbcon_printf("\r\n[touch] busy\r\n");
            return 1;
        }
        const char *p = skipSpaces(arg + 4);
        unsigned ni = 0;
        while (*p && *p != ' ' && *p != '\t' && ni + 1 < sizeof(gActName)) {
            gActName[ni++] = *p++;
        }
        gActName[ni] = '\0';
        int32_t rval = 1, roff = 4;
        if (ni == 0 || !parseIntArg(p, &rval)) {
            sm8845_usbcon_printf("\r\n[touch] usage: touch rpmh <name> <dec_val> [dec_off=4]\r\n");
            return 1;
        }
        p = skipSpaces(p);
        while (*p && *p != ' ' && *p != '\t') ++p;
        parseIntArg(p, &roff);
        gActVal = static_cast<uint32_t>(rval);
        gActOff = static_cast<uint32_t>(roff);
        __atomic_store_n(&gActKind, kActRpmh, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[touch] rpmh '%s'+%u=%u queued\r\n", gActName, gActOff, gActVal);
        return 1;
    }
    if (strncmp(arg, "pentrace", 8) == 0) {
        const char *p = skipSpaces(arg + 8);
        bool all = false;
        if (strncmp(p, "all", 3) == 0 && (p[3] == ' ' || p[3] == '\t' || p[3] == '\0')) {
            all = true;
            p = skipSpaces(p + 3);
        }
        int32_t n = 5;
        parseIntArg(p, &n);
        if (n < 0) n = 0;
        if (n > 20) n = 20;
        __atomic_store_n(&gPenTraceAll, all ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gPenTrace, static_cast<uint32_t>(n), __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[touch] pentrace=%d all=%u (frames=%u uplink=%u last=t:0x%02x/f:0x%02x/l:%u)\r\n",
                             n, all ? 1u : 0u, gPenFrameCnt, gPenUplinkCnt,
                             gPenLastType, gPenLastFlags, gPenLastLen);
        return 1;
    }
    if (strcmp(arg, "penstat") == 0) {
        sm8845_usbcon_printf("\r\n[touch] penstat frames=%u valid=%u emit=%u comp=%u inR=%u tip=%u xy=(%u,%u) tilt=(%d,%d) press=%u uplink=%u ul_seq=%u ul_len=%u last=t:0x%02x/f:0x%02x/l:%u trace=%u pclk=%u ppalm=%u\r\n",
                             gPenFrameCnt, gStylusValidCnt, gStylusEmitCnt, gPenCompCnt, gStylusLastInR, gStylusLastTip,
                             gStylusLastX, gStylusLastY, gStylusLastTx, gStylusLastTy, gPenPressure,
                             gPenUplinkCnt, gPenUplinkSeq, gPenUplinkLen,
                             gPenLastType, gPenLastFlags, gPenLastLen, gPenTrace,
                             opd2515_touch_hid_get_pen_click(), opd2515_touch_hid_get_pen_palm());
        return 1;
    }
    if (strncmp(arg, "penclick", 8) == 0 && (arg[8] == '\0' || arg[8] == ' ' || arg[8] == '\t')) {
        if (arg[8] != '\0' && parseIntArg(arg + 8, &val)) {
            opd2515_touch_hid_set_pen_click(static_cast<uint32_t>(val < 0 ? 0 : val));
        }
        sm8845_usbcon_printf("\r\n[touch] penclick=%u (0=native, 1=mirror-touch, 2=mirror-touch-in-trackpad)\r\n",
                             opd2515_touch_hid_get_pen_click());
        return 1;
    }
    if (strncmp(arg, "penpalm", 7) == 0 && (arg[7] == '\0' || arg[7] == ' ' || arg[7] == '\t')) {
        if (arg[7] != '\0' && parseIntArg(arg + 7, &val)) {
            opd2515_touch_hid_set_pen_palm(static_cast<uint32_t>(val < 0 ? 0 : val));
        }
        sm8845_usbcon_printf("\r\n[touch] penpalm=%u (0=off, 1=tipDown, 2=inRange)\r\n",
                             opd2515_touch_hid_get_pen_palm());
        return 1;
    }
    if (strcmp(arg, "pen on") == 0 || strcmp(arg, "pen off") == 0) {
        if (!gTouchReady || __atomic_load_n(&gActKind, __ATOMIC_ACQUIRE) != kActNone) {
            sm8845_usbcon_printf("\r\n[touch] not ready or busy\r\n");
            return 1;
        }
        const bool on = (arg[4] == 'o' && arg[5] == 'n');
        __atomic_store_n(&gActKind, on ? kActPenOn : kActPenOff, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[touch] pen %s queued\r\n", on ? "on" : "off");
        return 1;
    }
    sm8845_usbcon_printf("\r\n[touch] unknown subcommand '%s'; try 'touch help'\r\n", arg);
    return 1;
}

__attribute__((noinline))
static void dumpPenFrameHex(const uint8_t *fbuf, size_t readLen) {
    const uint16_t flen = le16(fbuf + 6);
    sm8845_usbcon_printf("\r\n[touch-pen] type=0x%02x mask=0x%02x flen=%u flags=0x%02x seq=0x%04x rd=%u\r\n",
                         fbuf[1], fbuf[2], flen, fbuf[9], le16(fbuf + 12), static_cast<unsigned>(readLen));
    char line[64];
    static const char kH[] = "0123456789abcdef";
    const size_t headDump = (readLen < 96u) ? readLen : 96u;
    for (size_t off = 0; off < headDump; off += 16u) {
        size_t pos = 0;
        for (size_t j = 0; j < 16u && off + j < headDump; ++j) {
            line[pos++] = kH[fbuf[off + j] >> 4];
            line[pos++] = kH[fbuf[off + j] & 0x0fu];
            line[pos++] = ' ';
        }
        line[pos] = '\0';
        sm8845_usbcon_printf("  +%03x: %s\r\n", static_cast<unsigned>(off), line);
    }
    if (readLen > 3726u) {
        const size_t endStart = 3726u;
        const size_t endStop = (readLen < endStart + 64u) ? readLen : (endStart + 64u);
        for (size_t off = endStart; off < endStop; off += 16u) {
            size_t pos = 0;
            for (size_t j = 0; j < 16u && off + j < endStop; ++j) {
                line[pos++] = kH[fbuf[off + j] >> 4];
                line[pos++] = kH[fbuf[off + j] & 0x0fu];
                line[pos++] = ' ';
            }
            line[pos] = '\0';
            sm8845_usbcon_printf("  E+%03x: %s\r\n", static_cast<unsigned>(off), line);
        }
    }
    if (readLen > GoodixSession::kFrameReadLen) {
        const size_t tailStart = GoodixSession::kFrameReadLen;
        const size_t tailEnd = (readLen < tailStart + 128u) ? readLen : (tailStart + 128u);
        for (size_t off = tailStart; off < tailEnd; off += 16u) {
            size_t pos = 0;
            for (size_t j = 0; j < 16u && off + j < tailEnd; ++j) {
                line[pos++] = kH[fbuf[off + j] >> 4];
                line[pos++] = kH[fbuf[off + j] & 0x0fu];
                line[pos++] = ' ';
            }
            line[pos] = '\0';
            sm8845_usbcon_printf("  T+%03x: %s\r\n", static_cast<unsigned>(off), line);
        }
    }
}

bool goodixSpiRead(GoodixSession &s, uint32_t addr, void *out, size_t len, unsigned dummyLen) {
    size_t prefix = 1u + 4u + dummyLen;
    if (prefix + len > 1024u) return false;
    uint8_t tx[1024];
    uint8_t rx[1024];
    memset(tx, 0, prefix + len);
    tx[0] = kGoodixSpiReadFlag;
    tx[1] = static_cast<uint8_t>(addr >> 24);
    tx[2] = static_cast<uint8_t>(addr >> 16);
    tx[3] = static_cast<uint8_t>(addr >> 8);
    tx[4] = static_cast<uint8_t>(addr);
    for (unsigned i = 0; i < dummyLen; ++i) tx[5 + i] = 0xFF;
    int rc = geni_spi_transfer(&s.spi, tx, rx, prefix + len, 0);
    if (rc != 0) {
        IOLog("OPD2515-TOUCH: SPI read 0x%x len=%u failed rc=%d (dma_tx=0x%x dma_rx=0x%x irq=0x%x)\n",
              addr, static_cast<unsigned>(len), rc, s.spi.snap_dma_tx, s.spi.snap_dma_rx, s.spi.snap_irq);
        return false;
    }
    memcpy(out, rx + prefix, len);
    return true;
}

bool goodixSpiWrite(GoodixSession &s, uint32_t addr, const void *data, size_t len) {
    size_t prefix = 1u + 4u;
    if (prefix + len > 256u) return false;
    uint8_t tx[256];
    tx[0] = kGoodixSpiWriteFlag;
    tx[1] = static_cast<uint8_t>(addr >> 24);
    tx[2] = static_cast<uint8_t>(addr >> 16);
    tx[3] = static_cast<uint8_t>(addr >> 8);
    tx[4] = static_cast<uint8_t>(addr);
    memcpy(tx + prefix, data, len);
    int rc = geni_spi_transfer(&s.spi, tx, nullptr, prefix + len, 0);
    if (rc != 0) {
        IOLog("OPD2515-TOUCH: SPI write 0x%x len=%u failed rc=%d\n", addr, static_cast<unsigned>(len), rc);
        return false;
    }
    return true;
}

__attribute__((noinline))
static bool sendGoodixCmdSync(GoodixSession &s, const uint8_t *bytes, uint32_t n, uint8_t *ackOut) {
    if (!bytes || n == 0u || n > 16u || !s.cmdAddr) return false;
    uint8_t pkt[24] = {};
    const uint32_t dataLen = n - 1u;
    const uint8_t cmdLen = static_cast<uint8_t>(4u + dataLen);
    pkt[2] = cmdLen;
    pkt[3] = bytes[0];
    for (uint32_t i = 0u; i < dataLen; ++i) pkt[4u + i] = bytes[1u + i];
    uint32_t sum = 0u;
    for (uint32_t i = 2u; i < cmdLen; ++i) sum += pkt[i];
    pkt[cmdLen]     = static_cast<uint8_t>(sum & 0xffu);
    pkt[cmdLen + 1] = static_cast<uint8_t>((sum >> 8) & 0xffu);
    if (!goodixSpiWrite(s, s.cmdAddr, pkt, static_cast<size_t>(cmdLen) + 2u)) return false;
    uint8_t ack[8] = {};
    for (unsigned tries = 0u; tries < 25u; ++tries) {
        IOSleep(4);
        if (goodixSpiRead(s, s.cmdAddr, ack, 8u, s.dummyLen) && ack[1] == 0x80u) {
            if (ackOut) memcpy(ackOut, ack, 8u);
            return true;
        }
    }
    if (ackOut) memcpy(ackOut, ack, 8u);
    return false;
}

bool goodixChecksumValid(const uint8_t *buf, size_t len);

__attribute__((noinline))
static void extractPenUplink(const uint8_t *fbuf, size_t readLen) {
    if (readLen <= GoodixSession::kFrameReadLen + 4u) return;
    for (size_t off = GoodixSession::kFrameReadLen; off + 4u < readLen; ++off) {
        const uint8_t len = fbuf[off];
        if (len < 4u || len > 30u || off + 1u + len > readLen) continue;
        const uint8_t t = fbuf[off + 1u];
        if (t < 0x05u || t > 0x07u) continue;
        if (!goodixChecksumValid(fbuf + off + 1u, len)) continue;
        memcpy(gPenUplinkBuf, fbuf + off + 1u, len);
        __atomic_store_n(&gPenUplinkLen, len, __ATOMIC_RELEASE);
        const uint32_t seq = __atomic_add_fetch(&gPenUplinkSeq, 1u, __ATOMIC_ACQ_REL);
        char hex[96];
        static const char kH[] = "0123456789abcdef";
        size_t pos = 0u;
        for (uint8_t i = 0u; i < len && pos + 3u < sizeof(hex); ++i) {
            hex[pos++] = kH[gPenUplinkBuf[i] >> 4];
            hex[pos++] = kH[gPenUplinkBuf[i] & 0x0fu];
            hex[pos++] = ' ';
        }
        hex[pos] = '\0';
        sm8845_usbcon_printf("\r\n[touch-pen] UPLINK #%u off=0x%x len=%u: %s\r\n",
                             seq, static_cast<unsigned>(off), len, hex);
        return;
    }
}

bool goodixChecksumValid(const uint8_t *buf, size_t len) {
    if (len < 2) return false;
    uint32_t sum = 0;
    for (size_t i = 0; i + 2 < len; ++i) sum += buf[i];
    return static_cast<uint16_t>(sum) == le16(buf + len - 2);
}

bool isAllSame(const uint8_t *buf, size_t len, uint8_t val) {
    for (size_t i = 0; i < len; ++i) if (buf[i] != val) return false;
    return true;
}

bool parseIcInfo(const uint8_t *buf, size_t maxLen, uint32_t *outTouchAddr, uint32_t *outFrameAddr, uint32_t *outCmdAddr, uint32_t *outCfgId, uint16_t *outHeadLen, uint16_t *outPointLen, uint8_t *outDrvSen = nullptr) {
    uint16_t length = le16(buf);
    if (length < 64 || length > maxLen) {
        IOLog("OPD2515-TOUCH: ic_info invalid length=%u\n", length);
        return false;
    }
    if (!goodixChecksumValid(buf, length)) {
        IOLog("OPD2515-TOUCH: ic_info checksum mismatch (len=%u)\n", length);
        return false;
    }
    size_t off = 2u;
    GoodixIcInfoVersion ver = {};
    memcpy(&ver, buf + off, sizeof(ver));
    if (outCfgId) *outCfgId = ver.config_id;
    off += sizeof(GoodixIcInfoVersion);
    off += sizeof(GoodixIcInfoFeature);
    if (outDrvSen) memcpy(outDrvSen, buf + off, 4);
    off += 4u; // drv_num, sen_num, button_num, force_num
    for (int k = 0; k < 5; ++k) {
        if (off >= length) return false;
        uint8_t cnt = buf[off++];
        off += static_cast<size_t>(cnt) * 2u;
    }
    if (off + sizeof(GoodixIcInfoMisc) > length) {
        IOLog("OPD2515-TOUCH: ic_info misc past end (off=%u len=%u)\n",
              static_cast<unsigned>(off), length);
        return false;
    }
    GoodixIcInfoMisc misc = {};
    memcpy(&misc, buf + off, sizeof(misc));
    if (outTouchAddr) *outTouchAddr = misc.touch_data_addr;
    if (outFrameAddr) *outFrameAddr = misc.frame_data_addr;
    if (outCmdAddr)   *outCmdAddr   = misc.cmd_addr;
    if (outHeadLen)   *outHeadLen   = misc.touch_data_head_len;
    if (outPointLen)  *outPointLen  = misc.point_struct_len;
    return misc.touch_data_addr != 0;
}

__attribute__((noinline))
static void syncAndRunHbpCmr(GoodixSession *s, uint32_t rows, uint32_t cols) {
    s->hbp.cfg.thresh = gThresh;
    s->hbp.cfg.cmrMode = gCmrMode;
    s->hbp.cfg.smoothLevel = gSmooth;
    s->hbp.cfg.palmRejectEnable = (gPalmRejectEnable != 0u);
    s->hbp.cfg.edgeMarginPx = static_cast<int32_t>(__atomic_load_n(&gEdgeMarginPx, __ATOMIC_ACQUIRE));
    s->hbp.cfg.edgeGuardEnable = (s->hbp.cfg.edgeMarginPx > 0);
    s->hbp.cfg.displayRotation = static_cast<uint8_t>(__atomic_load_n(&opd2515_touch_rotation, __ATOMIC_ACQUIRE) & 3u);
    s->hbp.cfg.layout = static_cast<uint8_t>(gLayout ? 1u : 0u);
    s->hbp.cfg.swapXY = (gSwapXY != 0u);
    s->hbp.cfg.flipX = (gFlipX != 0u);
    s->hbp.cfg.flipY = (gFlipY != 0u);
    opd2515_touch::hbpApplyMaskedCmr(s->hbp, s->delta, rows, cols);
}

__attribute__((noinline))
static void runHbpProcessStep(GoodixSession *s, uint32_t rows, uint32_t cols, uint32_t nowMs) {
    opd2515_touch::processHbpFrame(s->hbp, s->delta, rows, cols, nowMs, s->hbpOut);
}

__attribute__((noinline))
static void dumpRecordedHbpFrame(const GoodixSession *s, uint32_t nowMs, uint8_t rot, int32_t effSign) {
    sm8845_usbcon_printf("FRAME %u %u\r\n", nowMs, static_cast<unsigned>(rot));
    char line[128];
    for (uint32_t i = 0; i < GoodixSession::kMaxTaxels; i += 16u) {
        int pos = 0;
        for (uint32_t j = 0; j < 16u && i + j < GoodixSession::kMaxTaxels; ++j) {
            int32_t v = s->recBuf[i + j] * effSign;
            pos += snprintf(line + pos, sizeof(line) - static_cast<size_t>(pos),
                            (j == 15u) ? "%d\r\n" : "%d ", v);
        }
        sm8845_usbcon_printf("%s", line);
    }
}

// Safely upgrade GENI SPI4 from verified 4.8 MHz boot clock toward stock GT9966 10 MHz
// (live.dts spi-max-frequency = 0x989680). Scans hardware GCC s4 DFS[0..7] for an exact
// <=10 MHz entry (e.g. 100 MHz / 10 or 50 MHz / 5) and prefers 9.6 MHz (DFS[0] 19.2 MHz / 2,
// zero PLL switch) as immediate fallback. Verifies BOTH internal GENI loopback AND 3x
// consecutive live GT9966 FW-version checksum + byte-exact reads before committing!
__attribute__((noinline))
static void upgradeSpiToStockRate(GoodixSession *s, uint32_t fwAddr, const GoodixFwVersion &refFw) {
    struct Cand { uint32_t speedHz; uint32_t sclkHz; uint32_t dfs; };
    Cand cands[4] = {};
    uint32_t nCand = 0u;

    // 1. Check GCC s4 DFS[1..7] for a clean <=10 MHz rate (strictly better than 9.6 MHz)
    uint32_t bestDfs = 0u, bestSclk = 0u, bestActual = 0u;
    for (uint32_t i = 1u; i < 8u; ++i) {
        uint64_t hz = dfsLevelHz(s->gccS4.rd32(0x3dc + 0x1c + i * 4u),
                                 s->gccS4.rd32(0x3dc + 0x5c + i * 4u),
                                 s->gccS4.rd32(0x3dc + 0x9c + i * 4u));
        if (hz < 10000000ULL || hz > 200000000ULL) continue;
        uint32_t sclk = static_cast<uint32_t>(hz);
        uint32_t div = (sclk + 9999999u) / 10000000u;
        if (div == 0u) div = 1u;
        uint32_t actual = sclk / div;
        if (actual <= 10000000u && actual > 9600000u && actual > bestActual) {
            bestActual = actual;
            bestSclk = sclk;
            bestDfs = i;
        }
    }
    if (bestActual > 9600000u) {
        cands[nCand++] = { 10000000u, bestSclk, bestDfs };
    }
    // 2. 9.6 MHz on DFS[0] (19.2 MHz / 2 — zero PLL/DFS switch!)
    cands[nCand++] = { 9600000u, 19200000u, 0u };
    // 3. Guaranteed safe fallback: 4.8 MHz
    cands[nCand++] = { 4800000u, 19200000u, 0u };

    const uint8_t ltx[16] = { 0xA5, 0x5A, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
    for (uint32_t c = 0; c < nCand; ++c) {
        if (geni_spi_set_clock(&s->spi, cands[c].speedHz, cands[c].sclkHz, cands[c].dfs) != 0 ||
            geni_spi_setup(&s->spi, 0u, 0u) != 0) {
            continue;
        }
        IODelay(200);
        uint8_t lrx[16] = {};
        s->se.wr32(SE_SPI_LOOPBACK, GENI_LOOPBACK_ENABLE);
        int lrc = geni_spi_transfer(&s->spi, ltx, lrx, sizeof(ltx), 0);
        s->se.wr32(SE_SPI_LOOPBACK, 0);
        bool lbOk = (lrc == 0 && memcmp(ltx, lrx, sizeof(ltx)) == 0);
        bool fwMatch = lbOk;
        for (unsigned t = 0; fwMatch && t < 3u; ++t) {
            GoodixFwVersion probeFw = {};
            if (!goodixSpiRead(*s, fwAddr, &probeFw, sizeof(probeFw), s->dummyLen) ||
                !goodixChecksumValid(reinterpret_cast<const uint8_t *>(&probeFw), sizeof(probeFw)) ||
                memcmp(&probeFw, &refFw, sizeof(probeFw)) != 0) {
                fwMatch = false;
            }
        }
        uint32_t div = (cands[c].sclkHz + cands[c].speedHz - 1u) / cands[c].speedHz;
        uint32_t actualKhz = (div > 0u) ? (cands[c].sclkHz / div / 1000u) : 0u;
        IOLog("OPD2515-TOUCH: SPI upgrade try %u kHz (dfs=%u sclk=%u kHz div=%u): loopback=%u fw3x=%u\n",
              actualKhz, cands[c].dfs, cands[c].sclkHz / 1000u, div, lbOk ? 1u : 0u, fwMatch ? 1u : 0u);
        if (fwMatch) {
            gSpiActiveKhz = actualKhz;
            gSpiActiveDfs = cands[c].dfs;
            return;
        }
    }
    geni_spi_set_clock(&s->spi, 4800000u, 19200000u, 0u);
    geni_spi_setup(&s->spi, 0u, 0u);
    gSpiActiveKhz = 4800u;
    gSpiActiveDfs = 0u;
}

void touchBringupThread(void *, wait_result_t) {
    // Wait until display is published AND first frame has been presented (or 8s post-display
    // fallback) so early OS/SystemOS/App/Data APFS mounts & GPU bring-up NEVER race IOKit/OSKext!
    for (unsigned ms = 0; ms < 15000 && native_legacy_stage != 10; ms += 100) {
        IOSleep(100);
    }
    for (unsigned ms = 0; ms < 8000 && native_legacy_retirement_calls == 0; ms += 100) {
        IOSleep(100);
    }
    IOSleep(300);
    IOLog("OPD2515-TOUCH: === Stage 5B.2 GT9966 SPI Bring-up Starting (fb_stage=%u retire=%u) ===\n",
          native_legacy_stage, native_legacy_retirement_calls);

    GoodixSession *s = new GoodixSession();
    if (!s) return;
    opd2515_touch::initHbpEngine(s->hbp);
    gSession = s;

    uint32_t vddiAddr = findCmdDbAddr("L4B_E0");
    uint32_t avddAddr = findCmdDbAddr("L9B_E0");
    if (!vddiAddr || !avddAddr) {
        IOLog("OPD2515-TOUCH: cmd-db missing L4B_E0(0x%x) or L9B_E0(0x%x)\n", vddiAddr, avddAddr);
        return;
    }

    // 1. Map TLMM, GCC, QUP1 wrap & SE4
    if (!s->tlmmSpi.open(kTlmmPhys + 48ULL * kTlmmStride, 4ULL * kTlmmStride) ||
        !s->tlmmIrq.open(kTlmmPhys + 55ULL * kTlmmStride, 0x1000) ||
        !s->tlmmRst.open(kTlmmPhys + 161ULL * kTlmmStride, 0x1000) ||
        !s->gccS4.open(kGccPhys + 0x18000, 0x1000) ||
        !s->gccVote.open(kGccPhys + 0x52000, 0x1000) ||
        !s->wrap.open(kQupWrap1Phys, 0x2000) ||
        !s->se.open(kQupSe4Phys, 0x4000)) {
        IOLog("OPD2515-TOUCH: MMIO map failed\n");
        return;
    }

    // 2. Hold GT9966 in reset (gpio161 output LOW), configure IRQ pull-up & SPI4 pins (func=1).
    //    CRITICAL (pinctrl-msm.c + Boot #34/#36): gpio48..51 have EGPIO_PRESENT (bit 11 = 1);
    //    we MUST set EGPIO_ENABLE (bit 12 = 1) to claim pin ownership for APPS TLMM / QUP1 SE4!
    auto setTlmmPin = [](const Region &r, uint32_t off, uint32_t cfg) {
        uint32_t cur = r.rd32(off);
        if (cur & (1u << 11)) cfg |= (1u << 12); // claim ownership from eGPIO when EGPIO_PRESENT=1
        r.wr32(off, cfg);
    };
    s->tlmmRst.wr32(0x04, 0u);                              // out = 0
    setTlmmPin(s->tlmmRst, 0x00, (1u << 9) | (3u << 6));    // OE=1, 8mA, no pull
    setTlmmPin(s->tlmmIrq, 0x00, (3u << 6) | 3u);           // input, 8mA, pull-up
    setTlmmPin(s->tlmmSpi, 0u * kTlmmStride, (1u << 2) | (1u << 6)); // gpio48 MISO: func=1, 4mA
    setTlmmPin(s->tlmmSpi, 1u * kTlmmStride, (1u << 2) | (1u << 6)); // gpio49 MOSI: func=1, 4mA
    setTlmmPin(s->tlmmSpi, 2u * kTlmmStride, (1u << 2) | (2u << 6)); // gpio50 CLK:  func=1, 6mA
    setTlmmPin(s->tlmmSpi, 3u * kTlmmStride, (1u << 2) | (1u << 6)); // gpio51 CS:   func=1, 4mA
    IOLog("OPD2515-TOUCH: TLMM SPI4 claimed: g48=0x%08x g49=0x%08x g50=0x%08x g51=0x%08x\n",
          s->tlmmSpi.rd32(0u * kTlmmStride), s->tlmmSpi.rd32(1u * kTlmmStride),
          s->tlmmSpi.rd32(2u * kTlmmStride), s->tlmmSpi.rd32(3u * kTlmmStride));

    // 3. Power on VDDIO (1.80V) & AVDD (2.96V) via RPMh active TCS 2
    if (!enableTouchRails(vddiAddr, avddAddr)) {
        IOLog("OPD2515-TOUCH: rail enable failed\n");
        return;
    }

    // 4. Vote GCC QUP1 wrap + S4 clock ON and verify CLK_OFF clears
    constexpr uint32_t kVoteBits = (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 26);
    s->gccVote.wr32(0x008, s->gccVote.rd32(0x008) | kVoteBits);
    bool s4On = false;
    for (unsigned i = 0; i < 2000; ++i) {
        if ((s->gccS4.rd32(0x3cc) & (1u << 31)) == 0) { s4On = true; break; }
        IODelay(10);
    }
    IOLog("OPD2515-TOUCH: GCC S4 vote -> cbcr=0x%08x (on=%u)\n", s->gccS4.rd32(0x3cc), s4On ? 1u : 0u);
    if (!s4On) return;

    // 5. Allocate physically contiguous 32 KiB DMA buffer below 36-bit and configure apps-smmu CB79
    s->dmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        2 * kDmaHalfBytes,
        0xfffffff000ULL);
    if (!s->dmaMem || s->dmaMem->prepare() != kIOReturnSuccess) {
        IOLog("OPD2515-TOUCH: DMA buffer allocation failed\n");
        return;
    }
    addr64_t segLen = 0;
    s->dmaPhys = s->dmaMem->getPhysicalSegment(0, &segLen);
    s->dmaVirt = static_cast<uint8_t *>(s->dmaMem->getBytesNoCopy());
    if (!s->dmaVirt || !s->dmaPhys || segLen < 2 * kDmaHalfBytes) {
        IOLog("OPD2515-TOUCH: DMA physical segment invalid (phys=0x%llx len=%llu)\n",
              static_cast<unsigned long long>(s->dmaPhys), static_cast<unsigned long long>(segLen));
        return;
    }
    memset(s->dmaVirt, 0, 2 * kDmaHalfBytes);
    cacheRange(s->dmaVirt, 2 * kDmaHalfBytes, 1);
    IOLog("OPD2515-TOUCH: DMA buffer phys=0x%llx len=%llu\n",
          static_cast<unsigned long long>(s->dmaPhys), static_cast<unsigned long long>(segLen));

    if (!configureSmmuBypassForQup1(s->dmaPhys, 2 * kDmaHalfBytes)) {
        return;
    }

    // 6. Initialize QcomGeniSpi in SE-DMA polled mode @ 2.4 MHz (DFS[0] = 19.2 MHz / 8)
    s->spi.se = (struct geni_io){ reinterpret_cast<void *>(s->se.va), geniIoRd, geniIoWr, geniDelayUs };
    s->spi.wrapper = (struct geni_io){ reinterpret_cast<void *>(s->wrap.va), geniIoRd, geniIoWr, geniDelayUs };
    s->spi.use_dma = 1;
    s->spi.poll_only = 2;
    s->spi.poll_limit = 400000;
    s->spi.dma.ctx = nullptr;
    s->spi.dma.clean = dmaClean;
    s->spi.dma.clean_inval = dmaCleanInval;
    s->spi.dma.inval = dmaInval;
    s->spi.dma.tx_virt = s->dmaVirt;
    s->spi.dma.rx_virt = s->dmaVirt + kDmaHalfBytes;
    s->spi.dma.tx_phys = s->dmaPhys;
    s->spi.dma.rx_phys = s->dmaPhys + kDmaHalfBytes;
    s->spi.dma.size = kDmaHalfBytes;

    int rc = geni_spi_init(&s->spi);
    if (rc != 0) {
        IOLog("OPD2515-TOUCH: geni_spi_init failed rc=%d\n", rc);
        return;
    }
    // Try 4.8 MHz SPI (19.2 MHz / 4) for ~5 ms full 32x48 frame reads; fall back to 2.4 MHz if loopback fails.
    bool spiFast = (geni_spi_set_clock(&s->spi, 4800000u, 19200000u, 0u) == 0 && geni_spi_setup(&s->spi, 0u, 0u) == 0);
    if (!spiFast) {
        rc = geni_spi_set_clock(&s->spi, 2400000u, 19200000u, 0u);
        if (rc == 0) rc = geni_spi_setup(&s->spi, 0u, 0u);
        if (rc != 0) {
            IOLog("OPD2515-TOUCH: geni_spi clock/setup failed rc=%d\n", rc);
            return;
        }
    }

    // 7. Internal GENI SPI SE-DMA loopback self-test (verifies SMMU + SE-DMA end-to-end!)
    {
        uint8_t ltx[16] = { 0xA5, 0x5A, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE, 0xF0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 };
        uint8_t lrx[16] = {};
        s->se.wr32(SE_SPI_LOOPBACK, GENI_LOOPBACK_ENABLE);
        int lrc = geni_spi_transfer(&s->spi, ltx, lrx, sizeof(ltx), 0);
        s->se.wr32(SE_SPI_LOOPBACK, 0);
        bool match = (lrc == 0 && memcmp(ltx, lrx, sizeof(ltx)) == 0);
        if (!match && spiFast) {
            geni_spi_set_clock(&s->spi, 2400000u, 19200000u, 0u);
            geni_spi_setup(&s->spi, 0u, 0u);
            s->se.wr32(SE_SPI_LOOPBACK, GENI_LOOPBACK_ENABLE);
            lrc = geni_spi_transfer(&s->spi, ltx, lrx, sizeof(ltx), 0);
            s->se.wr32(SE_SPI_LOOPBACK, 0);
            match = (lrc == 0 && memcmp(ltx, lrx, sizeof(ltx)) == 0);
            spiFast = false;
        }
        IOLog("OPD2515-TOUCH: GENI SE-DMA loopback (%s): rc=%d match=%u rx=%02x%02x%02x%02x\n",
              spiFast ? "4.8MHz" : "2.4MHz", lrc, match ? 1u : 0u, lrx[0], lrx[1], lrx[2], lrx[3]);
        if (!match) return;
    }

    // 8. Release GT9966 reset HIGH, wait 5 ms -> dev_confirm (0xAA @ 0x10000) -> wait 120 ms
    s->tlmmRst.wr32(0x04, 2u); // out = 1 (HIGH)
    IOSleep(5);
    {
        uint8_t wbuf[4] = { 0xAA, 0xAA, 0xAA, 0xAA };
        uint8_t rbuf[4] = {};
        bool confirmed = false;
        for (unsigned tries = 0; tries < 5; ++tries) {
            goodixSpiWrite(*s, kGoodixBootOptAddr, wbuf, 4);
            IOSleep(1);
            if (goodixSpiRead(*s, kGoodixBootOptAddr, rbuf, 4, 3) && memcmp(wbuf, rbuf, 4) == 0) {
                confirmed = true;
                break;
            }
            IOSleep(2);
        }
        IOLog("OPD2515-TOUCH: GT9966 dev_confirm(0x10000): ok=%u rx=%02x%02x%02x%02x rst_io=0x%x irq_io=0x%x\n",
              confirmed ? 1u : 0u, rbuf[0], rbuf[1], rbuf[2], rbuf[3],
              s->tlmmRst.rd32(0x04), s->tlmmIrq.rd32(0x04));
    }
    IOSleep(120);

    // 9. Read Goodix GT9966 firmware version (try Berlin-D dummy=3 @0x10014, then dummy=4 / Berlin-A)
    GoodixFwVersion fw = {};
    bool fwOk = false;
    uint32_t icInfoAddr = kGoodixIcInfoAddrD;
    uint32_t matchedFwAddr = kGoodixFwVerAddrD;
    const struct { uint32_t fwAddr; uint32_t icAddr; unsigned dummy; const char *tag; } probes[] = {
        { kGoodixFwVerAddrD, kGoodixIcInfoAddrD, 3, "Berlin-D(d3)" },
        { kGoodixFwVerAddrD, kGoodixIcInfoAddrD, 4, "Berlin-D(d4)" },
        { kGoodixFwVerAddrA, kGoodixIcInfoAddrA, 4, "Berlin-A(d4)" },
    };
    for (unsigned p = 0; p < 3; ++p) {
        memset(&fw, 0, sizeof(fw));
        if (!goodixSpiRead(*s, probes[p].fwAddr, &fw, sizeof(fw), probes[p].dummy)) continue;
        bool csum = goodixChecksumValid(reinterpret_cast<const uint8_t *>(&fw), sizeof(fw));
        char romPid[7] = {}, patchPid[9] = {};
        memcpy(romPid, fw.rom_pid, 6);
        memcpy(patchPid, fw.patch_pid, 8);
        for (int i = 0; i < 6; ++i) if (romPid[i] < 0x20 || romPid[i] > 0x7e) romPid[i] = '.';
        for (int i = 0; i < 8; ++i) if (patchPid[i] < 0x20 || patchPid[i] > 0x7e) patchPid[i] = '.';
        IOLog("OPD2515-TOUCH: FW probe %s @0x%x: csum=%u rom='%s'(%02x%02x%02x) patch='%s'(%02x%02x%02x%02x) sensor=%u\n",
              probes[p].tag, probes[p].fwAddr, csum ? 1u : 0u,
              romPid, fw.rom_vid[0], fw.rom_vid[1], fw.rom_vid[2],
              patchPid, fw.patch_vid[0], fw.patch_vid[1], fw.patch_vid[2], fw.patch_vid[3],
              fw.sensor_id);
        if (csum && !isAllSame(reinterpret_cast<const uint8_t *>(&fw), sizeof(fw), 0x00) &&
            !isAllSame(reinterpret_cast<const uint8_t *>(&fw), sizeof(fw), 0xFF)) {
            s->dummyLen = probes[p].dummy;
            icInfoAddr = probes[p].icAddr;
            matchedFwAddr = probes[p].fwAddr;
            fwOk = true;
            break;
        }
    }
    if (!fwOk) {
        IOLog("OPD2515-TOUCH: GT9966 FW version read did not match checksum; stopping probe\n");
        return;
    }

    // 10. Read ic_info & extract runtime touch_data_addr
    uint8_t icBuf[512] = {};
    if (!goodixSpiRead(*s, icInfoAddr, icBuf, 2, s->dummyLen)) return;
    uint16_t icLen = le16(icBuf);
    IOLog("OPD2515-TOUCH: ic_info @0x%x len=%u\n", icInfoAddr, icLen);
    if (icLen < 64 || icLen > sizeof(icBuf)) return;
    if (!goodixSpiRead(*s, icInfoAddr, icBuf, icLen, s->dummyLen)) return;

    uint32_t touchAddr = 0, frameAddr = 0, cmdAddr = 0, cfgId = 0;
    uint16_t headLen = 8, pointLen = 8;
    uint8_t drvSen[4] = {};
    if (!parseIcInfo(icBuf, sizeof(icBuf), &touchAddr, &frameAddr, &cmdAddr, &cfgId, &headLen, &pointLen, drvSen)) {
        return;
    }
    if (headLen < 8 || headLen > 32) headLen = 8;
    if (pointLen < 8 || pointLen > 32) pointLen = 8;
    s->touchDataAddr = touchAddr;
    s->frameDataAddr = frameAddr;
    s->cmdAddr = cmdAddr;
    s->cfgId = cfgId;
    s->drvNum = drvSen[0]; s->senNum = drvSen[1]; s->btnNum = drvSen[2]; s->forceNum = drvSen[3];
    s->headLen = headLen;
    s->pointLen = pointLen;
    gTouchReady = 1;
    upgradeSpiToStockRate(s, matchedFwAddr, fw);
    IOLog("OPD2515-TOUCH: GT9966 READY! spi=%u kHz(dfs=%u) cfg_id=0x%08x drv=%u sen=%u touch_data=0x%x(hdr=%u pt=%u) frame_data=0x%x cmd=0x%x irq_io=0x%x\n",
          gSpiActiveKhz, gSpiActiveDfs, cfgId, s->drvNum, s->senNum, touchAddr, headLen, pointLen, frameAddr, cmdAddr, s->tlmmIrq.rd32(0x04));

    // Start macOS 27.3 IOHIDDevice Touch Screen publisher asynchronously (after root/SystemOS/WS are up).
    opd2515_touch_hid_start();

    // 11. Live coordinate polling loop (8 ms interval): reads GT9966 touch packets, handles
    //     queued live USB-C serial SPI/cmd/RPMh diagnostic actions safely on this thread,
    //     applies runtime-tunable axis mapping, and pushes via seqlock + sink to HID.
    uint32_t prevCount = 0;
    uint32_t moveSeq = 0;
    bool desktopRecalDone = false;
    for (;;) {
        if (__atomic_load_n(&gTouchSleeping, __ATOMIC_ACQUIRE) != 0u) {
            IOSleep(200);
            continue;
        }
        gLastIrqIo = s->tlmmIrq.rd32(0x04);
        gLastRstIo = s->tlmmRst.rd32(0x04);

        uint32_t act = __atomic_load_n(&gActKind, __ATOMIC_ACQUIRE);
        if (act != kActNone) {
            if (act == kActDump) {
                uint8_t snap[24] = {}, fsnap[24] = {}, csnap[16] = {};
                bool sok = goodixSpiRead(*s, s->touchDataAddr, snap, sizeof(snap), s->dummyLen);
                bool fok = s->frameDataAddr ? goodixSpiRead(*s, s->frameDataAddr, fsnap, sizeof(fsnap), s->dummyLen) : false;
                bool cok = s->cmdAddr ? goodixSpiRead(*s, s->cmdAddr, csnap, sizeof(csnap), s->dummyLen) : false;
                sm8845_usbcon_printf(
                    "\r\n[touch] dump irq=0x%x rst=0x%x | touch@0x%x(ok=%u):\r\n"
                    "  hdr: %02x %02x %02x %02x %02x %02x %02x %02x (csum=%u)\r\n"
                    "  pt0: %02x %02x %02x %02x %02x %02x %02x %02x\r\n"
                    "  cmd@0x%x(ok=%u): %02x %02x %02x %02x %02x %02x %02x %02x\r\n"
                    "  frm@0x%x(ok=%u): %02x %02x %02x %02x %02x %02x %02x %02x | %02x %02x %02x %02x %02x %02x %02x %02x\r\n",
                    gLastIrqIo, gLastRstIo, s->touchDataAddr, sok ? 1u : 0u,
                    snap[0], snap[1], snap[2], snap[3], snap[4], snap[5], snap[6], snap[7],
                    goodixChecksumValid(snap, headLen) ? 1u : 0u,
                    snap[8], snap[9], snap[10], snap[11], snap[12], snap[13], snap[14], snap[15],
                    s->cmdAddr, cok ? 1u : 0u,
                    csnap[0], csnap[1], csnap[2], csnap[3], csnap[4], csnap[5], csnap[6], csnap[7],
                    s->frameDataAddr, fok ? 1u : 0u,
                    fsnap[0], fsnap[1], fsnap[2], fsnap[3], fsnap[4], fsnap[5], fsnap[6], fsnap[7],
                    fsnap[8], fsnap[9], fsnap[10], fsnap[11], fsnap[12], fsnap[13], fsnap[14], fsnap[15]);
            } else if (act == kActSpiRead) {
                uint8_t rbuf[64] = {};
                uint32_t rlen = gActLen > 64 ? 64 : gActLen;
                bool ok = goodixSpiRead(*s, gActAddr, rbuf, rlen, s->dummyLen);
                sm8845_usbcon_printf("\r\n[touch] spi r 0x%x len=%u ok=%u:\r\n", gActAddr, rlen, ok ? 1u : 0u);
                for (uint32_t off = 0; ok && off < rlen; off += 16) {
                    char hex[64] = {};
                    int pos = 0;
                    for (uint32_t j = 0; j < 16 && off + j < rlen; ++j) {
                        pos += snprintf(hex + pos, sizeof(hex) - static_cast<size_t>(pos), "%02x ", rbuf[off + j]);
                    }
                    sm8845_usbcon_printf("  +%02x: %s\r\n", off, hex);
                }
            } else if (act == kActSpiWrite) {
                bool ok = goodixSpiWrite(*s, gActAddr, gActBuf, gActLen);
                sm8845_usbcon_printf("\r\n[touch] spi w 0x%x len=%u ok=%u\r\n", gActAddr, gActLen, ok ? 1u : 0u);
            } else if (act == kActSendCmd) {
                // Goodix Berlin-D brl_send_cmd format: [0x00, 0x00, len, cmd, data..., u8_le_csum(2)]
                uint8_t pkt[24] = {};
                uint32_t dataLen = gActLen > 1 ? (gActLen - 1u) : 0u;
                uint8_t cmdLen = static_cast<uint8_t>(4u + dataLen);
                pkt[0] = 0x00; // state
                pkt[1] = 0x00; // ack
                pkt[2] = cmdLen;
                pkt[3] = gActBuf[0]; // cmd
                for (uint32_t i = 0; i < dataLen; ++i) pkt[4 + i] = gActBuf[1 + i];
                uint32_t sum = 0;
                for (uint32_t i = 2; i < static_cast<uint32_t>(cmdLen); ++i) sum += pkt[i];
                pkt[cmdLen]     = static_cast<uint8_t>(sum & 0xffu);
                pkt[cmdLen + 1] = static_cast<uint8_t>((sum >> 8) & 0xffu);
                bool wok = goodixSpiWrite(*s, s->cmdAddr, pkt, static_cast<size_t>(cmdLen) + 2u);
                uint8_t ack[16] = {};
                bool acked = false;
                for (unsigned tries = 0; wok && tries < 25; ++tries) {
                    IOSleep(4);
                    if (goodixSpiRead(*s, s->cmdAddr, ack, 8, s->dummyLen) && ack[1] == 0x80u) {
                        acked = true;
                        break;
                    }
                }
                sm8845_usbcon_printf(
                    "\r\n[touch] cmd 0x%02x @0x%x wok=%u acked=%u | sent=%02x %02x %02x %02x %02x %02x | rb=%02x %02x %02x %02x %02x %02x %02x %02x\r\n",
                    gActBuf[0], s->cmdAddr, wok ? 1u : 0u, acked ? 1u : 0u,
                    pkt[0], pkt[1], pkt[2], pkt[3], pkt[4], pkt[5],
                    ack[0], ack[1], ack[2], ack[3], ack[4], ack[5], ack[6], ack[7]);
            } else if (act == kActReset) {
                s->tlmmRst.wr32(0x04, 0u);
                IOSleep(10);
                s->tlmmRst.wr32(0x04, 2u);
                IOSleep(5);
                uint8_t wbuf[4] = { 0xAA, 0xAA, 0xAA, 0xAA }, rbuf[4] = {};
                bool confirmed = false;
                for (unsigned tries = 0; tries < 5; ++tries) {
                    goodixSpiWrite(*s, kGoodixBootOptAddr, wbuf, 4);
                    IOSleep(1);
                    if (goodixSpiRead(*s, kGoodixBootOptAddr, rbuf, 4, 3) && memcmp(wbuf, rbuf, 4) == 0) {
                        confirmed = true;
                        break;
                    }
                    IOSleep(2);
                }
                IOSleep(120);
                sm8845_usbcon_printf("\r\n[touch] reset done: confirm=%u rx=%02x%02x%02x%02x irq=0x%x rst=0x%x\r\n",
                                     confirmed ? 1u : 0u, rbuf[0], rbuf[1], rbuf[2], rbuf[3],
                                     s->tlmmIrq.rd32(0x04), s->tlmmRst.rd32(0x04));
            } else if (act == kActRpmh) {
                uint32_t addr = findCmdDbAddr(gActName);
                if (!addr) {
                    sm8845_usbcon_printf("\r\n[touch] rpmh '%s' not found in cmd-db\r\n", gActName);
                } else {
                    Region rsc;
                    uint32_t st = 0;
                    bool ok = rsc.open(kAppsRscDrv2, 0x2000) && rpmhSendActiveTcs2(rsc, addr + gActOff, gActVal, &st);
                    sm8845_usbcon_printf("\r\n[touch] rpmh '%s' (0x%05x+%u)=%u -> ok=%u cmd_stat=0x%x\r\n",
                                         gActName, addr, gActOff, gActVal, ok ? 1u : 0u, st);
                }
            } else if (act == kActPenOn || act == kActPenOff) {
                const bool on = (act == kActPenOn);
                uint32_t addr = findCmdDbAddr("C11A_E0");
                uint32_t st = 0u;
                bool cok = false;
                if (addr) {
                    Region rsc;
                    cok = rsc.open(kAppsRscDrv2, 0x2000) && rpmhSendActiveTcs2(rsc, addr + 4u, on ? 1u : 0u, &st);
                }
                const uint8_t cA4[2] = {0xa4u, static_cast<uint8_t>(on ? 1u : 0u)};
                const uint8_t c6A[2] = {0x6au, 0x02u};
                bool a1 = sendGoodixCmdSync(*s, cA4, 2u, nullptr);
                bool a2 = on ? sendGoodixCmdSync(*s, c6A, 2u, nullptr) : true;
                sm8845_usbcon_printf("\r\n[touch-pen] pen %s: clk=%u(st=0x%x) a4=%u 6a=%u\r\n",
                                     on ? "ON" : "OFF", cok ? 1u : 0u, st, a1 ? 1u : 0u, a2 ? 1u : 0u);
            }
            __atomic_store_n(&gActKind, kActNone, __ATOMIC_RELEASE);
        }

        // Oplus HBP GT9966 Host-Based Processing: read 20-byte header + 32x48 uint16 mutual-capacitance
        // matrix from frame_data_addr (0x1036c, 3092 bytes in one SE-DMA burst), compute auto-calibrated
        // baseline + 2D sub-pixel weighted centroids (up to 5 fingers), and push to HID!
        // Auto-recalibrate once WindowServer renders its first desktop frame (OLED scan noise drops
        // from boot-text ~400 counts to +-8 counts once the desktop framebuffer is live).
        if (!desktopRecalDone && native_legacy_retirement_calls > 0) {
            desktopRecalDone = true;
            s->baseReady = false;
            s->baseCount = 0;
            s->downStreak = 0;
            prevCount = 0;
            memset(s->baseFp, 0, sizeof(s->baseFp));
            opd2515_touch::resetHbpTracks(s->hbp);
            IOLog("OPD2515-TOUCH: desktop active (retire=%u) -> auto-recalibrating 32x48 baseline\n",
                  native_legacy_retirement_calls);
        }

        if (__atomic_exchange_n(&gRecalReq, 0u, __ATOMIC_ACQ_REL) != 0) {
            s->baseReady = false;
            s->baseCount = 0;
            memset(s->baseFp, 0, sizeof(s->baseFp));
            opd2515_touch::resetHbpTracks(s->hbp);
            sm8845_usbcon_printf("[touch] recalibrating 32x48 baseline...\r\n");
        }

        // Drain 8-slot lock-free pen downlink command queue (handles rapid BLE notify bursts like 6a 02 + 69 03 + 6d 41)
        while (__atomic_load_n(&gPenCmdHead, __ATOMIC_RELAXED) != __atomic_load_n(&gPenCmdTail, __ATOMIC_ACQUIRE)) {
            uint32_t h = gPenCmdHead & 7u;
            uint8_t clen = gPenCmdQ[h].len;
            uint8_t cbuf[16];
            memcpy(cbuf, gPenCmdQ[h].data, clen);
            __atomic_store_n(&gPenCmdHead, gPenCmdHead + 1u, __ATOMIC_RELEASE);
            bool ok = sendGoodixCmdSync(*s, cbuf, clen, nullptr);
            if (clen >= 2u) {
                sm8845_usbcon_printf("[touch-pen] qcmd %02x %02x (%uB) -> ok=%u\r\n", cbuf[0], cbuf[1], clen, ok ? 1u : 0u);
            }
        }

        // 40 ms lift timeout if stylus leaves proximity and GT9966 stops emitting type=0x05 frames
        if (gStylusFilter.active) {
            uint64_t nowAbs = mach_absolute_time();
            uint64_t lastAbs = gStylusLastAbs;
            if (nowAbs > lastAbs) {
                uint64_t dtNs = 0ULL;
                absolutetime_to_nanoseconds(nowAbs - lastAbs, &dtNs);
                if (dtNs >= 40000000ULL) {
                    const uint16_t lx = static_cast<uint16_t>(gStylusLastX);
                    const uint16_t ly = static_cast<uint16_t>(gStylusLastY);
                    gStylusFilter.reset();
                    gStylusLastInR = 0; gStylusLastTip = 0;
                    gStylusEmitCnt = gStylusEmitCnt + 1u;
                    opd2515_touch_hid_stylus(0u, lx, ly, 0u, 0, 0, nowAbs);
                }
            }
        }

        // Short 16-byte header poll (~20 us @ 9.6-10 MHz, matching stock brld_get_framedata)
        // avoids wasting 2.5-5.1 ms reading the full 3092 B matrix when no new frame is ready!
        uint8_t hdrPeek[16] = {};
        if (!goodixSpiRead(*s, s->frameDataAddr, hdrPeek, sizeof(hdrPeek), s->dummyLen)) {
            gTouchSpiErr = gTouchSpiErr + 1;
            IOSleep(4);
            continue;
        }
        uint16_t peekSeq = le16(hdrPeek + 12);
        if (hdrPeek[0] != 0x80u || peekSeq == s->lastFrameSeq) {
            gHdrPollMisses = gHdrPollMisses + 1;
            uint64_t retryAbs = 0ULL;
            nanoseconds_to_absolutetime(500000ULL, &retryAbs); // 500 us fine poll
            clock_delay_until(mach_absolute_time() + retryAbs);
            continue;
        }

        const uint16_t peekFlen = le16(hdrPeek + 6);
        const bool isPenOrUplink = (hdrPeek[1] == 0x05u) || ((hdrPeek[9] & 0x10u) != 0u);
        const bool wantPenTrace = (__atomic_load_n(&gPenTrace, __ATOMIC_ACQUIRE) > 0u) &&
                                  (isPenOrUplink || __atomic_load_n(&gPenTraceAll, __ATOMIC_ACQUIRE) != 0u);
        size_t reqReadLen = GoodixSession::kFrameReadLen;
        if ((wantPenTrace || isPenOrUplink) && peekFlen > 0u) {
            reqReadLen = (peekFlen <= GoodixSession::kFrameMaxReadLen)
                             ? static_cast<size_t>(peekFlen)
                             : static_cast<size_t>(GoodixSession::kFrameMaxReadLen);
        }
        const uint64_t spiT0 = mach_absolute_time();
        const size_t prefix = 1u + 4u + s->dummyLen;
        const size_t totalLen = prefix + reqReadLen;
        memset(s->frameTx, 0, totalLen);
        s->frameTx[0] = kGoodixSpiReadFlag;
        s->frameTx[1] = static_cast<uint8_t>(s->frameDataAddr >> 24);
        s->frameTx[2] = static_cast<uint8_t>(s->frameDataAddr >> 16);
        s->frameTx[3] = static_cast<uint8_t>(s->frameDataAddr >> 8);
        s->frameTx[4] = static_cast<uint8_t>(s->frameDataAddr);
        for (unsigned i = 0; i < s->dummyLen; ++i) s->frameTx[5 + i] = 0xFF;

        const uint32_t firstUs = (totalLen >= 2000u && gSpiActiveKhz >= 9600u)
                                     ? __atomic_load_n(&gSpiFirstSleepUs, __ATOMIC_RELAXED)
                                     : 0u;
        __atomic_store_n(&gFrameDmaFirstUs, firstUs, __ATOMIC_RELAXED);
        __atomic_store_n(&gFrameDmaSleeps, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&gInFrameDma, 1u, __ATOMIC_RELEASE);
        int frc = geni_spi_transfer(&s->spi, s->frameTx, s->frameRx, totalLen, 0);
        __atomic_store_n(&gInFrameDma, 0u, __ATOMIC_RELEASE);
        if (frc != 0) {
            gTouchSpiErr = gTouchSpiErr + 1;
            IOSleep(4);
            continue;
        }
        const uint64_t captureAbs = mach_absolute_time();
        if (captureAbs > spiT0) {
            uint64_t spiNs = 0ULL;
            absolutetime_to_nanoseconds(captureAbs - spiT0, &spiNs);
            gLastSpiUs = static_cast<uint32_t>(spiNs / 1000ULL);
        }
        const uint8_t *fbuf = s->frameRx + prefix;
        uint16_t seq = le16(fbuf + 12);
        if (fbuf[0] != 0x80u || seq == s->lastFrameSeq) {
            continue;
        }
        s->lastFrameSeq = seq;
        gHbpFrames = gHbpFrames + 1;
        if (s->lastFrameAbs != 0ULL && captureAbs > s->lastFrameAbs) {
            uint64_t dtNs = 0ULL;
            absolutetime_to_nanoseconds(captureAbs - s->lastFrameAbs, &dtNs);
            uint32_t dtUs = static_cast<uint32_t>(dtNs / 1000ULL);
            if (dtUs > 0u && dtUs < 500000u) {
                opd2515_touch::recordTouchPerfSample(s->dtPerf, dtUs);
            }
        }
        s->lastFrameAbs = captureAbs;

        // Ack frame flag byte immediately so GT9966 starts capturing the next capacitive frame
        uint8_t zero = 0;
        goodixSpiWrite(*s, s->frameDataAddr, &zero, 1);

        if (fbuf[1] == 0x05u) {
            gPenFrameCnt = gPenFrameCnt + 1u;
            gPenLastType = fbuf[1];
            gPenLastFlags = fbuf[9];
            gPenLastLen = le16(fbuf + 6);
            if (wantPenTrace) {
                __atomic_fetch_sub(&gPenTrace, 1u, __ATOMIC_ACQ_REL);
                dumpPenFrameHex(fbuf, reqReadLen);
            }
            opd2515_stylus::ParsedFrame pf{};
            if (opd2515_stylus::parseType05Frame(fbuf, reqReadLen, pf)) {
                if (pf.compLen > 0u) gPenCompCnt = gPenCompCnt + 1u;
                if (pf.uplink && pf.uplinkLen >= 4u && pf.uplinkLen <= 32u) {
                    memcpy(gPenUplinkBuf, pf.uplink, pf.uplinkLen);
                    gPenUplinkLen = pf.uplinkLen;
                    gPenUplinkCnt = gPenUplinkCnt + 1u;
                    __atomic_add_fetch(&gPenUplinkSeq, 1u, __ATOMIC_RELEASE);
                }
                const uint16_t bp = static_cast<uint16_t>(__atomic_load_n(&gPenPressure, __ATOMIC_ACQUIRE) & 0xffffu);
                opd2515_stylus::StylusSample raw{}, filt{};
                opd2515_stylus::decodeStylusSample(pf, bp, gStylusAmpScratch, raw);
                if (raw.valid) {
                    gStylusValidCnt = gStylusValidCnt + 1u;
                    gStylusLastAbs = captureAbs;
                }
                if (opd2515_stylus::filterStylusSample(gStylusFilter, raw, filt)) {
                    uint8_t fl = 0u;
                    if (filt.inRange) {
                        fl |= opd2515_stylus::kFlagInRange;
                        if (filt.tipDown) fl |= opd2515_stylus::kFlagTipSwitch;
                        if (filt.buttons & 1u) fl |= opd2515_stylus::kFlagBarrelSwitch;
                    }
                    gStylusLastInR = filt.inRange ? 1u : 0u;
                    gStylusLastTip = filt.tipDown ? 1u : 0u;
                    gStylusLastX = filt.x; gStylusLastY = filt.y;
                    gStylusLastTx = filt.tiltX; gStylusLastTy = filt.tiltY;
                    uint32_t ec = gStylusEmitCnt + 1u;
                    gStylusEmitCnt = ec;
                    opd2515_touch_hid_stylus(fl, filt.x, filt.y, filt.pressure, filt.tiltX, filt.tiltY, captureAbs);
                    if (ec <= 6u || (ec % 300u) == 0u || !filt.inRange) {
                        sm8845_usbcon_printf("[touch-pen] S #%u r=%u t=%u xy=(%u,%u) p=%u tilt=(%d,%d) pk=(%d,%d)\r\n",
                                             ec, filt.inRange ? 1u : 0u, filt.tipDown ? 1u : 0u,
                                             filt.x, filt.y, filt.pressure, filt.tiltX, filt.tiltY,
                                             raw.tipPeakX, raw.tipPeakY);
                    }
                }
            }
            if (gHidEnable && native_legacy_retirement_calls > 0) {
                opd2515_touch_hid_tick();
            }
            continue;
        }
        if (fbuf[9] & 0x10u) {
            gPenUplinkCnt = gPenUplinkCnt + 1u;
            extractPenUplink(fbuf, reqReadLen);
        }
        gPenLastType = fbuf[1];
        gPenLastFlags = fbuf[9];
        gPenLastLen = le16(fbuf + 6);
        if (wantPenTrace) {
            __atomic_fetch_sub(&gPenTrace, 1u, __ATOMIC_ACQ_REL);
            dumpPenFrameHex(fbuf, reqReadLen);
            if (reqReadLen < GoodixSession::kFrameReadLen) continue;
        }

        const uint8_t *mat = fbuf + GoodixSession::kFrameHdrLen;
        constexpr uint32_t kN = GoodixSession::kMaxTaxels; // 1536

        if (!s->baseReady) {
            // Discard first 40 warm-up frames after reset/recal so AFE settles completely (~0.4s),
            // then average 16 clean frames into Q4 baseline.
            if (s->baseCount < 40u) {
                ++s->baseCount;
                IOSleep(8);
                continue;
            }
            for (uint32_t i = 0; i < kN; ++i) {
                s->baseFp[i] += static_cast<int32_t>(le16(mat + i * 2u));
            }
            if (++s->baseCount >= 56u) {
                for (uint32_t i = 0; i < kN; ++i) {
                    s->baseFp[i] = (s->baseFp[i] / 16) << 4;
                }
                s->baseReady = true;
                gPeakEverPos = 0; gPeakEverNeg = 0; gHbpAutoSign = 0;
                IOLog("OPD2515-TOUCH: HBP 32x48 baseline ready (t0=%d t768=%d seq=%u)\n",
                      s->baseFp[0] >> 4, s->baseFp[768] >> 4, seq);
            }
            IOSleep(8);
            continue;
        }

        const uint32_t rows = gLayout ? 48u : 32u;
        const uint32_t cols = gLayout ? 32u : 48u;
        const bool wantRecord = (__atomic_load_n(&gRecordFramesLeft, __ATOMIC_ACQUIRE) > 0u);
        for (uint32_t i = 0; i < kN; ++i) {
            int32_t raw = static_cast<int32_t>(le16(mat + i * 2u));
            int32_t d = raw - (s->baseFp[i] >> 4);
            s->delta[i] = d;
            if (wantRecord) s->recBuf[i] = d;
        }

        // Stage A: Foreground-masked median-seeded OLED common-mode noise rejection
        // (shared production header Opd2515TouchHbp.h -> Gate C touch_eval_bench).
        syncAndRunHbpCmr(s, rows, cols);

        int32_t maxPos = 0, maxNeg = 0;
        uint32_t posIdx = 0, negIdx = 0;
        for (uint32_t i = 0; i < kN; ++i) {
            int32_t sd = s->delta[i];
            if (sd > maxPos) { maxPos = sd; posIdx = i; }
            if (-sd > maxNeg) { maxNeg = -sd; negIdx = i; }
        }
        gLastMaxPos = maxPos;
        gLastMaxNeg = maxNeg;
        if (maxPos > gPeakEverPos) {
            gPeakEverPos = maxPos;
            if (maxPos >= gPeakEverNeg) { gPeakEverR = static_cast<int32_t>(posIdx / cols); gPeakEverC = static_cast<int32_t>(posIdx % cols); }
        }
        if (maxNeg > gPeakEverNeg) {
            gPeakEverNeg = maxNeg;
            if (maxNeg >= gPeakEverPos) { gPeakEverR = static_cast<int32_t>(negIdx / cols); gPeakEverC = static_cast<int32_t>(negIdx % cols); }
        }

        int32_t signCfg = gSign;
        int32_t effSign = signCfg;
        if (effSign == 0) {
            if (gHbpAutoSign == 0 && (maxPos >= gThresh || maxNeg >= gThresh)) {
                gHbpAutoSign = (maxNeg >= maxPos) ? -1 : 1;
                sm8845_usbcon_printf("[touch] HBP autoSign=%d (pos=%d neg=%d)\r\n",
                                     gHbpAutoSign, maxPos, maxNeg);
            }
            effSign = gHbpAutoSign ? gHbpAutoSign : ((maxNeg >= maxPos) ? -1 : 1);
        }
        uint32_t peakIdx = (effSign > 0) ? posIdx : negIdx;
        int32_t peakVal  = (effSign > 0) ? maxPos : maxNeg;
        gLastPeakR = static_cast<int32_t>(peakIdx / cols);
        gLastPeakC = static_cast<int32_t>(peakIdx % cols);

        if (__atomic_exchange_n(&gHeatmapReq, 0u, __ATOMIC_ACQ_REL) != 0) {
            sm8845_usbcon_printf("\r\n[touch] heatmap seq=%u layout=%ux%u effSign=%d maxPos=%d@(%u,%u) maxNeg=%d@(%u,%u)\r\n",
                                 seq, rows, cols, effSign,
                                 maxPos, posIdx / cols, posIdx % cols,
                                 maxNeg, negIdx / cols, negIdx % cols);
            // Print top 5 taxels by active signal (reuse heap s->claimed for zero stack usage)
            memset(s->claimed, 0, sizeof(s->claimed));
            for (unsigned k = 0; k < 5; ++k) {
                int32_t best = -1; uint32_t bi = 0;
                for (uint32_t i = 0; i < kN; ++i) {
                    if (s->claimed[i]) continue;
                    int32_t v = s->delta[i] * effSign;
                    if (v > best) { best = v; bi = i; }
                }
                if (best <= 0) break;
                s->claimed[bi] = 1;
                sm8845_usbcon_printf("  #%u (r=%2u,c=%2u): raw=%5u base=%5d d=%+5d\r\n",
                                     k, bi / cols, bi % cols,
                                     static_cast<unsigned>(le16(mat + bi * 2u)),
                                     s->baseFp[bi] >> 4, s->delta[bi]);
            }
        }

        // Convert s->delta[] to positive touch strength in place
        if (effSign < 0) {
            for (uint32_t i = 0; i < kN; ++i) s->delta[i] = -s->delta[i];
        }

        const int32_t thresh = gThresh;
        // Slowly adapt baseline when screen is untouched (tracks thermal drift cleanly)
        if (peakVal < (thresh / 2) && maxPos < (thresh / 2) && maxNeg < (thresh / 2)) {
            for (uint32_t i = 0; i < kN; ++i) {
                int32_t rawFp = static_cast<int32_t>(le16(mat + i * 2u)) << 4;
                s->baseFp[i] += (rawFp - s->baseFp[i]) >> 6;
            }
        }

        uint64_t capNs = 0ULL;
        absolutetime_to_nanoseconds(captureAbs, &capNs);
        const uint32_t nowMs = static_cast<uint32_t>(capNs / 1000000ULL);

        if (wantRecord) {
            uint32_t left = __atomic_load_n(&gRecordFramesLeft, __ATOMIC_ACQUIRE);
            if (left > 0u) {
                __atomic_store_n(&gRecordFramesLeft, left - 1u, __ATOMIC_RELEASE);
                dumpRecordedHbpFrame(s, nowMs, s->hbp.cfg.displayRotation, effSign);
            }
        }

        // Stages B-E: Watershed segmentation, 2nd-moment ellipse fitting, Hungarian global
        // velocity-predicted tracking, and per-contact palm/satellite/edge-guard + single-slot cancel.
        runHbpProcessStep(s, rows, cols, nowMs);
        gPalmRejects = s->hbp.stats.palmRejects + s->hbp.stats.palmSatRejects;
        const uint32_t valid = s->hbpOut.count;
        const uint32_t cancelMask = s->hbpOut.cancelMask;

        if (valid > 0u || prevCount > 0u || cancelMask != 0u) {
            gTouchEvents = gTouchEvents + 1;
            gTouchValid = gTouchValid + 1;
            gLastCnt = valid;
            if (valid > 0u) {
                gLastRawX = s->hbpOut.rawRs[0]; gLastRawY = s->hbpOut.rawCs[0];
                gLastPxX  = s->hbpOut.xs[0];    gLastPxY  = s->hbpOut.ys[0];
            }

            opd2515_touch_seq = opd2515_touch_seq + 1;
            __asm__ volatile("dmb ish" ::: "memory");
            opd2515_touch_capture_abs = captureAbs;
            opd2515_touch_count = valid;
            opd2515_touch_cancel_mask = cancelMask;
            for (uint32_t i = 0; i < valid; ++i) {
                opd2515_touch_id[i] = s->hbpOut.ids[i];
                opd2515_touch_x[i]  = s->hbpOut.xs[i];
                opd2515_touch_y[i]  = s->hbpOut.ys[i];
                opd2515_touch_w[i]  = s->hbpOut.strengths[i];
                opd2515_touch_ew[i] = s->hbpOut.widths01Mm[i];
                opd2515_touch_eh[i] = s->hbpOut.heights01Mm[i];
            }
            __asm__ volatile("dmb ish" ::: "memory");
            opd2515_touch_seq = opd2515_touch_seq + 1;

            // Gate live HID dispatch until WindowServer has presented at least 1 desktop frame
            // so boot-text OLED scan noise never interrupts macOS auto-login.
            if (gHidEnable && native_legacy_retirement_calls > 0) {
                if (void (*sink)(void *) = __atomic_load_n(&gTouchHidSink, __ATOMIC_ACQUIRE)) {
                    sink(gTouchHidCtx);
                }
            }

            uint32_t rl = gRawLog;
            if (rl >= 1 && gLogBudget > 0 && (valid != prevCount || cancelMask != 0u || (valid > 0u && (++moveSeq % 6u) == 0))) {
                gLogBudget = gLogBudget - 1;
                if (valid > 0u) {
                    sm8845_usbcon_printf("[touch] FINGER n=%u cm=0x%x rc=(%d,%d) px=(%d,%d) %ux%u pk=%d\r\n",
                                         valid, cancelMask, s->hbpOut.rawRs[0], s->hbpOut.rawCs[0],
                                         s->hbpOut.xs[0], s->hbpOut.ys[0],
                                         s->hbpOut.widths01Mm[0], s->hbpOut.heights01Mm[0],
                                         s->hbpOut.strengths[0]);
                } else {
                    sm8845_usbcon_printf("[touch] FINGER UP (n=0 cm=0x%x)\r\n", cancelMask);
                }
            }
            prevCount = valid;
        } else {
            if (gHidEnable && native_legacy_retirement_calls > 0) {
                opd2515_touch_hid_tick();
            }
        }
        // Wake up ~2 ms before the next 120 Hz (8333 us) frame boundary anchored to spiT0 so
        // the 20 us short-header poll catches the very moment GT9966 raises 0x80!
        uint32_t tgt = gTargetPeriodUs;
        uint32_t sleepUs = (tgt > 2000u) ? (tgt - 2000u) : 0u;
        if (sleepUs > 0u) {
            uint64_t stepAbs = 0ULL;
            nanoseconds_to_absolutetime(static_cast<uint64_t>(sleepUs) * 1000ULL, &stepAbs);
            uint64_t nextDl = spiT0 + stepAbs;
            if (mach_absolute_time() < nextDl) {
                clock_delay_until(nextDl);
            }
        }
    }
}

} // namespace

extern "C" void opd2515_touch_get_hwmon(uint8_t *outReady, uint32_t *outMode,
                                        uint32_t *outFrames, uint32_t *outSpiErr,
                                        uint32_t *outSpiKhz, uint32_t *outPalmRejects) {
    if (outReady) *outReady = gTouchReady ? 1u : 0u;
    if (outMode) *outMode = opd2515_touch_hid_get_mode();
    if (outFrames) *outFrames = static_cast<uint32_t>(gHbpFrames ? gHbpFrames : gTouchEvents);
    if (outSpiErr) *outSpiErr = static_cast<uint32_t>(gTouchSpiErr);
    if (outSpiKhz) *outSpiKhz = static_cast<uint32_t>(gSpiActiveKhz);
    if (outPalmRejects) *outPalmRejects = static_cast<uint32_t>(gPalmRejects);
}

extern "C" uint32_t opd2515_touch_get_pen_uplink(uint8_t out[32], uint32_t *outLen) {
    const uint32_t seq = __atomic_load_n(&gPenUplinkSeq, __ATOMIC_ACQUIRE);
    const uint32_t len = __atomic_load_n(&gPenUplinkLen, __ATOMIC_ACQUIRE);
    if (out && len > 0u && len <= 32u) memcpy(out, gPenUplinkBuf, len);
    if (outLen) *outLen = (len <= 32u) ? len : 0u;
    return seq;
}

extern "C" int opd2515_touch_pen_set_enable(int on) {
    if (!gTouchReady || __atomic_load_n(&gActKind, __ATOMIC_ACQUIRE) != kActNone) return -1;
    __atomic_store_n(&gActKind, on ? kActPenOn : kActPenOff, __ATOMIC_RELEASE);
    return 0;
}

extern "C" int opd2515_touch_pen_send_cmd(const uint8_t *bytes, uint32_t len) {
    if (!bytes || len == 0u || len > 16u || !gTouchReady) return -1;
    uint32_t tail = __atomic_load_n(&gPenCmdTail, __ATOMIC_RELAXED);
    uint32_t head = __atomic_load_n(&gPenCmdHead, __ATOMIC_ACQUIRE);
    if ((tail - head) >= 8u) return -2;
    gPenCmdQ[tail & 7u].len = static_cast<uint8_t>(len);
    memcpy(gPenCmdQ[tail & 7u].data, bytes, len);
    __atomic_store_n(&gPenCmdTail, tail + 1u, __ATOMIC_RELEASE);
    return 0;
}

extern "C" void opd2515_touch_pen_set_pressure(uint32_t press) {
    __atomic_store_n(&gPenPressure, press, __ATOMIC_RELEASE);
}

extern "C" void opd2515_touch_probe(void) {
    uint32_t level = 0;
    if (!PE_parse_boot_argn("touchprobe", &level, sizeof(level)) || level == 0) {
        return;
    }
    IOLog("OPD2515-TOUCH: === Stage 5B Hardware Probe (touchprobe=%u) ===\n", level);
    dumpGccAndQup();
    dumpTlmmPin("SPI4_MISO", 48, false);
    dumpTlmmPin("SPI4_MOSI", 49, false);
    dumpTlmmPin("SPI4_CLK",  50, false);
    dumpTlmmPin("SPI4_CS",   51, false);
    dumpTlmmPin("TS_IRQ",    55, true);
    dumpTlmmPin("TS_RESET",  161, false);
    dumpCmdDbAndRsc();
    dumpSmmuSid();
    IOLog("OPD2515-TOUCH: === Read-Only Survey DONE ===\n");

    if (level >= 2) {
        sm8845_usbcon_register_cmd(opd2515TouchUsbconCmd);
        thread_t th = nullptr;
        if (kernel_thread_start(touchBringupThread, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        }
    }
}
