// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P Alor): Adreno 829 (gen80900) Stage 4.1/4.2 GPU & GMU Bring-up.
//
// Boot-arg `gpuprobe=N`:
//   0 (or unset): disabled (zero MMIO touches).
//   1: Stage 4.1 pure read-only survey (GCC, GPUCC, gated GMU/RSCC/CX_MISC/SMMU, cmd-db, pinned FW check).
//   2: Stage 4.2 GMU power-up -> SMMU stream 5 -> TZ gpu_init_regs -> gen80900_gmu.bin load ->
//      CM3 boot -> HFI perf/bw/start/vote -> OOB GPU set -> read real chip_id/slices/RBBM ->
//      OOB clear -> 3s heartbeat -> gmu_force_off -> gx_check -> SMMU restore -> power_back -> diff.
//   3: Same as 2, using clean Linux a6xx_gmu_shutdown (PREPARE_SLUMBER) with fallback to gmu_force_off.
//
// Hardware constants verified against OPD2515 capture/live.dts, Boot #21 RO log,
// OPD2515 ColorOS msm_kgsl.ko, and Mesa freedreno a6xx_gmu.xml / a6xx.xml.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>

#include "Opd2515Gen8Regs.h"
#include "Opd2515PowerProto.h"

using namespace opd2515_gen8;

extern "C" {
vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
void ml_io_unmap(vm_offset_t addr, vm_size_t sz);
boolean_t ml_set_interrupts_enabled(boolean_t enable);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
void opd2515_gpu_probe(void);
bool opd2515_agx_publish(const char *why);
void opd2515_agx_withdraw(const char *why);
int  opd2515_dump_ws_crash(int force);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
int  opd2515_qmp_send(const char *msg);
uint8_t opd2515_thermal_get_pressure(void);
void    opd2515_thermal_get_gpu_policy(uint8_t *outPressure, int32_t *outPassiveDeciC,
                                       int32_t *outCoolDeciC, const uint32_t **outCapTable);
uint32_t opd2515_thermal_get_profile_gen(void);
int32_t opd2515_thermal_get_gpu_deci(void);
extern "C" int opd2515_buttons_is_screen_off(void);
extern volatile uint64_t opd2515_ui_swap_abs;
extern volatile uint64_t opd2515_ui_fast_swap_abs;
extern volatile uint32_t opd2515_ui_swap_boost;
extern volatile uint64_t opd2515_ui_touch_abs;
extern volatile uint64_t opd2515_ui_hid_abs;

bool     opd2515_gpu_agx_up(void);
int      opd2515_gpu_space_create(uint32_t *space);
void     opd2515_gpu_space_destroy(uint32_t space);
int      opd2515_gpu_agx_map(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only);
int      opd2515_gpu_agx_map_cc(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only, bool cached);
uint32_t opd2515_gpu_agx_cc(void);
int      opd2515_gpu_unmap(uint32_t space, uint64_t gpuva, uint64_t size);
int      opd2515_gpu_agx_submit(uint32_t id, const uint64_t *ib, const uint32_t *dwords, uint32_t n, uint32_t *fence);
bool     opd2515_gpu_agx_done(uint32_t fence);
int      opd2515_gpu_wait(uint32_t fence, uint32_t ms);
uint64_t opd2515_gpu_agx_ticks(void);
void     opd2515_gpu_agx_facts(uint32_t *chip, uint32_t *gmem_bytes, uint64_t *gmem_base,
                               uint64_t *trap, uint64_t *va_start, uint64_t *va_size);
void     opd2515_gpu_agx_status(uint32_t *lost, uint32_t *back, uint32_t *issued, uint32_t *retired);
void     opd2515_gpu_agx_stat(void *line);
void     opd2515_gpu_register_display_wake(void (*cb)(void *ctx), void *ctx);
void     opd2515_gpu_arm_display_watch(uint32_t r0Target, uint32_t r1Target, uint32_t globalTarget, bool useSurface);
void     opd2515_gpu_disarm_display_watch(void);
void     opd2515_agx_usbcon_dump(void);
void     opd2515_agx_set_rt_nc(uint32_t on);
uint32_t opd2515_agx_get_rt_nc(void);
int      gpuAgxMapAttr(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only, uint64_t pteAttr);

// Weak hidden empty defaults overridden by SHA-pinned Opd2515GpuFirmware.o when inputs/gpu-firmware/ is present.
// visibility("hidden") ensures zero chained-fixup imports in arm64e.kernel prelink.
__attribute__((weak, visibility("hidden"))) extern const uint8_t opd2515_gmu_fw_image[1] = {0};
__attribute__((weak, visibility("hidden"))) extern const uint64_t opd2515_gmu_fw_size = 0;
__attribute__((weak, visibility("hidden"))) extern const uint8_t opd2515_sqe_fw_image[1] = {0};
__attribute__((weak, visibility("hidden"))) extern const uint64_t opd2515_sqe_fw_size = 0;
__attribute__((weak, visibility("hidden"))) extern const uint8_t opd2515_zap_fw_image[1] = {0};
__attribute__((weak, visibility("hidden"))) extern const uint64_t opd2515_zap_fw_size = 0;
}

#ifndef VM_WIMG_IO
#define VM_WIMG_IO 0x2
#endif
#ifndef VM_WIMG_WCOMB
#define VM_WIMG_WCOMB 0x6
#endif

namespace {

// ---- Physical blocks (verified from capture/live.dts) ----
constexpr uint64_t kGccPhys    = 0x00100000ULL;
constexpr size_t   kGccSize    = 0x80000UL;
constexpr uint64_t kGpuPhys    = 0x03d00000ULL;
constexpr size_t   kGpuSize    = 0xa0000UL;
constexpr uint64_t kRsccOff    = 0x50000UL;
constexpr uint64_t kGxGdscrOff = 0x68024UL;
constexpr uint64_t kGpuccOff   = 0x90000UL;
constexpr uint64_t kCxMiscOff  = 0x9e000UL;
constexpr uint64_t kSmmuPhys   = 0x03da0000ULL;
constexpr size_t   kSmmuSize   = 0x40000UL;
constexpr uint64_t kCmdDbPhys  = 0x81c60000ULL;
constexpr size_t   kCmdDbSize  = 0x20000UL;
// Alor (SM8845P) LLCC v6 MMIO (verified from capture/live.dts:7207-7233 & llcc-qcom.ko)
constexpr uint64_t kLlcc0Phys        = 0x31800000ULL;
constexpr uint64_t kLlccBcastOrPhys  = 0x34800000ULL;
constexpr uint64_t kLlccBcastAndPhys = 0x34c00000ULL;
constexpr size_t   kLlccMapSize      = 0x70000UL;

// GCC offsets (SM8850/SM8845 Canoe/Alor)
constexpr uint32_t kGccGpll0Vote        = 0x52000;
constexpr uint32_t kGccVoteGpll0Div     = 1u << 16;
constexpr uint32_t kGccGpuCfgAhbCbcr    = 0x71004;
constexpr uint32_t kGccGpuGemnocGfxCbcr = 0x71010;

// GPUCC offsets (qcom,alor-gpucc / gpucc_canoe, Taycan EKO_T PLL0)
constexpr uint32_t kPll0           = 0x0000;
constexpr uint32_t kPllMode        = 0x00;
constexpr uint32_t kPllOpmode      = 0x04;
constexpr uint32_t kPllState       = 0x08;
constexpr uint32_t kPllStatus      = 0x0c;
constexpr uint32_t kPllL           = 0x10;
constexpr uint32_t kPllAlpha       = 0x14;
constexpr uint32_t kPllUserCtl     = 0x18;
constexpr uint32_t kPllUserCtlU    = 0x1c;
constexpr uint32_t kPllConfigCtl   = 0x20;
constexpr uint32_t kPllConfigCtlU  = 0x24;
constexpr uint32_t kPllConfigCtlU1 = 0x28;
constexpr uint32_t kPllTestCtl     = 0x2c;
constexpr uint32_t kPllTestCtlU    = 0x30;
constexpr uint32_t kPllOutCtrl     = 1u << 0;
constexpr uint32_t kPllResetN      = 1u << 2;
constexpr uint32_t kPllLockDet     = 1u << 31;
constexpr uint32_t kPllRun         = 1u;
constexpr uint32_t kPllStandby     = 0u;
constexpr uint32_t kPllOutMask     = 7u;
constexpr uint32_t kPllVoteRun     = 1u << 25;

constexpr uint32_t kGmuRcgr        = 0x9318;
constexpr uint32_t kHubRcgr        = 0x93f0;
constexpr uint32_t kHubDiv         = 0x9430;
constexpr uint32_t kRcgUpdate      = 1u << 0;
constexpr uint32_t kRcgRootEn      = 1u << 1;
constexpr uint32_t kRcgCfgMask     = 0x71fu | (3u << 12) | (1u << 20);
constexpr uint32_t kRcgCfgGmu475   = (2u << 8) | 1u | (1u << 20);  // PLL0 even (475 MHz), div 1, hw_clk_ctrl
constexpr uint32_t kRcgCfgHub150   = (6u << 8) | 3u | (1u << 20);  // GPLL0_DIV (300 MHz), div 2 = 150 MHz, hw_clk_ctrl

constexpr uint32_t kCbcrSmmuVote   = 0x7000;
constexpr uint32_t kCbcrRsccXoAon  = 0x9004;
constexpr uint32_t kCbcrCxoAon     = 0x9008;
constexpr uint32_t kCbcrGxGmu      = 0x9060;
constexpr uint32_t kCxGdscr        = 0x9080;
constexpr uint32_t kCxGdsHwCtrl    = 0x9094;
constexpr uint32_t kCbcrAhb        = 0x90bc;
constexpr uint32_t kCbcrCxGmu      = 0x90d4;
constexpr uint32_t kCbcrCxo        = 0x90e4;
constexpr uint32_t kCbcrHubCxInt   = 0x90e8;
constexpr uint32_t kCbcrMemnocGfx  = 0x90ec;
constexpr uint32_t kCbcrRsccHubAon = 0x93e8;
constexpr uint32_t kCbcrHubAon     = 0x93ec;

constexpr uint32_t kCbcrEnable       = 1u << 0;
constexpr uint32_t kCbcrOff          = 1u << 31;
constexpr uint32_t kGdscSwCollapse   = 1u << 0;
constexpr uint32_t kGdscRetainFf     = 1u << 11;
constexpr uint32_t kGdscWaitMask     = (0xfu << 20) | (0xfu << 16) | (0xfu << 12);
constexpr uint32_t kGdscWaitCx       = (2u << 20) | (2u << 16) | (8u << 12);
constexpr uint32_t kGdscPowerOn      = 1u << 31;
constexpr uint32_t kGdscDownComplete = 1u << 15;

// Adreno 829 (gen80900, SM8845P Alor) constants verified from msm_kgsl.ko & Mesa freedreno_devices.py
constexpr uint32_t kGmuChipId        = 0x08090000u;  // adreno_gpu_core_gen8_9_0.core_rev (0x80900) << 8
constexpr uint32_t kDtChipId         = 0x44030a00u;  // Adreno 829 base chip_id (2 slices -> 0x44030a20)
constexpr uint32_t kGmuStream        = 5u;
constexpr uint32_t kOobGpuSet        = 1u << 30;
constexpr uint32_t kOobGpuAck        = 1u << 31;
constexpr uint32_t kOobGpuClear      = 1u << 31;
constexpr uint32_t kRsccAsleepA8xx   = 1u << 30;
constexpr uint32_t kCxBusyGpu        = 1u << 23;
constexpr uint32_t kCxBusyCxGxCpu    = 1u << 30;

// GMU memory layout (a8xx)
constexpr uint32_t kItcmBase         = 0x00000000u;
constexpr uint32_t kDtcmBase         = 0x10004000u;
constexpr uint32_t kTcmSize          = 0x4000u;
constexpr uint32_t kFwBlockTypeData  = 0xefbeaddeu;

constexpr uint32_t kIcacheIova       = 0x00004000u;
constexpr uint32_t kIcacheSize       = 0x01000000u - 0x00004000u;  // 16 MiB - 16 KiB
constexpr uint32_t kDummyIova        = 0x60000000u;
constexpr uint32_t kDummySize        = 0x4000u;
constexpr uint32_t kLogIova          = 0x60004000u;
constexpr uint32_t kLogSize          = 0x4000u;
constexpr uint32_t kHfiIova          = 0x60008000u;
constexpr uint32_t kHfiSize          = 0x4000u;
constexpr uint32_t kDebugIova        = 0x60400000u;
constexpr uint32_t kDebugSize        = 0x7000u;

// GPU SMMU (MMU-500 @ 0x03da0000) registers
constexpr uint32_t kSmmuScr0        = 0x000;
constexpr uint32_t kSmmuIdr0        = 0x020;
constexpr uint32_t kSmmuIdr1        = 0x024;
constexpr uint32_t kSmmuIdr2        = 0x028;
constexpr uint32_t kSmmuSgfsr       = 0x048;
constexpr uint32_t kSmmuTlbiAllNsnh = 0x068;
constexpr uint32_t kSmmuTlbiAllH    = 0x06c;
constexpr uint32_t kSmmuStlbgsync   = 0x070;
constexpr uint32_t kSmmuStlbgstatus = 0x074;
constexpr uint32_t kSmmuScr0ClientPd = 1u << 0;
constexpr uint32_t kSmrValid        = 1u << 31;
constexpr uint32_t kS2crFault       = 2u << 16;

constexpr uint32_t kCbSctlr         = 0x00;
constexpr uint32_t kCbActlr         = 0x04;
constexpr uint32_t kActlrAdrenoGmu  = 0x303u;  // PREFETCH_DEEP | CPRE | CMTLB
constexpr uint32_t kActlrAdrenoStock = 0x32bu; // capture/live.dts:872 GFX +15 deep PF (bits 3 & 5)
constexpr unsigned kGpuProbeFlagAcd   = 0x10u; // boot-arg gpuprobe bit 4: enable HFI_FEATURE_ACD + AOP QMP
constexpr unsigned kGpuProbeFlagActlr = 0x20u; // boot-arg gpuprobe bit 5: program CB_ACTLR = 0x32b
constexpr unsigned kGpuProbeFlagLlcc    = 0x40u; // boot-arg gpuprobe bit 6: enable Alor GPU (SCID 9) + HTW (SCID 11) LLCC
constexpr unsigned kGpuProbeFlagCpuLlcc = 0x80u; // boot-arg gpuprobe bit 7: enable Alor CPUSS (SCID 1, 4.5 MiB) LLCC (Wave 4 T4.1)
static volatile uint32_t gGpuActlrTarget = kActlrAdrenoGmu; // T-4.1b: 0x303 default; 0x32b when gpuprobe bit 0x20 set
static volatile uint32_t gGpuLlccReq     = 0u;              // Wave 3B T2.2: gpuprobe bit 0x40 requested
static volatile uint32_t gGpuLlccOn      = 0u;              // SCID 9 (4.5 MiB GPU LLCC) active + GBIF_SCACHE programmed
static volatile uint32_t gGpuHtwLlccOn   = 0u;              // SCID 11 (256 KiB HTW LLCC) active
static volatile uint32_t gCpuLlccReq     = 0u;              // Wave 4 T4.1: gpuprobe bit 0x80 requested
static volatile uint32_t gCpuLlccOn      = 0u;              // SCID 1 (4.5 MiB CPUSS LLCC) active (one-way, never deactivated live)
static volatile uint32_t gLlccActBusy    = 0u;              // serialize concurrent LLCC config/activate calls
constexpr uint32_t kCbTcr2          = 0x10;
constexpr uint32_t kCbTtbr0         = 0x20;
constexpr uint32_t kCbTtbr1         = 0x28;
constexpr uint32_t kCbTcr           = 0x30;
constexpr uint32_t kCbMair0         = 0x38;
constexpr uint32_t kCbMair1         = 0x3c;
constexpr uint32_t kCbFsr           = 0x58;
constexpr uint32_t kCbFar           = 0x60;
constexpr uint32_t kCbFsynr0        = 0x68;
constexpr uint32_t kCbTlbiasid      = 0x610;
constexpr uint32_t kCbTlbsync       = 0x7f0;
constexpr uint32_t kCbTlbstatus     = 0x7f4;

constexpr uint32_t kCbarS1          = (1u << 16) | (3u << 8) | (0xfu << 12);
constexpr uint32_t kTcr39           = 25u | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23);
constexpr uint32_t kTcr2_36         = 1u | (1u << 4) | (7u << 15);
constexpr uint32_t kMair0Nc         = 0xf404ff44u;
constexpr uint32_t kSctlrOn         = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 5) | (1u << 12);
constexpr uint32_t kFsrAll          = 0xc00001feu;

constexpr uint64_t kPteValid        = 3ULL;
constexpr uint64_t kPteUnprivileged = 1ULL << 6;
constexpr uint64_t kPteReadOnly     = 1ULL << 7;
constexpr uint64_t kPteShared       = 2ULL << 8;
constexpr uint64_t kPteAccessed     = 1ULL << 10;
constexpr uint64_t kPteNotGlobal    = 1ULL << 11;
constexpr uint64_t kPteGmu          = kPteShared | kPteAccessed | kPteNotGlobal;
constexpr uint64_t kPteCore         = kPteGmu | kPteUnprivileged;
constexpr uint64_t kPteCoreWb       = (1ULL << 2) | (3ULL << 8) | kPteAccessed | kPteNotGlobal | kPteUnprivileged;
constexpr uint64_t kPteAddrMask     = 0x0000fffffffff000ULL;
constexpr uint64_t kPhysMask36      = 0x0000000ffffff000ULL;  // 36-bit IPA, 4 KiB aligned
constexpr uint64_t kWindowBase      = 0x100000000ULL;         // 4 GiB .. 8 GiB per-process GPU VA window
constexpr uint64_t kWindowSize      = 0x100000000ULL;
constexpr uint32_t kGmemBytesA829   = 2432u * 1024u;          // Adreno 829 (gen80900): 2,432 KiB GMEM

constexpr uint32_t kRingIova        = 0x02000000u;
constexpr uint32_t kRingSize        = 0x8000u;    // 32 KiB: CP_RB_CNTL BUFSZ=12, BLKSZ=2
constexpr uint32_t kRingWords       = kRingSize / 4u;
constexpr uint32_t kSqeIova         = 0x02100000u;
constexpr uint32_t kSqeSize         = 0x20000u;   // gen80900_sqe.fw = 122,452 B
constexpr uint32_t kScratchIova     = 0x02200000u;
constexpr uint32_t kScratchSize     = 0x4000u;
constexpr uint32_t kPwrupIova       = 0x02300000u;
constexpr uint32_t kPwrupSize       = 0x4000u;
constexpr uint32_t kIbIova          = 0x02400000u;
constexpr uint32_t kIbSize          = 0x4000u;

constexpr unsigned kTableBytes      = 4096u;
constexpr unsigned kTablesPerGroup  = 4u;
constexpr unsigned kTablesMax       = 32u;

// ---- Global driver state (single probe thread) ----
vm_offset_t gGcc = 0, gGpu = 0, gSmmu = 0, gCmdDbVa = 0;
vm_offset_t gLlcc0 = 0, gLlccOr = 0, gLlccAnd = 0;
const volatile uint8_t *gCmdDb = nullptr;
uint32_t gWriteCount = 0;
bool gWlogQuiet = false;
uint32_t gSmmuPgSize = 0x1000, gSmmuNumPage = 32;
IOLock *gScmLock = nullptr;

inline vm_offset_t gpuccVa(uint32_t off) { return gGpu + kGpuccOff + off; }
inline uint32_t smmuSmr(uint32_t n)   { return 0x800u + 4u * n; }
inline uint32_t smmuS2cr(uint32_t n)  { return 0xc00u + 4u * n; }
inline uint32_t smmuCbar(uint32_t n)  { return gSmmuPgSize + 4u * n; }
inline uint32_t smmuCba2r(uint32_t n) { return gSmmuPgSize + 0x800u + 4u * n; }
inline uint32_t smmuCb(uint32_t n)    { return (gSmmuNumPage + n) * gSmmuPgSize; }

__attribute__((noinline)) uint32_t rd32(vm_offset_t addr) {
    uint32_t v;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

__attribute__((noinline)) void wr32(vm_offset_t addr, uint32_t v) {
    __asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(addr) : "memory");
}

inline void settle() {
    __asm__ volatile("dsb sy" ::: "memory");
}

void toMemory(vm_offset_t start, vm_size_t size) {
    for (vm_offset_t line = start & ~static_cast<vm_offset_t>(63); line < start + size; line += 64) {
        __asm__ volatile("dc civac, %0" : : "r"(line) : "memory");
    }
    settle();
}

void wlog(vm_offset_t va, uint64_t pa, const char *name, uint32_t v) {
    const uint32_t was = rd32(va);
    wr32(va, v);
    ++gWriteCount;
    if (!gWlogQuiet) {
        IOLog("OPD2515-GPU: w %s @0x%llx: 0x%x -> 0x%x\n", name, (unsigned long long)pa, was, v);
    }
}

inline void wlogG64(uint32_t reg, const char *name, uint64_t v) {
    wlog(gGpu + 4UL * reg, kGpuPhys + 4UL * reg, name, static_cast<uint32_t>(v));
    wlog(gGpu + 4UL * (reg + 1u), kGpuPhys + 4UL * (reg + 1u), name, static_cast<uint32_t>(v >> 32));
}

inline uint32_t rdCc(uint32_t off)   { return rd32(gpuccVa(off)); }
inline uint32_t rdG(uint32_t reg)    { return rd32(gGpu + 4UL * reg); }
inline uint32_t rdRscc(uint32_t reg) { return rd32(gGpu + kRsccOff + 4UL * reg); }
inline uint32_t rdCxm(uint32_t reg)  { return rd32(gGpu + kCxMiscOff + 4UL * reg); }

#define W_GCC(off, name, v)  wlog(gGcc + (off), kGccPhys + (off), name, (v))
#define W_CC(off, name, v)   wlog(gpuccVa(off), kGpuPhys + kGpuccOff + (off), name, (v))
#define W_G(reg, v)          wlog(gGpu + 4UL * (reg), kGpuPhys + 4UL * (reg), #reg, (v))
#define W_SMMU(off, name, v) wlog(gSmmu + (off), kSmmuPhys + (off), name, (v))

bool waitBits(vm_offset_t addr, uint32_t mask, uint32_t want, uint32_t us) {
    uint32_t elapsed = 0;
    while (elapsed < us) {
        if ((rd32(addr) & mask) == want) return true;
        if (elapsed < 200) {
            IODelay(10);
            elapsed += 10;
        } else {
            IOSleep(1);
            elapsed += 1000;
        }
    }
    return (rd32(addr) & mask) == want;
}

inline bool cxOn() { return (rdCc(kCxGdsHwCtrl) & kGdscPowerOn) != 0; }
inline bool clkRuns(uint32_t cbcr) { return (rdCc(cbcr) & kCbcrOff) == 0; }
inline bool gmuReadable() { return cxOn() && clkRuns(kCbcrAhb) && clkRuns(kCbcrCxGmu) && clkRuns(kCbcrHubCxInt); }
inline bool smmuReadable() { return cxOn() && clkRuns(kCbcrSmmuVote); }

// ---- Snapshot & Register Diff ----
struct SurveyReg {
    const char *name;
    uint8_t where;   // 0=GCC, 1=GPUCC, 2=GPU dword, 3=RSCC dword, 4=CX_MISC dword
    uint32_t off;
};

constexpr SurveyReg kSurveyRegs[] = {
    {"GCC_GPLL0_VOTE", 0, kGccGpll0Vote},
    {"GCC_GPU_CFG_AHB", 0, kGccGpuCfgAhbCbcr},
    {"GCC_GPU_GEMNOC_GFX", 0, kGccGpuGemnocGfxCbcr},
    {"PLL0_MODE", 1, kPll0 + kPllMode},
    {"PLL0_OPMODE", 1, kPll0 + kPllOpmode},
    {"PLL0_STATE", 1, kPll0 + kPllState},
    {"PLL0_STATUS", 1, kPll0 + kPllStatus},
    {"PLL0_L", 1, kPll0 + kPllL},
    {"PLL0_ALPHA", 1, kPll0 + kPllAlpha},
    {"PLL0_USER_CTL", 1, kPll0 + kPllUserCtl},
    {"PLL0_USER_CTL_U", 1, kPll0 + kPllUserCtlU},
    {"PLL0_CONFIG_CTL", 1, kPll0 + kPllConfigCtl},
    {"PLL0_CONFIG_CTL_U", 1, kPll0 + kPllConfigCtlU},
    {"PLL0_CONFIG_CTL_U1", 1, kPll0 + kPllConfigCtlU1},
    {"PLL0_TEST_CTL", 1, kPll0 + kPllTestCtl},
    {"PLL0_TEST_CTL_U", 1, kPll0 + kPllTestCtlU},
    {"GMU_RCGR_CMD", 1, kGmuRcgr},
    {"GMU_RCGR_CFG", 1, kGmuRcgr + 4},
    {"HUB_RCGR_CMD", 1, kHubRcgr},
    {"HUB_RCGR_CFG", 1, kHubRcgr + 4},
    {"HUB_DIV", 1, kHubDiv},
    {"CBCR_AHB", 1, kCbcrAhb},
    {"CBCR_CX_GMU", 1, kCbcrCxGmu},
    {"CBCR_CXO", 1, kCbcrCxo},
    {"CBCR_HUB_CX_INT", 1, kCbcrHubCxInt},
    {"CBCR_MEMNOC_GFX", 1, kCbcrMemnocGfx},
    {"CBCR_GX_GMU", 1, kCbcrGxGmu},
    {"CBCR_SMMU_VOTE", 1, kCbcrSmmuVote},
    {"CBCR_HUB_AON", 1, kCbcrHubAon},
    {"CBCR_RSCC_HUB_AON", 1, kCbcrRsccHubAon},
    {"CBCR_RSCC_XO_AON", 1, kCbcrRsccXoAon},
    {"CBCR_CXO_AON", 1, kCbcrCxoAon},
    {"CX_GDSCR", 1, kCxGdscr},
    {"CX_GDS_HW_CTRL", 1, kCxGdsHwCtrl},
    {"GMU_CM3_SYSRESET", 2, GMU_CM3_SYSRESET},
    {"GMU_CM3_FW_INIT_RESULT", 2, GMU_CM3_FW_INIT_RESULT},
    {"GMU_CORE_FW_VERSION", 2, GMU_CORE_FW_VERSION},
    {"GMU_HFI_CTRL_STATUS", 2, GMU_HFI_CTRL_STATUS},
    {"GMU_PWR_CLK_STATUS", 2, GMU_PWR_CLK_STATUS},
    {"GMU_RPMH_POWER_STATE", 2, GPU_GMU_CX_GMU_RPMH_POWER_STATE},
    {"GMU_AO_CX_BUSY", 2, GPU_GMU_AO_GPU_CX_BUSY_STATUS},
    {"GMU_GENERAL_8", 2, GMU_GENERAL_8},
    {"GMU_GENERAL_9", 2, GMU_GENERAL_9},
    {"GMU_GENERAL_10", 2, GMU_GENERAL_10},
    {"RSCC_STATUS0_DRV0", 3, GPU_RSCC_RSC_STATUS0_DRV0},
    {"RSCC_SEQ_BUSY_DRV0", 3, RSCC_SEQ_BUSY_DRV0},
    {"CX_MISC_SW_FUSE", 4, CX_MISC_SW_FUSE_VALUE},
    {"CX_MISC_SLICE_ENABLE", 4, CX_MISC_SLICE_ENABLE_FINAL},
    {"CX_MISC_TCM_RET_CNTL", 4, CX_MISC_TCM_RET_CNTL},
    {"CX_MISC_GFX_PWR_CLK", 4, CX_MISC_GFX_PWR_CLK_STATUS},
    {"GX_GDSCR", 2, static_cast<uint32_t>(kGxGdscrOff / 4)},
    {"GX_GDSCR_CFG", 2, static_cast<uint32_t>((kGxGdscrOff + 4) / 4)},
};
constexpr unsigned kSurveyRegCount = sizeof(kSurveyRegs) / sizeof(kSurveyRegs[0]);
constexpr unsigned kSmmuMaxSmrs = 128;
constexpr unsigned kSmmuMaxCbs  = 128;

struct Snapshot {
    bool valid[kSurveyRegCount];
    uint32_t value[kSurveyRegCount];
    bool cx, gmu, smmu;
    uint32_t scr0, idr0, idr1, idr2, gfsr, nsmr, ncb;
    uint32_t smr[kSmmuMaxSmrs], s2cr[kSmmuMaxSmrs], cbSctlr[kSmmuMaxCbs], cbar[kSmmuMaxCbs];
};

Snapshot gFound = {}, gAfter = {};

vm_offset_t surveyRegVa(const SurveyReg &r) {
    switch (r.where) {
    case 0: return gGcc + r.off;
    case 1: return gpuccVa(r.off);
    case 2: return gGpu + 4UL * r.off;
    case 3: return gGpu + kRsccOff + 4UL * r.off;
    default: return gGpu + kCxMiscOff + 4UL * r.off;
    }
}

void smmuGeometry(uint32_t idr1) {
    gSmmuPgSize = (idr1 & (1u << 31)) ? 0x10000u : 0x1000u;
    gSmmuNumPage = 1u << (((idr1 >> 28) & 7u) + 1u);
}

void takeSnapshot(Snapshot &s, bool quiet) {
    bzero(&s, sizeof(s));
    const uint32_t cfgAhb = rd32(gGcc + kGccGpuCfgAhbCbcr);
    const bool gpuccOk = (cfgAhb & kCbcrOff) == 0;
    s.cx = gpuccOk && cxOn();
    s.gmu = gpuccOk && gmuReadable();
    s.smmu = gpuccOk && smmuReadable();

    for (unsigned i = 0; i < kSurveyRegCount; ++i) {
        const SurveyReg &r = kSurveyRegs[i];
        if (r.where >= 1 && !gpuccOk) continue;
        if (r.where >= 2 && !s.gmu) continue;
        s.value[i] = rd32(surveyRegVa(r));
        s.valid[i] = true;
    }

    if (!quiet) {
        IOLog("OPD2515-GPU: survey GCC gpll0=0x%08x cfg_ahb=0x%08x gemnoc=0x%08x | cx=%u gmu=%u smmu=%u\n",
              s.value[0], s.value[1], s.value[2], s.cx ? 1u : 0u, s.gmu ? 1u : 0u, s.smmu ? 1u : 0u);
        if (gpuccOk) {
            IOLog("OPD2515-GPU: survey GPUCC PLL0 mode=0x%x op=0x%x st=0x%x L=0x%x alpha=0x%x uctl=0x%x/%x\n",
                  rdCc(kPllMode), rdCc(kPllOpmode), rdCc(kPllState), rdCc(kPllL), rdCc(kPllAlpha),
                  rdCc(kPllUserCtl), rdCc(kPllUserCtlU));
            IOLog("OPD2515-GPU: survey GPUCC CX gdscr=0x%08x hw_ctrl=0x%08x smmu_vote=0x%08x ahb=0x%08x cx_gmu=0x%08x hub=0x%08x\n",
                  rdCc(kCxGdscr), rdCc(kCxGdsHwCtrl), rdCc(kCbcrSmmuVote),
                  rdCc(kCbcrAhb), rdCc(kCbcrCxGmu), rdCc(kCbcrHubCxInt));
        }
    }

    if (!s.smmu) return;
    s.scr0 = rd32(gSmmu + kSmmuScr0);
    s.idr0 = rd32(gSmmu + kSmmuIdr0);
    s.idr1 = rd32(gSmmu + kSmmuIdr1);
    s.idr2 = rd32(gSmmu + kSmmuIdr2);
    s.gfsr = rd32(gSmmu + kSmmuSgfsr);
    smmuGeometry(s.idr1);
    s.nsmr = s.idr0 & 0xffu;
    s.ncb = s.idr1 & 0xffu;
    if (s.nsmr > kSmmuMaxSmrs || s.ncb > kSmmuMaxCbs || gSmmuNumPage * gSmmuPgSize * 2u > kSmmuSize) {
        IOLog("OPD2515-GPU: SMMU geometry out of range (idr0=0x%x idr1=0x%x)\n", s.idr0, s.idr1);
        s.smmu = false;
        return;
    }
    for (uint32_t i = 0; i < s.nsmr; ++i) {
        s.smr[i] = rd32(gSmmu + smmuSmr(i));
        s.s2cr[i] = rd32(gSmmu + smmuS2cr(i));
    }
    for (uint32_t i = 0; i < s.ncb; ++i) {
        s.cbSctlr[i] = rd32(gSmmu + smmuCb(i) + kCbSctlr);
        s.cbar[i] = rd32(gSmmu + smmuCbar(i));
    }
    if (!quiet) {
        IOLog("OPD2515-GPU: SMMU sCR0=0x%08x idr0=0x%08x(smrs=%u) idr1=0x%08x(cbs=%u pg=%u np=%u) idr2=0x%08x gfsr=0x%08x\n",
              s.scr0, s.idr0, s.nsmr, s.idr1, s.ncb, gSmmuPgSize, gSmmuNumPage, s.idr2, s.gfsr);
    }
}

uint32_t compareSnapshots(const Snapshot &a, const Snapshot &b) {
    uint32_t diffs = 0;
    for (unsigned i = 0; i < kSurveyRegCount; ++i) {
        if (a.valid[i] && b.valid[i] && a.value[i] != b.value[i]) {
            ++diffs;
            IOLog("OPD2515-GPU: diff %s: found=0x%x now=0x%x\n", kSurveyRegs[i].name, a.value[i], b.value[i]);
        } else if (a.valid[i] != b.valid[i]) {
            ++diffs;
            IOLog("OPD2515-GPU: diff %s: readable %u -> %u\n", kSurveyRegs[i].name, a.valid[i] ? 1u : 0u, b.valid[i] ? 1u : 0u);
        }
    }
    if (a.smmu && b.smmu) {
        if (a.scr0 != b.scr0) {
            ++diffs;
            IOLog("OPD2515-GPU: diff SMMU sCR0: 0x%x -> 0x%x\n", a.scr0, b.scr0);
        }
        for (uint32_t i = 0; i < a.nsmr && i < b.nsmr; ++i) {
            if (a.smr[i] != b.smr[i] || a.s2cr[i] != b.s2cr[i]) {
                ++diffs;
                IOLog("OPD2515-GPU: diff SMMU SMR/S2CR[%u]: 0x%x/0x%x -> 0x%x/0x%x\n",
                      i, a.smr[i], a.s2cr[i], b.smr[i], b.s2cr[i]);
            }
        }
        for (uint32_t i = 0; i < a.ncb && i < b.ncb; ++i) {
            if (a.cbSctlr[i] != b.cbSctlr[i]) {
                ++diffs;
                IOLog("OPD2515-GPU: diff SMMU CB[%u] SCTLR: 0x%x -> 0x%x\n", i, a.cbSctlr[i], b.cbSctlr[i]);
            }
        }
    }
    return diffs;
}

// ---- cmd-db (read-only byte-wise access) ----
struct CmdDbSlave {
    uint16_t id, header_offset, data_offset, count, version, reserved[3];
};

struct CmdDbEntry {
    char id[8];
    uint32_t priority[2];
    uint32_t address;
    uint16_t length, offset;
};

void cmdDbCopy(void *dst, const volatile uint8_t *src, size_t n) {
    uint8_t *d = static_cast<uint8_t *>(dst);
    for (size_t i = 0; i < n; ++i) d[i] = src[i];
}

uint32_t cmdDbFind(const char *name, const volatile uint8_t **aux, unsigned *auxLen) {
    char id[8] = {};
    *aux = nullptr;
    *auxLen = 0;
    if (!gCmdDb || !(gCmdDb[4] == 0xdb && gCmdDb[5] == 0x30 && gCmdDb[6] == 0x03 && gCmdDb[7] == 0x0c)) {
        return 0;
    }
    const size_t nlen = strlen(name);
    memcpy(id, name, nlen < sizeof(id) ? nlen : sizeof(id));
    const volatile uint8_t *data = gCmdDb + 8 + 8 * sizeof(CmdDbSlave) + 8;
    for (unsigned s = 0; s < 8; ++s) {
        CmdDbSlave slave = {};
        cmdDbCopy(&slave, gCmdDb + 8 + s * sizeof(slave), sizeof(slave));
        if (slave.id == 0 || slave.count > 512) continue;
        for (unsigned i = 0; i < slave.count; ++i) {
            CmdDbEntry e = {};
            cmdDbCopy(&e, data + slave.header_offset + i * sizeof(e), sizeof(e));
            if (memcmp(e.id, id, sizeof(id)) != 0) continue;
            if ((uint32_t)slave.data_offset + e.offset + e.length <= kCmdDbSize) {
                *aux = data + slave.data_offset + e.offset;
                *auxLen = e.length;
            }
            return e.address;
        }
    }
    return 0;
}

struct ArcRail {
    const char *name;
    uint32_t address;
    uint16_t level[32];
    unsigned count;
};

bool arcRead(ArcRail &a, bool quiet) {
    const volatile uint8_t *aux = nullptr;
    unsigned len = 0;
    a.count = 0;
    a.address = cmdDbFind(a.name, &aux, &len);
    for (unsigned i = 0; a.address && aux && i < len / 2 && i < 32; ++i) {
        a.level[i] = static_cast<uint16_t>(aux[2 * i] | (aux[2 * i + 1] << 8));
        a.count = i + 1;
    }
    while (a.count > 0 && a.level[a.count - 1] == 0) --a.count;
    if (!quiet) {
        char buf[220] = {};
        int at = 0;
        for (unsigned i = 0; i < a.count && at < (int)sizeof(buf) - 8; ++i) {
            at += snprintf(buf + at, sizeof(buf) - (size_t)at, " %u", a.level[i]);
        }
        IOLog("OPD2515-GPU: cmd-db %-8s @0x%05x (%u lvls):%s\n", a.name, a.address, a.count,
              a.address ? buf : " (not found)");
    }
    return a.address != 0 && a.count != 0;
}

int arcIndex(const ArcRail &a, uint32_t lvl, bool clamp) {
    for (unsigned j = 0; j < a.count; ++j) {
        if (a.level[j] >= lvl) return static_cast<int>(j);
    }
    return (clamp && a.count) ? static_cast<int>(a.count - 1) : -1;
}

// ---- Alor (SM8845P / Adreno 829) OPP & BW tables (verified from capture/live.dts:15993-16153) ----
struct GpuOpp { uint32_t mhz, level, kbps, acd; };
constexpr GpuOpp kAlorGpuOpps[] = {
    { 195,  52,  2136718, 0xc82f5ffdu },
    { 301,  56,  5285156, 0xc82f5ffdu },
    { 403,  64,  5285156, 0xc8295ffdu },
    { 500,  80,  5285156, 0xc8295ffdu },
    { 589, 128,  6074218, 0xc02b5ffdu },
    { 646, 144,  6074218, 0x882f5ffdu },
    { 714, 192,  6074218, 0x882f5ffdu },
    { 732, 224,  8171875, 0x882e5ffdu },
    { 795, 256, 12449218, 0x882d5ffdu },
    { 826, 288, 12449218, 0x882c5ffdu },
    { 891, 320, 12449218, 0xa82b5ffdu },
    { 925, 336, 12449218, 0xa82b5ffdu },
    { 975, 384, 14398437, 0x882b5ffdu },
    {1025, 400, 14398437, 0xa82a5ffdu },
    {1075, 416, 14398437, 0x882a5ffdu },
    {1150, 432, 18671875, 0xa8295ffdu },
    {1225, 448, 18671875, 0x88295ffdu },
};

struct GmuOpp { uint32_t mhz, level; };
constexpr GmuOpp kAlorGmuOpps[] = {
    {475,  56},
    {575,  64},
    {700, 128},
    {725, 192},
    {750, 256},
};

constexpr unsigned kGxMax = 32;
constexpr unsigned kCxMax = 6;
constexpr unsigned kBwMax = 16;
constexpr unsigned kBwWords = 160;

uint32_t gGpuMhz[kGxMax], gGpuLevel[kGxMax], gGpuKbps[kGxMax];
uint32_t gGxVotes[kGxMax], gDepVotes[kGxMax], gCxVotes[kCxMax], gBwKbps[kBwMax];
unsigned gNumGpu = 0, gNumGmu = 0, gNumBw = 0;
volatile uint32_t gCurGpuOpp = 0, gCurGpuMhz = 0, gCurGpuBwKbps = 0;
volatile bool gApiUp = false;
volatile uint32_t gLastFence = 0;
uint32_t gFixedGpuOpp = 5u;
IOLock *gHfiLock = nullptr;
bool gHfiQuiet = false;
volatile uint32_t gGpuDcvsWant = 0u;
volatile uint32_t gGpuDcvsOn   = 0u;
int gGpuDcvsEvt = 0;
volatile uint32_t gGpuBusyPct  = 0u;
opd2515_power::GpuDcvsState gDcvs = {};
uint32_t gDcvsSaved[3] = {};
uint64_t gDcvsLastBusyTicks = 0ULL;
uint64_t gDcvsLastAbs       = 0ULL;
uint32_t gDcvsLastFence     = 0u;
uint32_t gDcvsThermCnt      = 0u;
uint32_t gDcvsProfileGen    = 0u;
// Wave 3B T1.3: CX-domain GBIF/GBIF_PWR counters & decoupled BW-DCVS (E3-verified -768.9 mW mean / -731.0 mW med on gpu_bw_30s)
volatile uint32_t gGpuBwDcvsOn       = 1u;
volatile uint32_t gGpuBwGxFloorOpp   = 10u; // 826 MHz (stock Android gpu_bw_30s freq)
volatile uint32_t gCurGpuBwIdx       = 0u;
volatile uint32_t gLastGpuVotedAb    = 0u;
opd2515_power::GpuBwDcvsState gBwDcvs = {};
uint32_t gGbifSaved[3]               = {};
uint32_t gGbifLast[6]                = {};
uint32_t gPerfMsg[5 + 3 * kGxMax + 2 + 2 * kCxMax];
unsigned gPerfWords = 0;
uint32_t gBwMsg[kBwWords];

inline uint32_t bcmCmd(bool commit, bool valid, uint32_t x, uint32_t y) {
    return (static_cast<uint32_t>(commit) << 30) | (static_cast<uint32_t>(valid) << 29) |
           ((x & 0x3fffu) << 14) | (y & 0x3fffu);
}

__attribute__((noinline))
bool buildHfiTables() {
    ArcRail gfx = {"gfx.lvl", 0, {}, 0};
    ArcRail mx  = {"mx.lvl", 0, {}, 0};
    ArcRail cx  = {"cx.lvl", 0, {}, 0};
    ArcRail gmxc = {"gmxc.lvl", 0, {}, 0};
    ArcRail gbx  = {"gbx.lvl", 0, {}, 0};

    if (!arcRead(gfx, false) || !arcRead(mx, false) || !arcRead(cx, false)) {
        IOLog("OPD2515-GPU: cmd-db missing gfx/mx/cx; cannot build HFI tables\n");
        return false;
    }
    const ArcRail *sec = arcRead(gmxc, false) ? &gmxc : &mx;
    (void)arcRead(gbx, false);

    gNumGpu = 1;
    gNumBw = 1;
    gGpuMhz[0] = gGpuLevel[0] = gGpuKbps[0] = 0;
    gBwKbps[0] = 0;
    for (unsigned i = 0; i < sizeof(kAlorGpuOpps) / sizeof(kAlorGpuOpps[0]) && gNumGpu < kGxMax; ++i) {
        gGpuMhz[gNumGpu] = kAlorGpuOpps[i].mhz;
        gGpuLevel[gNumGpu] = kAlorGpuOpps[i].level;
        gGpuKbps[gNumGpu] = kAlorGpuOpps[i].kbps;
        ++gNumGpu;
    }
    // Exact 11-level Alor DT qcom,bus-table-ddr (live.dts:15959, verified in msm_kgsl.ko)
    gNumBw = 0;
    for (unsigned i = 0; i < opd2515_power::kAlorBusTableDdrCount && gNumBw < kBwMax; ++i) {
        gBwKbps[gNumBw++] = opd2515_power::kAlorBusTableDdr[i];
    }

    gGxVotes[0] = (static_cast<uint32_t>(gfx.level[0]) << 16) |
                  (static_cast<uint32_t>(arcIndex(*sec, gfx.level[0], true)) << 8);
    gDepVotes[0] = 0xffffffffu;
    for (unsigned i = 1; i < gNumGpu; ++i) {
        const int p = arcIndex(gfx, gGpuLevel[i], false);
        if (p < 0) {
            IOLog("OPD2515-GPU: gfx.lvl missing level %u (%u MHz)\n", gGpuLevel[i], gGpuMhz[i]);
            return false;
        }
        const int s = arcIndex(*sec, gfx.level[p], true);
        gGxVotes[i] = (static_cast<uint32_t>(gfx.level[p]) << 16) |
                      (static_cast<uint32_t>(s) << 8) | static_cast<uint32_t>(p);
        const int m = arcIndex(mx, gGpuLevel[i], true);
        gDepVotes[i] = (0x3fffu << 14) | (static_cast<uint32_t>(m) << 8) | 0xffu;
        if (gbx.count) {
            const int bx = arcIndex(gbx, gfx.level[p], true);
            gDepVotes[i] = (gDepVotes[i] & ~(0x3fu << 20)) | ((static_cast<uint32_t>(bx) & 0x3fu) << 20);
        }
    }

    gNumGmu = 1;
    gCxVotes[0] = (static_cast<uint32_t>(cx.level[0]) << 16) |
                  (static_cast<uint32_t>(arcIndex(mx, cx.level[0], true)) << 8);
    for (unsigned i = 0; i < sizeof(kAlorGmuOpps) / sizeof(kAlorGmuOpps[0]) && gNumGmu < kCxMax; ++i, ++gNumGmu) {
        const int p = arcIndex(cx, kAlorGmuOpps[i].level, false);
        if (p < 0) {
            IOLog("OPD2515-GPU: cx.lvl missing level %u (GMU %u MHz)\n", kAlorGmuOpps[i].level, kAlorGmuOpps[i].mhz);
            return false;
        }
        const int s = arcIndex(mx, cx.level[p], true);
        gCxVotes[gNumGmu] = (static_cast<uint32_t>(cx.level[p]) << 16) |
                            (static_cast<uint32_t>(s) << 8) | static_cast<uint32_t>(p);
    }

    unsigned at = 0;
    gPerfMsg[at++] = 0;
    gPerfMsg[at++] = 0;
    gPerfMsg[at++] = 1;  // HFI_TABLE_GPU_PERF
    gPerfMsg[at++] = gNumGpu;
    gPerfMsg[at++] = 3;
    for (unsigned i = 0; i < gNumGpu; ++i) {
        gPerfMsg[at++] = gGxVotes[i];
        gPerfMsg[at++] = gDepVotes[i];
        gPerfMsg[at++] = gGpuMhz[i] * 1000u;
    }
    gPerfMsg[at++] = gNumGmu;
    gPerfMsg[at++] = 2;
    gPerfMsg[at++] = gCxVotes[0];
    gPerfMsg[at++] = 0;
    for (unsigned i = 1; i < gNumGmu; ++i) {
        gPerfMsg[at++] = gCxVotes[i];
        gPerfMsg[at++] = kAlorGmuOpps[i - 1].mhz * 1000u;
    }
    gPerfWords = at;

    // BW table (SH0/16, MC0/4, ACV perfmode bit 2 >= 10687500 kB/s, CN0)
    struct BcmDef { const char *name; uint32_t buswidth; bool fixed; uint32_t perfmode; uint32_t perfmodeKbps; };
    static constexpr BcmDef kBcms[3] = {
        {"SH0", 16, false, 0, 0},
        {"MC0",  4, false, 0, 0},
        {"ACV",  0, true,  1u << 2, 10687500u},
    };
    bzero(gBwMsg, sizeof(gBwMsg));
    const volatile uint8_t *aux[3] = {};
    unsigned auxLen[3] = {};
    uint32_t unit[3] = {}, width[3] = {}, vcd[3] = {};
    for (unsigned j = 0; j < 3; ++j) {
        gBwMsg[24 + j] = cmdDbFind(kBcms[j].name, &aux[j], &auxLen[j]);
        if (!gBwMsg[24 + j] || !aux[j] || auxLen[j] < 8) {
            IOLog("OPD2515-GPU: cmd-db missing BCM %s\n", kBcms[j].name);
            return false;
        }
        uint8_t raw[8] = {};
        cmdDbCopy(raw, aux[j], 8);
        unit[j] = raw[0] | (static_cast<uint32_t>(raw[1]) << 8) |
                  (static_cast<uint32_t>(raw[2]) << 16) | (static_cast<uint32_t>(raw[3]) << 24);
        width[j] = raw[4] | (static_cast<uint32_t>(raw[5]) << 8);
        vcd[j] = raw[6];
        if (!kBcms[j].fixed && unit[j] == 0) return false;
    }
    const volatile uint8_t *cn0Aux = nullptr;
    unsigned cn0Len = 0;
    gBwMsg[6] = cmdDbFind("CN0", &cn0Aux, &cn0Len);
    if (!gBwMsg[6]) {
        IOLog("OPD2515-GPU: cmd-db missing BCM CN0\n");
        return false;
    }
    gBwMsg[1] = gNumBw;
    gBwMsg[2] = 1;
    gBwMsg[3] = 3;
    for (unsigned i = 0; i < gNumBw; ++i) {
        uint32_t *d = &gBwMsg[32 + 8 * i];
        for (unsigned j = 0; j < 3; ++j) {
            const bool commit = (j == 2) || (vcd[j] != vcd[j + 1]);
            if (gBwKbps[i] == 0) {
                d[j] = bcmCmd(commit, false, 0, 0);
            } else if (kBcms[j].fixed) {
                d[j] = bcmCmd(commit, true, 0, gBwKbps[i] >= kBcms[j].perfmodeKbps ? kBcms[j].perfmode : 0);
            } else {
                const uint64_t peak = static_cast<uint64_t>(gBwKbps[i]) * width[j] / kBcms[j].buswidth * 1000ULL / unit[j];
                const uint32_t vote = static_cast<uint32_t>(peak < 1 ? 1 : (peak > 0x3fff ? 0x3fff : peak));
                d[j] = bcmCmd(commit, true, vote, vote);
            }
        }
    }
    for (unsigned j = 0; j < 3; ++j) {
        if (gBwMsg[32 + j] & bcmCmd(true, false, 0, 0)) gBwMsg[5] |= (1u << j);
    }
    gBwMsg[12] = bcmCmd(true, false, 0, 0);  // cnoc off
    gBwMsg[18] = bcmCmd(true, true, 0, 1);   // cnoc on
    gBwMsg[4] = 1;

    IOLog("OPD2515-GPU: HFI tables ready: %u GPU OPPs (%u..%u MHz), %u GMU OPPs, %u BW lvls | SH0@0x%x MC0@0x%x ACV@0x%x CN0@0x%x\n",
          gNumGpu, gGpuMhz[1], gGpuMhz[gNumGpu - 1], gNumGmu, gNumBw,
          gBwMsg[24], gBwMsg[25], gBwMsg[26], gBwMsg[6]);
    return true;
}

// ---- Firmware parsing ----
struct FwBlock { uint32_t addr, size, type, value; };
uint32_t gFwVersion = 0;

bool fwCheck() {
    IOLog("OPD2515-GPU: pinned FW sizes: gmu=%llu sqe=%llu zap=%llu\n",
          (unsigned long long)opd2515_gmu_fw_size,
          (unsigned long long)opd2515_sqe_fw_size,
          (unsigned long long)opd2515_zap_fw_size);
    if (opd2515_gmu_fw_size < sizeof(FwBlock)) {
        IOLog("OPD2515-GPU: gen80900_gmu.bin not linked; GPU stays off\n");
        return false;
    }
    uint32_t blocks = 0, dataBlocks = 0, itcm = 0, dtcm = 0, mem = 0;
    gFwVersion = 0;
    for (uint64_t at = 0; at + sizeof(FwBlock) <= opd2515_gmu_fw_size;) {
        FwBlock b = {};
        memcpy(&b, opd2515_gmu_fw_image + at, sizeof(b));
        if (at + sizeof(b) + b.size > opd2515_gmu_fw_size) {
            IOLog("OPD2515-GPU: gen80900_gmu.bin truncated at block %u\n", blocks);
            return false;
        }
        if (b.size >= 4 && b.type == kFwBlockTypeData) {
            ++dataBlocks;
            if (b.addr - kItcmBase < kTcmSize) {
                itcm += b.size;
            } else if (b.addr - kDtcmBase < kTcmSize) {
                dtcm += b.size;
                if (kDtcmBase + 0x3fe0u >= b.addr && kDtcmBase + 0x3fe4u <= b.addr + b.size) {
                    memcpy(&gFwVersion, opd2515_gmu_fw_image + at + sizeof(b) + (kDtcmBase + 0x3fe0u - b.addr), 4);
                }
            } else {
                mem += b.size;
            }
        }
        ++blocks;
        at += sizeof(b) + b.size;
    }
    IOLog("OPD2515-GPU: gen80900_gmu.bin OK: %u blocks (%u data: ITCM=%u DTCM=%u MEM=%u), ver=0x%08x (%u.%u.%u)\n",
          blocks, dataBlocks, itcm, dtcm, mem, gFwVersion,
          gFwVersion >> 28, (gFwVersion >> 16) & 0xfffu, gFwVersion & 0xffffu);
    return dataBlocks != 0 && itcm != 0;
}

// ---- GMU & 3D Core Memory + 4 KiB SMMU Page Tables (39-bit VA -> 36-bit PA) ----
struct GmuBlock {
    const char *name;
    uint32_t iova, size;
    bool contiguous;
    uint64_t attr;
    IOBufferMemoryDescriptor *desc;
    vm_offset_t va;
    uint64_t pa0;
};

GmuBlock gIcache      = {"icache",  kIcacheIova,  kIcacheSize,  false, kPteGmu,                       nullptr, 0, 0};
GmuBlock gDummy       = {"dummy",   kDummyIova,   kDummySize,   false, kPteGmu,                       nullptr, 0, 0};
GmuBlock gGmuLog      = {"log",     kLogIova,     kLogSize,     false, kPteGmu,                       nullptr, 0, 0};
GmuBlock gHfiMem      = {"hfi",     kHfiIova,     kHfiSize,     true,  kPteGmu,                       nullptr, 0, 0};
GmuBlock gGmuDebug    = {"debug",   kDebugIova,   kDebugSize,   false, kPteGmu,                       nullptr, 0, 0};
GmuBlock gCoreRing    = {"ring",    kRingIova,    kRingSize,    true,  kPteCore,                      nullptr, 0, 0};
GmuBlock gCoreSqe     = {"sqe",     kSqeIova,     kSqeSize,     false, kPteCore | kPteReadOnly,       nullptr, 0, 0};
GmuBlock gCoreScratch = {"scratch", kScratchIova, kScratchSize, true,  kPteCore,                      nullptr, 0, 0};
GmuBlock gCorePwrup   = {"pwrup",   kPwrupIova,   kPwrupSize,   false, kPteCore,                      nullptr, 0, 0};
GmuBlock gCoreIb      = {"ib",      kIbIova,      kIbSize,      false, kPteCore,                      nullptr, 0, 0};
GmuBlock *const gGmuBlocks[] = {
    &gIcache, &gDummy, &gGmuLog, &gHfiMem, &gGmuDebug,
    &gCoreRing, &gCoreSqe, &gCoreScratch, &gCorePwrup, &gCoreIb,
};
constexpr unsigned kNumGmuBlocks = sizeof(gGmuBlocks) / sizeof(gGmuBlocks[0]);

IOBufferMemoryDescriptor *gTableGroups[(kTablesMax + kTablesPerGroup - 1) / kTablesPerGroup] = {};
uint64_t *gTables[kTablesMax] = {};
uint64_t gTablePa[kTablesMax] = {};
unsigned gNumTables = 0;

int tableNew() {
    if (gNumTables >= kTablesMax) return -1;
    const unsigned grp = gNumTables / kTablesPerGroup;
    const unsigned slot = gNumTables % kTablesPerGroup;
    if (slot == 0) {
        IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            kTablesPerGroup * kTableBytes, kPhysMask36);
        if (!d) return -1;
        if (d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            d->release();
            return -1;
        }
        IOByteCount segLen = 0;
        const addr64_t pa = d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (!pa || segLen < kTablesPerGroup * kTableBytes || (pa >> 36) != 0) {
            d->complete(kIODirectionInOut);
            d->release();
            return -1;
        }
        bzero(d->getBytesNoCopy(), kTablesPerGroup * kTableBytes);
        gTableGroups[grp] = d;
    }
    IOBufferMemoryDescriptor *d = gTableGroups[grp];
    IOByteCount segLen = 0;
    const vm_offset_t baseVa = reinterpret_cast<vm_offset_t>(d->getBytesNoCopy());
    const uint64_t basePa = d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    gTables[gNumTables] = reinterpret_cast<uint64_t *>(baseVa + kTableBytes * slot);
    gTablePa[gNumTables] = basePa + kTableBytes * slot;
    return static_cast<int>(gNumTables++);
}

int tableOf(uint64_t entry) {
    const uint64_t pa = entry & kPteAddrMask;
    for (unsigned i = 0; i < gNumTables; ++i) {
        if (gTablePa[i] == pa) return static_cast<int>(i);
    }
    return -1;
}

bool mapPage(uint64_t iova, uint64_t pa, uint64_t attr) {
    if ((gNumTables == 0 && tableNew() != 0) || (iova >> 39) != 0 || (pa >> 36) != 0) return false;
    int t = 0;
    for (unsigned level = 0; level < 2; ++level) {
        uint64_t *e = &gTables[t][(iova >> (30 - 9 * level)) & 0x1ffu];
        if (!(*e & 1ULL)) {
            const int n = tableNew();
            if (n < 0) return false;
            *e = gTablePa[n] | kPteValid;
        }
        t = tableOf(*e);
        if (t < 0) return false;
    }
    gTables[t][(iova >> 12) & 0x1ffu] = (pa & kPteAddrMask) | (attr ? attr : kPteGmu) | kPteValid;
    return true;
}

void gmuMemoryFree() {
    for (unsigned i = 0; i < kNumGmuBlocks; ++i) {
        if (gGmuBlocks[i]->desc) {
            gGmuBlocks[i]->desc->complete(kIODirectionInOut);
            gGmuBlocks[i]->desc->release();
            gGmuBlocks[i]->desc = nullptr;
            gGmuBlocks[i]->va = 0;
            gGmuBlocks[i]->pa0 = 0;
        }
    }
    const unsigned groups = (gNumTables + kTablesPerGroup - 1) / kTablesPerGroup;
    for (unsigned i = 0; i < groups; ++i) {
        if (gTableGroups[i]) {
            gTableGroups[i]->complete(kIODirectionInOut);
            gTableGroups[i]->release();
            gTableGroups[i] = nullptr;
        }
    }
    gNumTables = 0;
}

__attribute__((noinline))
bool gmuMemoryMake() {
    for (unsigned i = 0; i < kNumGmuBlocks; ++i) {
        GmuBlock *b = gGmuBlocks[i];
        b->desc = b->contiguous
            ? IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                  kernel_task,
                  static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
                  b->size, kPhysMask36)
            : IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, b->size, 4096u);
        if (!b->desc || b->desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            IOLog("OPD2515-GPU: alloc %s (%u B) failed\n", b->name, b->size);
            if (b->desc) { b->desc->release(); b->desc = nullptr; }
            return false;
        }
        b->va = reinterpret_cast<vm_offset_t>(b->desc->getBytesNoCopy());
        bzero(reinterpret_cast<void *>(b->va), b->size);

        IOByteCount segLen = 0;
        b->pa0 = b->desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (b->contiguous && (!b->pa0 || segLen < b->size)) {
            IOLog("OPD2515-GPU: %s not physically contiguous (seg=%llu < %u)\n",
                  b->name, (unsigned long long)segLen, b->size);
            return false;
        }
        for (uint32_t off = 0; off < b->size; off += 4096u) {
            IOByteCount len = 0;
            const uint64_t pa = b->desc->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
            if (!pa || len < 4096u || !mapPage(b->iova + off, pa, b->attr)) {
                IOLog("OPD2515-GPU: mapPage failed for %s +0x%x (pa=0x%llx)\n",
                      b->name, off, (unsigned long long)pa);
                return false;
            }
        }
        toMemory(b->va, b->size);
    }
    for (unsigned i = 0; i < gNumTables; ++i) {
        toMemory(reinterpret_cast<vm_offset_t>(gTables[i]), kTableBytes);
    }
    IOLog("OPD2515-GPU: GMU mem ready: icache=0x%x(%u KB) log=0x%x hfi=0x%x(pa=0x%llx) | %u pts root=0x%llx\n",
          kIcacheIova, kIcacheSize / 1024u, kLogIova, kHfiIova,
          (unsigned long long)gHfiMem.pa0, gNumTables, (unsigned long long)gTablePa[0]);
    return true;
}

// ---- GPU SMMU context bank for GMU Stream 5 ----
int gCtxCb = -1, gCtxSmr = -1;
uint32_t gOldSmr = 0, gOldS2cr = 0, gOldCbar = 0, gOldCba2r = 0, gOldSctlr = 0, gOldActlr = 0, gOldScr0 = 0;
bool gScr0Changed = false;

bool smmuTlbSyncGlobal() {
    W_SMMU(kSmmuStlbgsync, "sTLBGSYNC", 0);
    return waitBits(gSmmu + kSmmuStlbgstatus, 1u, 0u, 100000);
}

__attribute__((noinline))
bool smmuContextOn() {
    Snapshot &s = gAfter;
    takeSnapshot(s, true);
    if (!s.smmu) {
        IOLog("OPD2515-GPU: SMMU not readable with CX on\n");
        return false;
    }
    IOLog("OPD2515-GPU: live SMMU sCR0=0x%08x smrs=%u cbs=%u pg=%u np=%u gfsr=0x%08x\n",
          s.scr0, s.nsmr, s.ncb, gSmmuPgSize, gSmmuNumPage, s.gfsr);
    for (uint32_t i = 0; i < s.nsmr; ++i) {
        if ((s.smr[i] & kSmrValid) && (((s.smr[i] ^ kGmuStream) & ~(s.smr[i] >> 16) & 0x7fffu) == 0)) {
            IOLog("OPD2515-GPU: SMR %u (0x%x) already matches stream %u (S2CR 0x%x); refusing takeover\n",
                  i, s.smr[i], kGmuStream, s.s2cr[i]);
            return false;
        }
    }
    gCtxSmr = -1;
    gCtxCb = -1;
    for (uint32_t i = 0; i < s.nsmr && gCtxSmr < 0; ++i) {
        if (!(s.smr[i] & kSmrValid)) gCtxSmr = static_cast<int>(i);
    }
    // Keep CB 0 reserved for the 3D core; pick first free CB >= 1 for GMU.
    for (uint32_t i = 1; i < s.ncb && gCtxCb < 0; ++i) {
        bool used = (s.cbSctlr[i] & 1u) != 0;
        for (uint32_t j = 0; j < s.nsmr; ++j) {
            used |= (s.smr[j] & kSmrValid) && (((s.s2cr[j] >> 16) & 3u) == 0) && ((s.s2cr[j] & 0xffu) == i);
        }
        if (!used) gCtxCb = static_cast<int>(i);
    }
    if (gCtxSmr < 0 || gCtxCb < 0) {
        IOLog("OPD2515-GPU: no free SMMU SMR (%d) or CB (%d)\n", gCtxSmr, gCtxCb);
        gCtxSmr = gCtxCb = -1;
        return false;
    }

    const uint32_t cb = static_cast<uint32_t>(gCtxCb);
    const uint32_t smrVal = kSmrValid | kGmuStream;
    const uint64_t root = gTablePa[0] | (1ULL << 48);  // ASID 1

    gOldScr0 = s.scr0;
    gOldSmr = s.smr[gCtxSmr];
    gOldS2cr = s.s2cr[gCtxSmr];
    gOldCbar = s.cbar[cb];
    gOldCba2r = rd32(gSmmu + smmuCba2r(cb));
    gOldSctlr = s.cbSctlr[cb];
    gOldActlr = rd32(gSmmu + smmuCb(cb) + kCbActlr);
    IOLog("OPD2515-GPU: SMMU assigning SMR %d + CB %u for GMU stream %u (TTBR0=0x%llx)\n",
          gCtxSmr, cb, kGmuStream, (unsigned long long)root);

    W_SMMU(smmuCb(cb) + kCbSctlr, "CB_SCTLR", 0);
    W_SMMU(smmuCb(cb) + kCbActlr, "CB_ACTLR", __atomic_load_n(&gGpuActlrTarget, __ATOMIC_ACQUIRE));
    W_SMMU(smmuCba2r(cb), "CBA2R", 1);
    W_SMMU(smmuCbar(cb), "CBAR", kCbarS1);
    W_SMMU(smmuCb(cb) + kCbTcr2, "CB_TCR2", kTcr2_36);
    W_SMMU(smmuCb(cb) + kCbTcr, "CB_TCR", kTcr39);
    W_SMMU(smmuCb(cb) + kCbTtbr0, "CB_TTBR0_LO", static_cast<uint32_t>(root));
    W_SMMU(smmuCb(cb) + kCbTtbr0 + 4, "CB_TTBR0_HI", static_cast<uint32_t>(root >> 32));
    W_SMMU(smmuCb(cb) + kCbTtbr1, "CB_TTBR1_LO", 0);
    W_SMMU(smmuCb(cb) + kCbTtbr1 + 4, "CB_TTBR1_HI", 0);
    W_SMMU(smmuCb(cb) + kCbMair0, "CB_MAIR0", kMair0Nc);
    W_SMMU(smmuCb(cb) + kCbMair1, "CB_MAIR1", 0);
    W_SMMU(smmuCb(cb) + kCbFsr, "CB_FSR", kFsrAll);
    W_SMMU(smmuCb(cb) + kCbTlbiasid, "CB_TLBIASID", 1);
    W_SMMU(smmuCb(cb) + kCbTlbsync, "CB_TLBSYNC", 0);
    if (!waitBits(gSmmu + smmuCb(cb) + kCbTlbstatus, 1u, 0u, 100000)) {
        IOLog("OPD2515-GPU: SMMU CB %u TLB sync timeout\n", cb);
        return false;
    }
    W_SMMU(smmuCb(cb) + kCbSctlr, "CB_SCTLR", kSctlrOn);
    W_SMMU(smmuS2cr(static_cast<uint32_t>(gCtxSmr)), "S2CR", cb);
    W_SMMU(smmuSmr(static_cast<uint32_t>(gCtxSmr)), "SMR", smrVal);
    if (s.scr0 & kSmmuScr0ClientPd) {
        W_SMMU(kSmmuTlbiAllNsnh, "TLBIALLNSNH", 0);
        W_SMMU(kSmmuTlbiAllH, "TLBIALLH", 0);
        if (!smmuTlbSyncGlobal()) {
            IOLog("OPD2515-GPU: SMMU global TLB sync timeout\n");
            return false;
        }
        W_SMMU(kSmmuScr0, "sCR0", s.scr0 & ~kSmmuScr0ClientPd);
        gScr0Changed = true;
    }
    if (rd32(gSmmu + smmuSmr(static_cast<uint32_t>(gCtxSmr))) != smrVal ||
        (rd32(gSmmu + smmuS2cr(static_cast<uint32_t>(gCtxSmr))) & 0x300ffu) != cb ||
        !(rd32(gSmmu + smmuCb(cb) + kCbSctlr) & 1u) ||
        (rd32(gSmmu + kSmmuScr0) & kSmmuScr0ClientPd)) {
        IOLog("OPD2515-GPU: SMMU verify failed (smr=0x%x s2cr=0x%x sctlr=0x%x sCR0=0x%x)\n",
              rd32(gSmmu + smmuSmr(static_cast<uint32_t>(gCtxSmr))),
              rd32(gSmmu + smmuS2cr(static_cast<uint32_t>(gCtxSmr))),
              rd32(gSmmu + smmuCb(cb) + kCbSctlr), rd32(gSmmu + kSmmuScr0));
        return false;
    }
    return true;
}

bool smmuFaulted(const char *when) {
    if (gCtxCb < 0) return false;
    const uint32_t cb = static_cast<uint32_t>(gCtxCb);
    const uint32_t fsr = rd32(gSmmu + smmuCb(cb) + kCbFsr);
    if (!(fsr & kFsrAll)) return false;
    IOLog("OPD2515-GPU: SMMU FAULT (%s): fsr=0x%x far=0x%x%08x fsynr0=0x%x\n",
          when, fsr,
          rd32(gSmmu + smmuCb(cb) + kCbFar + 4),
          rd32(gSmmu + smmuCb(cb) + kCbFar),
          rd32(gSmmu + smmuCb(cb) + kCbFsynr0));
    return true;
}

void smmuContextOff() {
    if (gCtxCb < 0) return;
    const uint32_t cb = static_cast<uint32_t>(gCtxCb);
    if (!smmuReadable()) {
        gCtxCb = gCtxSmr = -1;
        return;
    }
    // Never write back reset garbage if CX was collapsed at initial survey.
    W_SMMU(smmuSmr(static_cast<uint32_t>(gCtxSmr)), "SMR", gFound.smmu ? gOldSmr : 0u);
    W_SMMU(smmuS2cr(static_cast<uint32_t>(gCtxSmr)), "S2CR", gFound.smmu ? gOldS2cr : kS2crFault);
    W_SMMU(smmuCb(cb) + kCbTlbiasid, "CB_TLBIASID", 1);
    W_SMMU(smmuCb(cb) + kCbTlbsync, "CB_TLBSYNC", 0);
    (void)waitBits(gSmmu + smmuCb(cb) + kCbTlbstatus, 1u, 0u, 100000);
    W_SMMU(smmuCb(cb) + kCbSctlr, "CB_SCTLR", gFound.smmu ? (gOldSctlr & ~1u) : 0u);
    if (gFound.smmu) {
        W_SMMU(smmuCbar(cb), "CBAR", gOldCbar);
        W_SMMU(smmuCba2r(cb), "CBA2R", gOldCba2r);
        W_SMMU(smmuCb(cb) + kCbActlr, "CB_ACTLR", gOldActlr);
    }
    if (gScr0Changed) {
        W_SMMU(kSmmuScr0, "sCR0", gOldScr0);
        gScr0Changed = false;
    }
    gCtxCb = gCtxSmr = -1;
}

// ---- TrustZone SCM (serialized via IOLock, handles INTERRUPTED / WAITQ_RESUME / WAITQ_ACK) ----
int32_t scmCall(uint64_t fn, uint64_t arginfo, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t *answer) {
    if (gScmLock) IOLockLock(gScmLock);
    uint64_t session = 0, f = fn, ai = arginfo, xa = a, xb = b, xc = c, xd = d;
    int waits = 0;
    int32_t ret = -1;

    for (int i = 0; i < 100; ++i) {
        register uint64_t x0 __asm__("x0") = (i == 0 || f != fn) ? f : 1ULL;
        register uint64_t x1 __asm__("x1") = ai;
        register uint64_t x2 __asm__("x2") = xa;
        register uint64_t x3 __asm__("x3") = xb;
        register uint64_t x4 __asm__("x4") = xc;
        register uint64_t x5 __asm__("x5") = xd;
        register uint64_t x6 __asm__("x6") = session;
        register uint64_t x7 __asm__("x7") = 0;

        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                         :
                         : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
        session = x6;
        if (x0 == 1ULL) {
            f = fn;
            continue;
        }
        if (x0 == 2ULL && waits < 300) {
            if (waits++ == 0) {
                IOLog("OPD2515-GPU: TZ call 0x%llx waitq resume (wq=0x%llx ctx=0x%llx)\n",
                      (unsigned long long)fn, (unsigned long long)x1, (unsigned long long)x2);
            }
            IOSleep(10);
            f = (1ULL << 30) | (2ULL << 24) | (0x24ULL << 8) | 2ULL;  // WAITQ_RESUME
            ai = 1;
            xa = x2;
            xb = xc = xd = 0;
            session = 0;
            i = 0;
            continue;
        }
        if (x0 == 3ULL && waits < 300) {
            if (waits++ == 0) {
                IOLog("OPD2515-GPU: TZ call 0x%llx waitq ack (ctx=0x%llx)\n",
                      (unsigned long long)fn, (unsigned long long)x2);
            }
            f = (1ULL << 30) | (2ULL << 24) | (0x24ULL << 8) | 1ULL;  // WAITQ_ACK
            ai = 1;
            xa = x2 & 0xffffffffULL;
            xb = xc = xd = 0;
            session = 0;
            i = 0;
            continue;
        }
        if (answer) *answer = x1;
        ret = static_cast<int32_t>(x0);
        break;
    }

    if (gScmLock) IOLockUnlock(gScmLock);
    return ret;
}

// ---- GPUCC / CX GDSC / PLL0 power-up & reverse teardown ----
struct PowerTook {
    bool gdscWaits, cx, gpll0Div, gemnoc, pllConfigured, pllEnabled, gmuRcg, hubRcg;
    bool ahb, cxGmu, cxo, hubCxInt, smmuVote;
    uint32_t gdscr, gmuCfg, hubCfg;
    uint32_t pll[13];
};
PowerTook gTook = {};
constexpr uint32_t kPllRegs[13] = {
    kPllMode, kPllOpmode, kPllState, kPllStatus, kPllL, kPllAlpha,
    kPllUserCtl, kPllUserCtlU, kPllConfigCtl, kPllConfigCtlU, kPllConfigCtlU1,
    kPllTestCtl, kPllTestCtlU
};

bool branchOn(uint32_t cbcr, const char *name, bool &tookIt, bool poll) {
    if (rdCc(cbcr) & kCbcrEnable) return true;
    W_CC(cbcr, name, rdCc(cbcr) | kCbcrEnable);
    tookIt = true;
    if (!poll) {
        IODelay(10);
        return true;
    }
    if (!waitBits(gpuccVa(cbcr), kCbcrOff, 0u, 2000)) {
        IOLog("OPD2515-GPU: %s stayed off (0x%x)\n", name, rdCc(cbcr));
        return false;
    }
    return true;
}

void branchBack(uint32_t cbcr, const char *name, bool &tookIt) {
    if (tookIt) {
        W_CC(cbcr, name, rdCc(cbcr) & ~kCbcrEnable);
        tookIt = false;
    }
}

bool rcgSet(uint32_t rcgr, uint32_t cfg, const char *name) {
    char nCmd[24], nCfg[24];
    snprintf(nCmd, sizeof(nCmd), "%s_CMD", name);
    snprintf(nCfg, sizeof(nCfg), "%s_CFG", name);
    W_CC(rcgr, nCmd, rdCc(rcgr) | kRcgRootEn);
    W_CC(rcgr + 4, nCfg, (rdCc(rcgr + 4) & ~kRcgCfgMask) | cfg);
    W_CC(rcgr, nCmd, rdCc(rcgr) | kRcgUpdate);
    if (!waitBits(gpuccVa(rcgr), kRcgUpdate, 0u, 5000)) {
        IOLog("OPD2515-GPU: %s update timeout (cmd=0x%x cfg=0x%x)\n", name, rdCc(rcgr), rdCc(rcgr + 4));
        W_CC(rcgr, nCmd, rdCc(rcgr) & ~kRcgRootEn);
        return false;
    }
    W_CC(rcgr, nCmd, rdCc(rcgr) & ~kRcgRootEn);
    return true;
}

bool pll0On() {
    const vm_offset_t p = gpuccVa(kPll0);
    for (unsigned i = 0; i < 13; ++i) gTook.pll[i] = rd32(p + kPllRegs[i]);
    if (rd32(p + kPllUserCtl) & kPllVoteRun) {
        IOLog("OPD2515-GPU: PLL0 in FSM vote mode (0x%x); aborting\n", rd32(p + kPllUserCtl));
        return false;
    }
    if ((rd32(p + kPllOpmode) & kPllRun) && (rd32(p + kPllMode) & kPllOutCtrl)) {
        IOLog("OPD2515-GPU: PLL0 already running (mode=0x%x L=0x%x)\n", rd32(p + kPllMode), rd32(p + kPllL));
        return true;
    }
    gTook.pllConfigured = true;
    W_CC(kPll0 + kPllL,           "PLL0_L",           0x31u | (0x48u << 16));
    W_CC(kPll0 + kPllAlpha,       "PLL0_ALPHA",       0x7aaau);
    W_CC(kPll0 + kPllConfigCtl,   "PLL0_CONFIG_CTL",  0x25c400e7u);
    W_CC(kPll0 + kPllConfigCtlU,  "PLL0_CONFIG_CTLU", 0x0a8062e0u);
    W_CC(kPll0 + kPllConfigCtlU1, "PLL0_CONFIG_CTLU1",0xf51dea20u);
    W_CC(kPll0 + kPllUserCtl,     "PLL0_USER_CTL",    0x00000408u);
    W_CC(kPll0 + kPllUserCtlU,    "PLL0_USER_CTL_U",  0x00000002u);
    W_CC(kPll0 + kPllMode,        "PLL0_MODE",        rd32(p + kPllMode) & ~kPllOutCtrl);
    W_CC(kPll0 + kPllOpmode,      "PLL0_OPMODE",      kPllStandby);
    W_CC(kPll0 + kPllMode,        "PLL0_MODE",        rd32(p + kPllMode) | kPllResetN);
    gTook.pllEnabled = true;
    W_CC(kPll0 + kPllOpmode,      "PLL0_OPMODE",      kPllRun);
    if (!waitBits(p + kPllMode, kPllLockDet, kPllLockDet, 2000)) {
        IOLog("OPD2515-GPU: PLL0 lock timeout (mode=0x%x state=0x%x)\n", rd32(p + kPllMode), rd32(p + kPllState));
        return false;
    }
    W_CC(kPll0 + kPllUserCtl,     "PLL0_USER_CTL",    rd32(p + kPllUserCtl) | kPllOutMask);
    W_CC(kPll0 + kPllMode,        "PLL0_MODE",        rd32(p + kPllMode) | kPllOutCtrl);
    IOLog("OPD2515-GPU: PLL0 locked: mode=0x%x L=0x%x alpha=0x%x uctl=0x%x\n",
          rd32(p + kPllMode), rd32(p + kPllL), rd32(p + kPllAlpha), rd32(p + kPllUserCtl));
    return true;
}

void pll0Back() {
    if (gTook.pllEnabled) {
        W_CC(kPll0 + kPllMode,    "PLL0_MODE",     rdCc(kPll0 + kPllMode) & ~kPllOutCtrl);
        W_CC(kPll0 + kPllUserCtl, "PLL0_USER_CTL", rdCc(kPll0 + kPllUserCtl) & ~kPllOutMask);
        W_CC(kPll0 + kPllOpmode,  "PLL0_OPMODE",   kPllStandby);
        gTook.pllEnabled = false;
    }
    if (gTook.pllConfigured) {
        for (unsigned i = 4; i < 13; ++i) {
            if (rdCc(kPll0 + kPllRegs[i]) != gTook.pll[i]) {
                W_CC(kPll0 + kPllRegs[i], "PLL0_RESTORE", gTook.pll[i]);
            }
        }
        W_CC(kPll0 + kPllOpmode, "PLL0_OPMODE_RESTORE", gTook.pll[1]);
        W_CC(kPll0 + kPllMode,   "PLL0_MODE_RESTORE",   gTook.pll[0]);
        gTook.pllConfigured = false;
    }
}

__attribute__((noinline))
bool powerUp() {
    bzero(&gTook, sizeof(gTook));
    gTook.gdscr = rdCc(kCxGdscr);
    if ((gTook.gdscr & kGdscWaitMask) != kGdscWaitCx) {
        W_CC(kCxGdscr, "CX_GDSCR_WAITS", (rdCc(kCxGdscr) & ~kGdscWaitMask) | kGdscWaitCx);
        gTook.gdscWaits = true;
    }
    if (!cxOn()) {
        W_CC(kCxGdscr, "CX_GDSCR", rdCc(kCxGdscr) & ~kGdscSwCollapse);
        gTook.cx = true;
        IODelay(1);
        if (!waitBits(gpuccVa(kCxGdsHwCtrl), kGdscPowerOn, kGdscPowerOn, 2000)) {
            IOLog("OPD2515-GPU: CX GDSC did not power on (gdscr=0x%x hw=0x%x)\n",
                  rdCc(kCxGdscr), rdCc(kCxGdsHwCtrl));
            return false;
        }
        IODelay(1);
    }
    if (!(rdCc(kCxGdscr) & kGdscRetainFf)) {
        W_CC(kCxGdscr, "CX_GDSCR_RETAIN", rdCc(kCxGdscr) | kGdscRetainFf);
    }

    if (!(rd32(gGcc + kGccGpll0Vote) & kGccVoteGpll0Div)) {
        W_GCC(kGccGpll0Vote, "GCC_GPLL0_VOTE", rd32(gGcc + kGccGpll0Vote) | kGccVoteGpll0Div);
        gTook.gpll0Div = true;
        IODelay(10);
    }

    gTook.gmuCfg = rdCc(kGmuRcgr + 4);
    gTook.hubCfg = rdCc(kHubRcgr + 4);
    if (!pll0On()) return false;
    gTook.gmuRcg = true;
    if (!rcgSet(kGmuRcgr, kRcgCfgGmu475, "GMU_RCGR")) return false;
    gTook.hubRcg = true;
    if (!rcgSet(kHubRcgr, kRcgCfgHub150, "HUB_RCGR")) return false;

    if (!branchOn(kCbcrAhb, "CBCR_AHB", gTook.ahb, false) ||
        !branchOn(kCbcrCxGmu, "CBCR_CX_GMU", gTook.cxGmu, true) ||
        !branchOn(kCbcrCxo, "CBCR_CXO", gTook.cxo, true)) {
        return false;
    }
    if (!(rd32(gGcc + kGccGpuGemnocGfxCbcr) & kCbcrEnable)) {
        W_GCC(kGccGpuGemnocGfxCbcr, "GCC_GPU_GEMNOC_GFX", rd32(gGcc + kGccGpuGemnocGfxCbcr) | kCbcrEnable);
        gTook.gemnoc = true;
        (void)waitBits(gGcc + kGccGpuGemnocGfxCbcr, kCbcrOff, 0u, 2000);
    }
    if (!branchOn(kCbcrHubCxInt, "CBCR_HUB_CX_INT", gTook.hubCxInt, true) ||
        !branchOn(kCbcrSmmuVote, "CBCR_SMMU_VOTE", gTook.smmuVote, true)) {
        return false;
    }
    if (!gmuReadable()) {
        IOLog("OPD2515-GPU: GMU clocks not all running after powerUp\n");
        return false;
    }

    const uint64_t t0 = mach_absolute_time();
    const uint32_t c0 = rdG(GMU_ALWAYS_ON_COUNTER_L);
    IOSleep(10);
    const uint32_t c1 = rdG(GMU_ALWAYS_ON_COUNTER_L);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    const uint32_t aoHz = ns ? static_cast<uint32_t>(static_cast<uint64_t>(c1 - c0) * 1000000000ULL / ns) : 0;
    IOLog("OPD2515-GPU: power UP! GMU AON=%u Hz (expect ~19.2MHz) sysreset=0x%x fwver=0x%x rscc0=0x%x\n",
          aoHz, rdG(GMU_CM3_SYSRESET), rdG(GMU_CORE_FW_VERSION), rdRscc(GPU_RSCC_RSC_STATUS0_DRV0));
    return true;
}

void powerBack() {
    branchBack(kCbcrSmmuVote, "CBCR_SMMU_VOTE", gTook.smmuVote);
    branchBack(kCbcrHubCxInt, "CBCR_HUB_CX_INT", gTook.hubCxInt);
    if (gTook.gemnoc) {
        W_GCC(kGccGpuGemnocGfxCbcr, "GCC_GPU_GEMNOC_GFX", rd32(gGcc + kGccGpuGemnocGfxCbcr) & ~kCbcrEnable);
        gTook.gemnoc = false;
    }
    branchBack(kCbcrCxo, "CBCR_CXO", gTook.cxo);
    branchBack(kCbcrCxGmu, "CBCR_CX_GMU", gTook.cxGmu);
    branchBack(kCbcrAhb, "CBCR_AHB", gTook.ahb);
    if (gTook.hubRcg) {
        if ((rdCc(kHubRcgr + 4) & kRcgCfgMask) != (gTook.hubCfg & kRcgCfgMask)) {
            (void)rcgSet(kHubRcgr, gTook.hubCfg & kRcgCfgMask, "HUB_RCGR");
        }
        gTook.hubRcg = false;
    }
    if (gTook.gmuRcg) {
        if ((rdCc(kGmuRcgr + 4) & kRcgCfgMask) != (gTook.gmuCfg & kRcgCfgMask)) {
            (void)rcgSet(kGmuRcgr, gTook.gmuCfg & kRcgCfgMask, "GMU_RCGR");
        }
        gTook.gmuRcg = false;
    }
    pll0Back();
    if (gTook.gpll0Div) {
        W_GCC(kGccGpll0Vote, "GCC_GPLL0_VOTE", rd32(gGcc + kGccGpll0Vote) & ~kGccVoteGpll0Div);
        gTook.gpll0Div = false;
    }
    if (gTook.cx) {
        W_CC(kCxGdscr, "CX_GDSCR", rdCc(kCxGdscr) | kGdscSwCollapse);
        gTook.cx = false;
        IOSleep(1);
        IOLog("OPD2515-GPU: CX collapse requested: hw_ctrl=0x%08x (%s)\n",
              rdCc(kCxGdsHwCtrl), cxOn() ? "still on" : "off");
    }
    if (gTook.gdscWaits || (rdCc(kCxGdscr) & kGdscRetainFf) != (gTook.gdscr & kGdscRetainFf)) {
        const uint32_t mask = kGdscWaitMask | kGdscRetainFf;
        W_CC(kCxGdscr, "CX_GDSCR_RESTORE", (rdCc(kCxGdscr) & ~mask) | (gTook.gdscr & mask));
        gTook.gdscWaits = false;
    }
}

// ---- HFI & GMU lifecycle ----
struct HfiQueueHeader {
    uint32_t status, iova, type, size, msg_size, dropped, rx_watermark, tx_watermark,
             rx_request, tx_request, read_index, write_index;
};

struct HfiTableHeader {
    uint32_t version, size, qhdr0_offset, qhdr_size, num_queues, active_queues;
};

constexpr unsigned kHfiQueues     = 3;
constexpr unsigned kHfiQueueWords = 1024;

volatile uint8_t *gHfi = nullptr;
bool gGmuStarted = false, gOobSet = false;
uint32_t gHfiSeq = 0;
uint32_t gChipId = 0;

volatile HfiQueueHeader *hfiQ(unsigned n) {
    return reinterpret_cast<volatile HfiQueueHeader *>(gHfi + sizeof(HfiTableHeader)) + n;
}

volatile uint32_t *hfiData(unsigned n) {
    return reinterpret_cast<volatile uint32_t *>(gHfi + 4096u * (n + 1u));
}

bool hfiInit() {
    gHfi = reinterpret_cast<volatile uint8_t *>(ml_io_map_unmappable(gHfiMem.pa0, kHfiSize, VM_WIMG_WCOMB));
    if (!gHfi) {
        IOLog("OPD2515-GPU: ml_io_map_unmappable(HFI) failed\n");
        return false;
    }
    toMemory(gHfiMem.va, kHfiSize);
    volatile HfiTableHeader *t = reinterpret_cast<volatile HfiTableHeader *>(gHfi);
    t->version = 0;
    t->size = sizeof(HfiTableHeader) + kHfiQueues * sizeof(HfiQueueHeader);
    t->qhdr0_offset = sizeof(HfiTableHeader) / 4;
    t->qhdr_size = sizeof(HfiQueueHeader) / 4;
    t->num_queues = kHfiQueues;
    t->active_queues = kHfiQueues;
    for (unsigned i = 0; i < kHfiQueues; ++i) {
        volatile HfiQueueHeader *h = hfiQ(i);
        h->iova = kHfiIova + 4096u * (i + 1u);
        h->type = (10u << 8) | i;
        h->status = 1;
        h->size = kHfiQueueWords;
        h->msg_size = 0;
        h->dropped = 0;
        h->rx_watermark = 1;
        h->tx_watermark = 1;
        h->rx_request = 1;
        h->tx_request = 0;
        h->read_index = 0;
        h->write_index = 0;
    }
    settle();
    return true;
}

void hfiStop() {
    for (unsigned i = 0; gHfi && i < kHfiQueues; ++i) {
        if (hfiQ(i)->read_index != hfiQ(i)->write_index) {
            IOLog("OPD2515-GPU: HFI q%u non-empty on stop\n", i);
        }
        hfiQ(i)->read_index = 0;
        hfiQ(i)->write_index = 0;
    }
}

void gmuLogTail() {
    const volatile uint32_t *log = reinterpret_cast<const volatile uint32_t *>(gGmuLog.va);
    const uint32_t next = rdG(GMU_GENERAL_9) & 0xffffu;
    toMemory(gGmuLog.va, kLogSize);
    IOLog("OPD2515-GPU: GMU diag: init=0x%x hfi=0x%x g2h=0x%x ao=0x%x pwr=0x%x rpmh=0x%x busy=0x%x rscc=0x%x log_at=%u\n",
          rdG(GMU_CM3_FW_INIT_RESULT), rdG(GMU_HFI_CTRL_STATUS), rdG(GMU_GMU2HOST_INTR_INFO),
          rdG(GMU_AO_HOST_INTERRUPT_STATUS), rdG(GMU_PWR_CLK_STATUS), rdG(GPU_GMU_CX_GMU_RPMH_POWER_STATE),
          rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS), rdRscc(GPU_RSCC_RSC_STATUS0_DRV0), next);
    for (uint32_t i = next > 12 ? next - 12 : 0; i < next && i + 2 <= kLogSize / 16u; i += 2) {
        IOLog("OPD2515-GPU:   gmulog %x %x %x %x | %x %x %x %x\n",
              log[4 * i], log[4 * i + 1], log[4 * i + 2], log[4 * i + 3],
              log[4 * i + 4], log[4 * i + 5], log[4 * i + 6], log[4 * i + 7]);
    }
    (void)smmuFaulted("GMU diag");
}

bool hfiReceive(unsigned q, uint32_t seq, uint32_t *error, uint32_t *outM2 = nullptr, uint32_t *outM3 = nullptr) {
    volatile HfiQueueHeader *h = hfiQ(q);
    volatile uint32_t *data = hfiData(q);
    bool answered = false;
    while (h->read_index != h->write_index) {
        uint32_t m[8] = {};
        uint32_t at = h->read_index % kHfiQueueWords;
        const uint32_t words = (data[at] >> 8) & 0xffu;
        for (uint32_t i = 0; i < words; ++i) {
            if (i < 8) m[i] = data[at];
            at = (at + 1u) % kHfiQueueWords;
        }
        h->read_index = ((at + 3u) / 4u * 4u) % kHfiQueueWords;
        if (((m[0] >> 16) & 0xfu) == 1u && (m[0] & 0xffu) != 100u && ((m[1] >> 20) & 0xfffu) == seq) {
            *error = opd2515_power::hfiAckErrorCode(words, m[2], m[3]);
            if (outM2) *outM2 = m[2];
            if (outM3) *outM3 = m[3];
            answered = true;
        } else if ((m[0] & 0xffu) == 100u) {
            IOLog("OPD2515-GPU: HFI GMU ERROR: 0x%x 0x%x 0x%x 0x%x\n", m[1], m[2], m[3], m[4]);
        } else {
            IOLog("OPD2515-GPU: HFI q%u msg(%u w): 0x%x 0x%x 0x%x 0x%x\n", q, words, m[0], m[1], m[2], m[3]);
        }
        if (words == 0) break;
    }
    return answered;
}

bool hfiSend(const char *what, uint32_t id, uint32_t *msg, uint32_t words, uint32_t *outM2 = nullptr, uint32_t *outM3 = nullptr) {
    volatile HfiQueueHeader *h = hfiQ(0);
    volatile uint32_t *data = hfiData(0);
    uint32_t at = h->write_index % kHfiQueueWords;
    const uint32_t seq = (++gHfiSeq) % 0xfffu;
    uint32_t error = 0;
    bool answered = false;

    msg[0] = (seq << 20) | (words << 8) | id;
    if (!gHfiQuiet) {
        IOLog("OPD2515-GPU: HFI > %s (id=%u words=%u seq=%u)\n", what, id, words, seq);
    }
    const uint32_t padded = (words + 3u) / 4u * 4u;
    for (uint32_t i = 0; i < padded; ++i) {
        data[at] = (i < words) ? msg[i] : 0xfafafafau;
        at = (at + 1u) % kHfiQueueWords;
    }
    settle();
    h->write_index = at;
    settle();
    const bool prevQuiet = gWlogQuiet;
    if (gHfiQuiet) gWlogQuiet = true;
    W_G(GMU_HOST2GMU_INTR_SET, 1);

    for (int i = 0; i < 1050 && !answered; ++i) {
        if (i < 50 && gHfiQuiet) IODelay(20);
        else IOSleep(1);
        const bool irq = (rdG(GMU_GMU2HOST_INTR_INFO) & 1u) != 0u;
        if (irq) W_G(GMU_GMU2HOST_INTR_CLR, 1);
        if (irq || hfiQ(1)->read_index != hfiQ(1)->write_index) {
            answered = hfiReceive(1, seq, &error, outM2, outM3);
            if (answered) break;
        }
    }
    if (gHfiQuiet) gWlogQuiet = prevQuiet;
    (void)hfiReceive(2, ~0u, &error);
    if (!answered || error != 0) {
        IOLog("OPD2515-GPU: HFI < %s: %s (err=0x%x)\n", what, answered ? "REFUSED" : "TIMEOUT 1s", error);
        sm8845_usbcon_printf("\r\n[gpu] HFI FAIL %s: %s err=0x%x\r\n", what, answered ? "REFUSED" : "TIMEOUT", error);
        gmuLogTail();
        return false;
    }
    if (!gHfiQuiet) {
        IOLog("OPD2515-GPU: HFI < %s: OK\n", what);
    }
    return true;
}

// Stage 7D.2 GMU IFPC & MINBW runtime state (strictly DEFAULT OFF at boot!)
bool              gIfpcArmed       = false;
volatile uint32_t gGpuMinbwWant    = 0u;
volatile uint32_t gGpuMinbwActive  = 0u;
volatile uint32_t gGpuIfpcWant     = 0u;
volatile uint32_t gGpuIfpcOn       = 0u;
volatile uint32_t gGpuIfpcFast     = 1u; // 1=stock-KGSL per-frame autonomous IFPC (OOB_GPU_CLEAR always released), 0=legacy 120ms hold
volatile uint32_t gIfpcCollapses   = 0u;
volatile uint32_t gIfpcWakeups     = 0u;
volatile uint32_t gIfpcFastWakeups = 0u;
volatile uint32_t gIfpcFenceRetries = 0u;
volatile uint32_t gIfpcFenceFallback = 0u;
volatile uint64_t gIfpcSamples     = 0ULL;
volatile uint64_t gIfpcOffSamples  = 0ULL;
volatile uint32_t gIfpcPct         = 0u; // ~1s sliding-window (64 x 16ms) instantaneous IFPC%
volatile uint32_t gIfpcCumPct      = 0u; // cumulative IFPC% since enable
uint64_t          gIfpcWinBits     = 0ULL;
uint32_t          gIfpcWinCount    = 0u;
uint32_t          gIfpcWinIdx      = 0u;
volatile uint32_t gIfpcSavedOpp    = 1u;
uint64_t          gIfpcIdleSinceNs = 0ULL;
uint32_t          gIfpcLastFence   = 0u;

static volatile uint32_t gGpuIdleUtilPct = 85u; // non-touch GPU DCVS target utilization (50..90%, E3 ABBA default 85 avoids ACV perfmode trap)
static volatile uint32_t gGpuDcvsWakeLow = 0u;  // 0=normal 16ms DCVS tick (no sub-OPP-5 submit wakeup storm), 1=legacy wakeup
static volatile uint32_t gGpuAbqOn       = 0u;  // T-4.1c: GMU Quantized AB (`gpu abq on|off|status`), default OFF for E3 A/B
static volatile uint32_t gGpuAcdReq      = 0u;  // T-4.1a: gpuprobe bit 0x10 requested
static volatile uint32_t gGpuAcdQmpOk    = 0u;  // AOP QMP "{class: gpu, res: acd, val: 1}" succeeded before CX GDSC
static volatile uint32_t gGpuAcdArmed    = 0u;  // HFI FEATURE_CTRL(0x0c) + HFI_H2F_MSG_ACD(7) succeeded
static volatile uint32_t gGpuAcdSetValOk = 0u;  // HFI_H2F_MSG_SET_VALUE(13, 0x70, 0x2c, 0) succeeded
static volatile uint32_t gGpuAcdAck2     = 0u;
static volatile uint32_t gGpuAcdAck3     = 0u;
static uint32_t          gAcdMsg[opd2515_power::kHfiMsgAcdWords] = {};

__attribute__((noinline))
static bool sendAopAcdQmp(bool enable) {
    const char *msg = enable ? "{class: gpu, res: acd, val: 1}" : "{class: gpu, res: acd, val: 0}";
    int rc = -1;
    for (unsigned attempt = 0; attempt < 3u; ++attempt) {
        rc = opd2515_qmp_send(msg);
        if (rc == 0) break;
        IOSleep(500);
    }
    IOLog("OPD2515-GPU: AOP QMP %s -> rc=%d\n", msg, rc);
    return rc == 0;
}

__attribute__((noinline))
static bool sendHfiAcdInit() {
    uint32_t acdLvls[17] = {};
    constexpr unsigned kCount = sizeof(kAlorGpuOpps) / sizeof(kAlorGpuOpps[0]);
    for (unsigned i = 0; i < kCount && i < 17u; ++i) acdLvls[i] = kAlorGpuOpps[i].acd;
    const uint32_t n = opd2515_power::buildAdrenoAcdTableMsg(gAcdMsg, acdLvls, kCount);
    if (n == 0u) return false;

    // Strict Gen8 order (msm_kgsl.ko gen8_hfi_send_acd_feature_ctrl 0x5bfa4, reversed vs A6xx):
    //   1) HFI_H2F_MSG_FEATURE_CTRL (id=11, feature=0x0c, enable=1, data=0)
    //   2) HFI_H2F_MSG_ACD (id=7, 69 dwords = 276 B)
    //   3) HFI_H2F_MSG_SET_VALUE (id=13, type=0x70, subtype=0x2c, data=0; non-fatal)
    uint32_t fctrl[4] = { 0u, opd2515_power::kHfiFeatureAcd, 1u, 0u };
    uint32_t m2 = 0u, m3 = 0u;
    if (!hfiSend("FEATURE_CTRL(ACD)", opd2515_power::kHfiMsgIdFeatureCtrl, fctrl, 4u, &m2, &m3)) {
        IOLog("OPD2515-GPU: HFI FEATURE_CTRL(ACD) FAILED (m2=0x%x m3=0x%x)\n", m2, m3);
        return false;
    }
    if (!hfiSend("ACD_TABLE", opd2515_power::kHfiMsgIdAcd, gAcdMsg, opd2515_power::kHfiMsgAcdWords, &m2, &m3)) {
        IOLog("OPD2515-GPU: HFI ACD_TABLE FAILED (m2=0x%x m3=0x%x)\n", m2, m3);
        return false;
    }
    __atomic_store_n(&gGpuAcdArmed, 1u, __ATOMIC_RELEASE);

    uint32_t setv[4] = { 0u, opd2515_power::kHfiAcdSetValType, opd2515_power::kHfiAcdSetValSubtype, 0u };
    m2 = 0u; m3 = 0u;
    const bool svOk = hfiSend("SET_VALUE(ACD)", opd2515_power::kHfiMsgIdSetValue, setv, 4u, &m2, &m3);
    __atomic_store_n(&gGpuAcdSetValOk, svOk ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuAcdAck2, m2, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuAcdAck3, m3, __ATOMIC_RELEASE);
    IOLog("OPD2515-GPU: HFI ACD ARMED (levels=%u mask=0x%x set_val=%u m2=0x%x m3=0x%x)\n",
          n, gAcdMsg[2], svOk ? 1u : 0u, m2, m3);
    return true;
}

static bool gpuIsUiActive(uint64_t nowAbs) {
    if (opd2515_buttons_is_screen_off()) return false;
    const uint64_t fastSwapAbs = __atomic_load_n(&opd2515_ui_fast_swap_abs, __ATOMIC_ACQUIRE);
    const uint64_t touchAbs    = __atomic_load_n(&opd2515_ui_touch_abs, __ATOMIC_ACQUIRE);
    const uint64_t hidAbs      = __atomic_load_n(&opd2515_ui_hid_abs, __ATOMIC_ACQUIRE);
    uint64_t uiNs = 0ULL;
    if (fastSwapAbs != 0ULL && nowAbs > fastSwapAbs) {
        absolutetime_to_nanoseconds(nowAbs - fastSwapAbs, &uiNs);
        if (uiNs < 50ULL * NSEC_PER_MSEC &&
            __atomic_load_n(&opd2515_ui_swap_boost, __ATOMIC_ACQUIRE) != 0u) return true;
    }
    if (touchAbs != 0ULL && nowAbs > touchAbs) {
        absolutetime_to_nanoseconds(nowAbs - touchAbs, &uiNs);
        if (uiNs < 200ULL * NSEC_PER_MSEC) return true;
    }
    if (hidAbs != 0ULL && nowAbs > hidAbs) {
        absolutetime_to_nanoseconds(nowAbs - hidAbs, &uiNs);
        if (uiNs < 200ULL * NSEC_PER_MSEC) return true;
    }
    return false;
}

static uint32_t gpuDefaultBwIdxForOpp(uint32_t opp) {
    uint32_t bwIdx = 0u;
    if (opp < gNumGpu) {
        for (unsigned i = 1u; i < gNumBw; ++i) {
            if (gBwKbps[i] == gGpuKbps[opp]) { bwIdx = i; break; }
            if (gBwKbps[i] > gGpuKbps[opp]) { bwIdx = i; break; }
        }
    }
    return bwIdx;
}

__attribute__((noinline))
bool gpuVoteOppBw(uint32_t opp, uint32_t bwIdx, uint32_t measuredAbMbps, bool quiet, bool minBw = false) {
    if (!__atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE) || !gHfi || opp < 1u || opp >= gNumGpu) return false;
    if (gHfiLock) IOLockLock(gHfiLock);
    const uint32_t effBwIdx = minBw ? 0u : ((bwIdx < gNumBw) ? bwIdx : (gNumBw > 0u ? gNumBw - 1u : 0u));
    const bool abq = (__atomic_load_n(&gGpuAbqOn, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t maxIb = (gNumBw > 1u) ? gBwKbps[gNumBw - 1u] : opd2515_power::kAdrenoGen8MaxDdrIbKbps;
    const uint32_t bwWord = opd2515_power::adrenoGmuBwVoteWord(
        effBwIdx, gBwKbps[effBwIdx], minBw, abq, maxIb, minBw ? 0u : measuredAbMbps);
    uint32_t vote[4] = { 0u, 1u, opp, bwWord };
    gHfiQuiet = quiet;
    const bool ok = hfiSend("GX_BW_PERF_VOTE", 30, vote, 4);
    gHfiQuiet = false;
    if (ok) {
        __atomic_store_n(&gCurGpuOpp, opp, __ATOMIC_RELEASE);
        __atomic_store_n(&gCurGpuMhz, gGpuMhz[opp], __ATOMIC_RELEASE);
        __atomic_store_n(&gCurGpuBwIdx, effBwIdx, __ATOMIC_RELEASE);
        __atomic_store_n(&gCurGpuBwKbps, gBwKbps[effBwIdx], __ATOMIC_RELEASE);
        __atomic_store_n(&gLastGpuVotedAb, minBw ? 0u : measuredAbMbps, __ATOMIC_RELEASE);
        __atomic_store_n(&gGpuMinbwActive, minBw ? 1u : 0u, __ATOMIC_RELEASE);
    }
    if (gHfiLock) IOLockUnlock(gHfiLock);
    return ok;
}

__attribute__((noinline))
bool gpuVoteOpp(uint32_t opp, bool quiet, bool minBw = false) {
    return gpuVoteOppBw(opp, minBw ? 0u : gpuDefaultBwIdxForOpp(opp), 0u, quiet, minBw);
}

static void gpuGbifReadCounters(uint32_t out[6]) {
    out[0] = rdG(GBIF_PERF_CNT_L0);
    out[1] = rdG(GBIF_PERF_CNT_L1);
    out[2] = rdG(GBIF_PERF_CNT_L2);
    out[3] = rdG(GBIF_PERF_CNT_L3);
    out[4] = rdG(GBIF_PWR_CNT_L0);
    out[5] = rdG(GBIF_PWR_CNT_L1);
}

static uint64_t gpuReadBusyTicks() {
    uint32_t hi = rdG(GMU_CX_GMU_POWER_COUNTER_XOCLK_0_H);
    uint32_t lo = rdG(GMU_CX_GMU_POWER_COUNTER_XOCLK_0_L);
    uint32_t hi2 = rdG(GMU_CX_GMU_POWER_COUNTER_XOCLK_0_H);
    if (hi2 != hi) lo = rdG(GMU_CX_GMU_POWER_COUNTER_XOCLK_0_L);
    return (static_cast<uint64_t>(hi2) << 32) | lo;
}

__attribute__((noinline))
void gpuDcvsEnable() {
    if (__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) != 0u) return;
    if (!gGpu || !gmuReadable() || gNumGpu <= 1u) return;
    gDcvsSaved[0] = rdG(GPU_GMU_AO_GPU_CX_BUSY_MASK);
    gDcvsSaved[1] = rdG(GMU_CX_GMU_POWER_COUNTER_SELECT_XOCLK_0);
    gDcvsSaved[2] = rdG(GMU_CX_GMU_POWER_COUNTER_ENABLE);
    // Wave 3B T1.3: CX-domain GBIF & GBIF_PWR bus counters (IFPC-safe, verified in msm_kgsl.ko)
    gGbifSaved[0] = rdG(GBIF_PERF_PWR_CNT_EN);
    gGbifSaved[1] = rdG(GBIF_PERF_CNT_SEL);
    gGbifSaved[2] = rdG(GBIF_PWR_CNT_SEL);
    const bool prevQ = gWlogQuiet;
    gWlogQuiet = true;
    W_G(GPU_GMU_AO_GPU_CX_BUSY_MASK, 0xff000000u);
    W_G(GMU_CX_GMU_POWER_COUNTER_SELECT_XOCLK_0, (gDcvsSaved[1] & ~0xffu) | 0x20u);
    W_G(GMU_CX_GMU_POWER_COUNTER_ENABLE, 1u);
    const uint32_t gbifClr = rdG(GBIF_PERF_PWR_CNT_CLR);
    W_G(GBIF_PERF_PWR_CNT_CLR, gbifClr | 0x0003000fu);
    W_G(GBIF_PERF_PWR_CNT_CLR, gbifClr & ~0x0003000fu);
    W_G(GBIF_PERF_CNT_SEL, 0x2f2e2322u); // AXI0/1 RD+WR data beats
    W_G(GBIF_PWR_CNT_SEL, (gGbifSaved[2] & ~0x0000ffffu) | 0x00000100u); // AXI0/1 RD stall/wait
    W_G(GBIF_PERF_PWR_CNT_EN, gGbifSaved[0] | 0x0003000fu);
    gWlogQuiet = prevQ;
    uint32_t cur = __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE);
    if (cur < 1u || cur >= gNumGpu) cur = gFixedGpuOpp;
    gDcvs.init(cur, gNumGpu - 1u, gFixedGpuOpp);
    gBwDcvs.init();
    gpuGbifReadCounters(gGbifLast);
    gDcvsLastBusyTicks = gpuReadBusyTicks();
    gDcvsLastAbs       = mach_absolute_time();
    gDcvsLastFence     = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
    gDcvsThermCnt      = 0u;
    gDcvsProfileGen    = opd2515_thermal_get_profile_gen();
    __atomic_store_n(&gGpuDcvsOn, 1u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("\r\n[gpu] dcvs ON: opps=1..%u (%u..%u MHz) cur=%u(%uMHz) saved=0x%x/0x%x/0x%x\r\n",
                         gNumGpu - 1u, gGpuMhz[1], gGpuMhz[gNumGpu - 1u], cur, gGpuMhz[cur],
                         gDcvsSaved[0], gDcvsSaved[1], gDcvsSaved[2]);
}

__attribute__((noinline))
void gpuDcvsDisable(const char *why) {
    if (__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) == 0u) return;
    __atomic_store_n(&gGpuDcvsOn, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuBusyPct, 0u, __ATOMIC_RELEASE);
    if (gGpu && gmuReadable()) {
        const bool prevQ = gWlogQuiet;
        gWlogQuiet = true;
        W_G(GBIF_PERF_PWR_CNT_EN, gGbifSaved[0]);
        W_G(GBIF_PERF_CNT_SEL, gGbifSaved[1]);
        W_G(GBIF_PWR_CNT_SEL, gGbifSaved[2]);
        W_G(GMU_CX_GMU_POWER_COUNTER_ENABLE, gDcvsSaved[2]);
        W_G(GMU_CX_GMU_POWER_COUNTER_SELECT_XOCLK_0, gDcvsSaved[1]);
        W_G(GPU_GMU_AO_GPU_CX_BUSY_MASK, gDcvsSaved[0]);
        gWlogQuiet = prevQ;
    }
    const bool ok = gpuVoteOpp(gFixedGpuOpp, true);
    sm8845_usbcon_printf("\r\n[gpu] dcvs OFF (%s): restored opp=%u(%uMHz) ok=%u changes=%u\r\n",
                         why ? why : "cmd", gFixedGpuOpp, gGpuMhz[gFixedGpuOpp], ok ? 1u : 0u, gDcvs.changes);
}

__attribute__((noinline))
void gpuDcvsTick() {
    if (!gGpu || !gmuReadable()) return;
    const uint64_t nowAbs  = mach_absolute_time();
    const uint64_t busyNow = gpuReadBusyTicks();
    uint64_t spanNs = 0ULL;
    if (nowAbs > gDcvsLastAbs) absolutetime_to_nanoseconds(nowAbs - gDcvsLastAbs, &spanNs);
    const uint64_t deltaTicks = (busyNow >= gDcvsLastBusyTicks) ? (busyNow - gDcvsLastBusyTicks) : 0ULL;
    const uint64_t busyNs = (deltaTicks * 625ULL) / 12ULL; // 19.2 MHz XO clock = 52.083 ns/tick
    gDcvsLastBusyTicks = busyNow;
    gDcvsLastAbs       = nowAbs;
    if (spanNs == 0ULL) return;

    const uint32_t curFence = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
    const bool fenceMoved = (curFence != gDcvsLastFence);
    gDcvsLastFence = curFence;

    uint64_t nowNs = 0ULL;
    absolutetime_to_nanoseconds(nowAbs, &nowNs);
    const bool uiActive = gpuIsUiActive(nowAbs);

    const uint32_t profGen = opd2515_thermal_get_profile_gen();
    uint8_t press = 0u;
    int32_t passiveDeci = 1050, coolDeci = 1000;
    const uint32_t *capTable = nullptr;
    opd2515_thermal_get_gpu_policy(&press, &passiveDeci, &coolDeci, &capTable);
    const bool profSwitched = opd2515_power::gpuDcvsSyncProfileGen(gDcvs, gDcvsProfileGen, profGen);

    const bool checkTherm = profSwitched || (++gDcvsThermCnt >= 6u);
    if (checkTherm) gDcvsThermCnt = 0u;
    const int32_t gpuDeci = checkTherm ? opd2515_thermal_get_gpu_deci() : opd2515_power::kTsensInvalidDeciC;

    const uint32_t prevOpp = gDcvs.curOpp;
    const uint32_t prevBwIdx = __atomic_load_n(&gCurGpuBwIdx, __ATOMIC_ACQUIRE);
    const bool prevMinBw = (__atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) != 0u);

    // Wave 3B T1.3: CX-domain GBIF beat/stall sampling (always collected RO; voting gated by gGpuBwDcvsOn)
    uint32_t gbifNow[6] = {};
    gpuGbifReadCounters(gbifNow);
    const uint64_t ramBeats =
        static_cast<uint64_t>(gbifNow[0] - gGbifLast[0]) +
        static_cast<uint64_t>(gbifNow[1] - gGbifLast[1]) +
        static_cast<uint64_t>(gbifNow[2] - gGbifLast[2]) +
        static_cast<uint64_t>(gbifNow[3] - gGbifLast[3]);
    const uint64_t ramWait =
        static_cast<uint64_t>(gbifNow[4] - gGbifLast[4]) +
        static_cast<uint64_t>(gbifNow[5] - gGbifLast[5]);
    for (unsigned i = 0u; i < 6u; ++i) gGbifLast[i] = gbifNow[i];

    const uint32_t bwMbps  = opd2515_power::adrenoGbifBwMbps(ramBeats, spanNs);
    const uint32_t curAb   = opd2515_power::adrenoGbifCurAbMbps(ramBeats, spanNs);
    const uint32_t waitPct = (ramBeats > 0ULL)
        ? static_cast<uint32_t>((ramWait * 100ULL) / ramBeats)
        : 0u;
    const uint32_t preBusyPct = static_cast<uint32_t>(
        ((busyNs > spanNs ? spanNs : busyNs) * 100ULL) / spanNs);
    const bool bwDcvsOn = (__atomic_load_n(&gGpuBwDcvsOn, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t bwFloor = __atomic_load_n(&gGpuBwGxFloorOpp, __ATOMIC_ACQUIRE);
    const uint32_t maxBwIdx = (gNumBw > 0u) ? (gNumBw - 1u) : 0u;

    uint32_t bwGxCapOpp = gDcvs.maxOpp, bwIdx = gpuDefaultBwIdxForOpp(prevOpp), bwAbMbps = 0u;
    opd2515_power::gpuBwDcvsStep(
        gBwDcvs, gpuDefaultBwIdxForOpp(prevOpp), maxBwIdx, gDcvs.maxOpp,
        preBusyPct, bwMbps, waitPct, curAb, uiActive, false, bwDcvsOn, bwFloor,
        bwGxCapOpp, bwIdx, bwAbMbps);

    const uint32_t utilPct = uiActive ? 50u : __atomic_load_n(&gGpuIdleUtilPct, __ATOMIC_ACQUIRE);
    const uint32_t nextOpp = opd2515_power::gpuDcvsStep(
        gGpuMhz, gDcvs, busyNs, spanNs, fenceMoved, uiActive, gpuDeci, checkTherm, press,
        nowNs / 1000000ULL, utilPct, passiveDeci, coolDeci, capTable, bwGxCapOpp);
    __atomic_store_n(&gGpuBusyPct, gDcvs.lastBusyPct, __ATOMIC_RELEASE);

    const bool wantMinBw = (nextOpp == prevOpp) &&
        (__atomic_load_n(&gGpuMinbwWant, __ATOMIC_ACQUIRE) != 0u) &&
        gDcvs.idleMs >= 80ULL && !fenceMoved && !uiActive;
    const bool leaveMinBw = prevMinBw && (nextOpp != prevOpp || fenceMoved || uiActive || !wantMinBw);
    const bool effMinBw = wantMinBw ? true : (prevMinBw && !leaveMinBw);

    const uint32_t nextBaseBw = gpuDefaultBwIdxForOpp(nextOpp);
    const bool abqOn = (__atomic_load_n(&gGpuAbqOn, __ATOMIC_ACQUIRE) != 0u);
    uint32_t effBwIdx = bwDcvsOn ? ((bwIdx >= nextBaseBw) ? bwIdx : nextBaseBw) : nextBaseBw;
    uint32_t effAb    = (bwDcvsOn && abqOn) ? bwAbMbps : 0u;
    if (effMinBw) {
        effBwIdx = 0u;
        effAb    = 0u;
    }

    const uint32_t lastAb = __atomic_load_n(&gLastGpuVotedAb, __ATOMIC_ACQUIRE);
    const uint32_t abDiff = (effAb >= lastAb) ? (effAb - lastAb) : (lastAb - effAb);
    const bool bwChanged = bwDcvsOn && !effMinBw && ((effBwIdx != prevBwIdx) || (abqOn && abDiff >= 2000u));

    if (nextOpp != prevOpp || (effMinBw != prevMinBw) || bwChanged) {
        if (!gpuVoteOppBw(nextOpp, effBwIdx, effAb, true, effMinBw) && nextOpp != prevOpp) {
            __atomic_store_n(&gGpuDcvsWant, 0u, __ATOMIC_RELEASE);
            gpuDcvsDisable("HFI vote failed");
        }
    }
}

__attribute__((noinline))
bool gmuUp(uint32_t speed) {
    if (!hfiInit()) return false;

    // 1. TrustZone gpu_init_regs (ALWAYS_EN | TSENSE_EN)
    uint64_t answer = ~0ULL;
    const int32_t r = scmCall((1ULL << 30) | (2ULL << 24) | (0x28ULL << 8) | 1ULL,
                              1ULL, (1ULL << 0) | (1ULL << 3), 0, 0, 0, &answer);
    IOLog("OPD2515-GPU: TZ gpu_init_regs ret=%d ans=0x%llx sw_fuse=0x%x\n",
          r, (unsigned long long)answer, rdCxm(CX_MISC_SW_FUSE_VALUE));
    if (r != 0) return false;

    // 2. Read real slice mask & construct Adreno 829 chip_id
    const uint32_t slices = rdCxm(CX_MISC_SLICE_ENABLE_FINAL) & 7u;
    const uint32_t nSlices = static_cast<uint32_t>(__builtin_popcount(slices));
    gChipId = kDtChipId | (nSlices << 4);
    IOLog("OPD2515-GPU: CHIP ID 0x%08x (DT=0x%08x slice_mask=0x%x -> %u slices, expect 0x44030a20/2)\n",
          gChipId, kDtChipId, slices, nSlices);

    W_G(GMU_AO_HOST_INTERRUPT_CLR, 0xffffffffu);
    W_G(GMU_AO_HOST_INTERRUPT_MASK, 0xffffffffu);
    IOLog("OPD2515-GPU: GMU boot mode: TCM_RET_CNTL=0x%x\n", rdCxm(CX_MISC_TCM_RET_CNTL));

    // 3. Wake RSCC if asleep
    W_G(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1);
    W_G(GPU_GMU_CX_GMU_CX_FAL_INTF, 1);
    if (rdRscc(GPU_RSCC_RSC_STATUS0_DRV0) & kRsccAsleepA8xx) {
        IOLog("OPD2515-GPU: RSCC asleep (0x%x); waking\n", rdRscc(GPU_RSCC_RSC_STATUS0_DRV0));
        W_G(GMU_RSCC_CONTROL_REQ, 1u << 1);
        if (!waitBits(gGpu + 4UL * GMU_RSCC_CONTROL_ACK, 1u << 1, 1u << 1, 10000) ||
            !waitBits(gGpu + kRsccOff + 4UL * RSCC_SEQ_BUSY_DRV0, ~0u, 0u, 10000)) {
            IOLog("OPD2515-GPU: RSCC wake timeout (ack=0x%x busy=0x%x)\n",
                  rdG(GMU_RSCC_CONTROL_ACK), rdRscc(RSCC_SEQ_BUSY_DRV0));
            W_G(GMU_RSCC_CONTROL_REQ, 0);
            return false;
        }
        W_G(GMU_RSCC_CONTROL_REQ, 0);
    }

    // 4. Load gen80900_gmu.bin into ITCM/DTCM (with readback verify) + ICACHE/DUMMY RAM
    W_G(GMU_CM3_SYSRESET, 1);
    uint32_t tcmWords = 0, wrong = 0, inMem = 0, unmatched = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (uint64_t at = 0; at + sizeof(FwBlock) <= opd2515_gmu_fw_size;) {
            FwBlock b = {};
            memcpy(&b, opd2515_gmu_fw_image + at, sizeof(b));
            const uint8_t *d = opd2515_gmu_fw_image + at + sizeof(b);
            at += sizeof(b) + b.size;
            if (b.size < 4 || b.type != kFwBlockTypeData) continue;

            if (b.addr - kItcmBase < kTcmSize || b.addr - kDtcmBase < kTcmSize) {
                const uint32_t reg = (b.addr < kDtcmBase)
                    ? (GMU_CM3_ITCM_START + (b.addr - kItcmBase) / 4u)
                    : (GMU_CM3_DTCM_START + (b.addr - kDtcmBase) / 4u);
                for (uint32_t o = 0; o + 4 <= b.size; o += 4) {
                    uint32_t w = 0;
                    memcpy(&w, d + o, 4);
                    if (pass == 0) {
                        wr32(gGpu + 4UL * (reg + o / 4u), w);
                        ++tcmWords;
                    } else if (rdG(reg + o / 4u) != w) {
                        ++wrong;
                    }
                }
                continue;
            }
            if (pass == 1) continue;
            if (b.addr >= kIcacheIova && b.addr + b.size <= kIcacheIova + kIcacheSize) {
                memcpy(reinterpret_cast<void *>(gIcache.va + (b.addr - kIcacheIova)), d, b.size);
                inMem += b.size;
            } else if (b.addr >= kDummyIova && b.addr + b.size <= kDummyIova + kDummySize) {
                memcpy(reinterpret_cast<void *>(gDummy.va + (b.addr - kDummyIova)), d, b.size);
                inMem += b.size;
            } else {
                ++unmatched;
                IOLog("OPD2515-GPU: unmatched FW block 0x%x (%u B)\n", b.addr, b.size);
            }
        }
    }
    gWriteCount += tcmWords;
    toMemory(gIcache.va, gIcache.size);
    toMemory(gDummy.va, gDummy.size);
    toMemory(gGmuDebug.va, gGmuDebug.size);
    toMemory(gGmuLog.va, gGmuLog.size);
    IOLog("OPD2515-GPU: FW loaded: %u TCM words (%u mismatch), %u B mem, %u unmatched, GMU_CORE_FW_VERSION=0x%08x\n",
          tcmWords, wrong, inMem, unmatched, rdG(GMU_CORE_FW_VERSION));
    if (wrong != 0) return false;

    // 5. Configure GMU & GBIF registers (verified from OPD2515 msm_kgsl.ko gen8_gmu_register_config)
    W_G(GMU_CM3_FW_INIT_RESULT, 0);
    W_G(GMU_CM3_BOOT_CONFIG, 2);
    W_G(GMU_HFI_QTBL_ADDR, kHfiIova);
    W_G(GMU_HFI_QTBL_INFO, 1);
    W_G(GMU_AHB_FENCE_RANGE_0, (1u << 31) | (0x32u << 18) | 0x8c0u);
    W_G(GMU_CM3_CFG, 0x4052u);
    W_G(GMU_GENERAL_10, kGmuChipId);  // 0x08090000 for Adreno 829!
    W_G(GMU_GENERAL_8, (kLogIova & 0xfffff000u) | (kLogSize / 4096u - 1u));
    for (unsigned i = 0; i < 4; ++i) {
        wlog(gGpu + 4UL * (GBIF_QSB_SIDE0 + i), kGpuPhys + 4UL * (GBIF_QSB_SIDE0 + i), "GBIF_QSB_SIDE", 0x00071e20u);
    }
    W_G(GBIF_CX_CONFIG, 0x20023000u);
    W_G(GBIF_CX_CONFIG, 0x20023000u);
    W_G(GMU_MRC_GBIF_QOS_CTRL, 0x33u);
    W_G(GMU_SYS_BUS_CONFIG, 1);
    W_G(GMU_ICACHE_CONFIG, 1);
    W_G(GMU_DCACHE_CONFIG, 1);

    // 6. Release CM3 from reset & wait for firmware init
    const uint32_t initMask = (rdG(GMU_CORE_FW_VERSION) <= 0x20010004u) ? 0xffffffffu : 0x1ffu;
    const uint32_t initWant = (rdG(GMU_CORE_FW_VERSION) <= 0x20010004u) ? 0xbabefaceu : 0x100u;
    W_G(GMU_GMU2HOST_INTR_MASK, 0xffffffffu);
    W_G(GMU_CM3_SYSRESET, 1);
    W_G(GMU_GENERAL_9, 0);
    gGmuStarted = true;
    W_G(GMU_CM3_SYSRESET, 0);

    uint32_t result = 0;
    for (int i = 0; i < 1000 && (result & initMask) != initWant; ++i) {
        if (i < 20) IODelay(100);
        else IOSleep(1);
        result = rdG(GMU_CM3_FW_INIT_RESULT);
    }
    if ((result & initMask) != initWant) {
        IOLog("OPD2515-GPU: CM3 FW init FAILED (result=0x%x expect mask=0x%x val=0x%x)\n", result, initMask, initWant);
        sm8845_usbcon_printf("\r\n[gpu] CM3 FW init FAILED (res=0x%x)\r\n", result);
        gmuLogTail();
        return false;
    }
    IOLog("OPD2515-GPU: CM3 FIRMWARE RUNNING! (init_result=0x%x)\n", result);
    if (smmuFaulted("GMU start")) return false;

    // 7. Start HFI
    W_G(GMU_HFI_CTRL_INIT, 1);
    if (!waitBits(gGpu + 4UL * GMU_HFI_CTRL_STATUS, 1u, 1u, 100000)) {
        IOLog("OPD2515-GPU: HFI init timeout (status=0x%x)\n", rdG(GMU_HFI_CTRL_STATUS));
        gmuLogTail();
        return false;
    }
    IOLog("OPD2515-GPU: HFI QUEUES UP! (status=0x%x)\n", rdG(GMU_HFI_CTRL_STATUS));
    W_G(GMU_GMU2HOST_INTR_CLR, 0xffffffffu);
    W_G(GMU_GMU2HOST_INTR_MASK, ~(1u << 23));

    // 8. Send perf table, bw table, optional ACD (MUST precede IFPC!), optional IFPC FEATURE_CTRL, core fw start, start
    uint32_t empty[2] = {0, 0};
    if (!hfiSend("perf_table", 15, gPerfMsg, gPerfWords) ||
        !hfiSend("bw_table", 3, gBwMsg, kBwWords)) {
        return false;
    }
    if (__atomic_load_n(&gGpuAcdReq, __ATOMIC_ACQUIRE) != 0u &&
        __atomic_load_n(&gGpuAcdQmpOk, __ATOMIC_ACQUIRE) != 0u) {
        (void)sendHfiAcdInit();
    }
    {
        uint32_t feature[4] = { 0u, 9u, 1u, 0x1680u }; // HFI_FEATURE_IFPC=9, enable=1, hysteresis=0x1680
        gIfpcArmed = hfiSend("FEATURE_CTRL(IFPC)", 11, feature, 4);
        IOLog("OPD2515-GPU: HFI FEATURE_CTRL(IFPC) %s (runtime default OFF until `gpu ifpc on`)\n",
              gIfpcArmed ? "ARMED" : "REFUSED");
    }
    if (!hfiSend("core_fw_start", 14, empty, 2) ||
        !hfiSend("start", 10, empty, 1)) {
        return false;
    }

    uint32_t bwIdx = 0u;
    for (unsigned i = 1; i < gNumBw; ++i) {
        if (gBwKbps[i] == gGpuKbps[speed]) bwIdx = i;
    }
    const bool abq = (__atomic_load_n(&gGpuAbqOn, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t maxIb = (gNumBw > 1u) ? gBwKbps[gNumBw - 1u] : opd2515_power::kAdrenoGen8MaxDdrIbKbps;
    uint32_t vote[4] = {0, 1, speed, opd2515_power::adrenoGmuBwVoteWord(bwIdx, gBwKbps[bwIdx], false, abq, maxIb)};
    IOLog("OPD2515-GPU: voting perf=%u (%u MHz) bus=%u (%u kB/s) bwWord=0x%08x\n",
          speed, gGpuMhz[speed], bwIdx, gBwKbps[bwIdx], vote[3]);
    if (!hfiSend("GX_BW_PERF_VOTE", 30, vote, 4)) return false;
    __atomic_store_n(&gCurGpuOpp, speed, __ATOMIC_RELEASE);
    __atomic_store_n(&gCurGpuMhz, gGpuMhz[speed], __ATOMIC_RELEASE);
    __atomic_store_n(&gCurGpuBwIdx, bwIdx, __ATOMIC_RELEASE);
    __atomic_store_n(&gCurGpuBwKbps, gBwKbps[bwIdx], __ATOMIC_RELEASE);

    // 9. OOB GPU SET -> power on GX and read real 3D core registers!
    IOLog("OPD2515-GPU: OOB_GPU_SET requesting GX power...\n");
    gOobSet = true;
    W_G(GMU_HOST2GMU_INTR_SET, kOobGpuSet);
    uint32_t granted = 0;
    for (int i = 0; i < 1000 && !(granted & kOobGpuAck); ++i) {
        IOSleep(1);
        granted = rdG(GMU_GMU2HOST_INTR_INFO);
    }
    W_G(GMU_GMU2HOST_INTR_CLR, kOobGpuAck);
    (void)waitBits(gGpu + 4UL * GMU_PWR_CLK_STATUS, 3u, 0u, 100000);
    IOLog("OPD2515-GPU: OOB_GPU ack g2h=0x%x pwr_clk=0x%x cxm_gfx=0x%x gx_gdscr=0x%x rpmh=0x%x\n",
          granted, rdG(GMU_PWR_CLK_STATUS), rdCxm(CX_MISC_GFX_PWR_CLK_STATUS),
          rd32(gGpu + kGxGdscrOff), rdG(GPU_GMU_CX_GMU_RPMH_POWER_STATE));
    if (!(granted & kOobGpuAck)) {
        IOLog("OPD2515-GPU: OOB_GPU_SET timeout!\n");
        gmuLogTail();
        return false;
    }
    if (rdG(GMU_PWR_CLK_STATUS) & 3u) {
        IOLog("OPD2515-GPU: GX still reads off after OOB ack (pwr_clk=0x%x); skipping 3D core reads\n",
              rdG(GMU_PWR_CLK_STATUS));
    } else {
        IOLog("OPD2515-GPU: >>> 3D CORE POWERED ON <<< rbbm_st=0x%x st1=0x%x int0=0x%x sqe_cntl=0x%x rb_base=0x%x slices=0x%x chip_id=0x%08x\n",
              rdG(RBBM_STATUS), rdG(RBBM_STATUS1), rdG(RBBM_INT_0_STATUS),
              rdG(CP_SQE_CNTL), rdG(CP_RB_BASE), rdCxm(CX_MISC_SLICE_ENABLE_FINAL), gChipId);
    }

    W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
    gOobSet = false;
    return !smmuFaulted("OOB GPU");
}

void rpmhStop() {
    W_G(GMU_RSCC_CONTROL_REQ, 1);
    if (!waitBits(gGpu + kRsccOff + 4UL * GPU_RSCC_RSC_STATUS0_DRV0, kRsccAsleepA8xx, kRsccAsleepA8xx, 10000)) {
        IOLog("OPD2515-GPU: RSCC sleep timeout (status0=0x%x)\n", rdRscc(GPU_RSCC_RSC_STATUS0_DRV0));
    }
    W_G(GMU_RSCC_CONTROL_REQ, 0);
}

void gmuForceOff() {
    IOLog("OPD2515-GPU: shutdown (force_off)\n");
    if (gOobSet) {
        W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
        gOobSet = false;
    }
    W_G(GMU_GMU_PWR_COL_KEEPALIVE, 0);
    hfiStop();
    W_G(GMU_AO_HOST_INTERRUPT_MASK, 0xffffffffu);
    W_G(GMU_GMU2HOST_INTR_MASK, 0xffffffffu);
    W_G(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1);
    W_G(GMU_AHB_FENCE_STATUS_CLR, 7);
    W_G(GMU_AO_AHB_FENCE_CTRL, 0);
    settle();
    W_G(GMU_CM3_SYSRESET, 1);
    if (gGmuStarted) rpmhStop();
    gGmuStarted = false;
}

bool gmuShutdownClean() {
    uint32_t prep[3] = {0, 0, 0};
    IOLog("OPD2515-GPU: shutdown (clean PREPARE_SLUMBER)\n");
    if (!waitBits(gGpu + 4UL * GPU_GMU_AO_GPU_CX_BUSY_STATUS, kCxBusyGpu, 0u, 100000)) {
        IOLog("OPD2515-GPU: GMU did not go idle (busy=0x%x); falling back to force_off\n",
              rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS));
        gmuForceOff();
        return false;
    }
    W_G(GMU_CX_GMU_POWER_COUNTER_ENABLE, 0);
    if (!hfiSend("PREPARE_SLUMBER", 33, prep, 3)) {
        W_G(GMU_AO_AHB_FENCE_CTRL, 0);
        W_G(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1);
        gmuForceOff();
        return false;
    }
    W_G(GMU_AO_AHB_FENCE_CTRL, 0);
    W_G(GPU_GMU_CX_GMU_CX_FALNEXT_INTF, 1);
    if (!waitBits(gGpu + 4UL * GPU_GMU_AO_GPU_CX_BUSY_STATUS, kCxBusyCxGxCpu, 0u, 100000)) {
        IOLog("OPD2515-GPU: slumber busy wait note: busy=0x%x busy2=0x%x\n",
              rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS), rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS2));
    }
    hfiStop();
    W_G(GMU_AO_HOST_INTERRUPT_MASK, 0xffffffffu);
    W_G(GMU_GMU2HOST_INTR_MASK, 0xffffffffu);
    W_G(GMU_CM3_SYSRESET, 1);
    rpmhStop();
    gGmuStarted = false;
    return true;
}

void gxCheck() {
    const uint32_t st = rdG(GMU_PWR_CLK_STATUS);
    if ((st & 3u) == 3u) {
        IOLog("OPD2515-GPU: GX is cleanly OFF (pwr_clk=0x%x gx_gdscr=0x%x)\n", st, rd32(gGpu + kGxGdscrOff));
        return;
    }
    IOLog("OPD2515-GPU: GX stuck on (pwr_clk=0x%x); collapsing gxclkctl GDSC\n", st);
    wlog(gGpu + kGxGdscrOff, kGpuPhys + kGxGdscrOff, "GX_GDSCR", rd32(gGpu + kGxGdscrOff) | kGdscSwCollapse);
    (void)waitBits(gGpu + kGxGdscrOff + 4, kGdscDownComplete, kGdscDownComplete, 2000);
}

// ---- Stage 4.3: 3D Core Bring-up (SQE + ZAP + CP Protect + HWCG + SPI 300 IRQ + Fence/IB + Per-Process SMMU) ----
constexpr uint32_t kPipeNone              = 0u;
constexpr uint32_t kPipeBr                = 1u;
constexpr uint32_t kPipeBv                = 2u;
constexpr uint32_t kPipeLpac              = 3u;
constexpr uint32_t kPipeDdeBv             = 7u;

constexpr uint32_t kCpNop                 = 0x10u;
constexpr uint32_t kCpWaitMemWrites       = 0x12u;
constexpr uint32_t kCpWaitTimestamp       = 0x14u;
constexpr uint32_t kCpThreadControl       = 0x17u;
constexpr uint32_t kCpWaitForIdle         = 0x26u;
constexpr uint32_t kCpMemWrite            = 0x3du;
constexpr uint32_t kCpIndirectBuffer      = 0x3fu;
constexpr uint32_t kCpEventWrite7         = 0x46u;
constexpr uint32_t kCpMeInit              = 0x48u;
constexpr uint32_t kCpSmmuTableUpdate     = 0x53u;
constexpr uint32_t kCpSetMarker           = 0x65u;
constexpr uint32_t kCpSetSecureMode       = 0x66u;
constexpr uint32_t kCpMemcpy              = 0x75u;

constexpr uint32_t kEvCcuInvalidateDepth  = 0x18u;
constexpr uint32_t kEvCcuInvalidateColor  = 0x19u;
constexpr uint32_t kEvCacheClean          = 0x31u;
constexpr uint32_t kEv7WriteEnabled       = 1u << 27;
constexpr uint32_t kEv7Irq                = 1u << 31;
constexpr uint32_t kThreadSync            = 1u << 31;
constexpr uint32_t kThreadBr              = 1u;
constexpr uint32_t kThreadBv              = 2u;
constexpr uint32_t kThreadBoth            = 3u;

constexpr uint64_t kUcheTrapBase          = 0x1fffffffff000ULL;
constexpr uint64_t kGmemRangeMin          = 0x0000004000000ULL;     // 64 MiB
// Adreno 829 (gen80900) GMEM = 2432 KiB (0x260000): (2432 KiB / 4 KiB) << 16 = 0x02600000
constexpr uint32_t kGmemProtectA829       = (2432u * 1024u / 4096u) << 16;
constexpr uint64_t kZapPhys               = 0x9959a000ULL;          // live.dts gpu_microcode_region
constexpr uint32_t kZapSize               = 0x2000u;
constexpr uint32_t kZapMetaMax            = 64u * 1024u;
constexpr uint32_t kPasGpu                = 13u;
constexpr uint32_t kGbifClientHalt        = 1u << 0;
constexpr uint32_t kGbifArbHalt           = 1u << 1;

constexpr uint32_t kGpuIntId              = 32u + 300u;             // GIC SPI 0x12c (300) = INTID 332
constexpr uint32_t kIntRbDoneTs           = 1u << 17;
constexpr uint32_t kIntCacheFlushTs       = 1u << 20;

constexpr uint32_t kFenceOff              = 0x100u;
constexpr uint32_t kBvFenceOff            = 0x108u;
constexpr uint32_t kTest1Off              = 0x1000u;
constexpr uint32_t kTest2Off              = 0x1010u;
constexpr uint32_t kTest1Val              = 0x0829f001u;
constexpr uint32_t kTest2Val              = 0x08291b02u;

// Exact 51-entry gen8_9_0_nonctxt_regs extracted from OPD2515 ColorOS msm_kgsl.ko (.rodata+0x16bf0).
// Note key Adreno 829 differences vs Adreno 840: 0x8e01=0x20, 0x8e09=0x02600000 (2432 KiB GMEM), 0xae09=0x00c21800.
struct NonCtxtReg { uint32_t reg, val, pipes; };
constexpr NonCtxtReg kGen890NonCtxt[] = {
    {0x00000008u, 0x22122212u, 0x1u},
    {0x00000010u, 0x00000030u, 0x1u},
    {0x00000011u, 0x00000030u, 0x1u},
    {0x00008e01u, 0x00000020u, 0x6u},
    {0x0000002fu, 0x0fffffffu, 0x1u},
    {0x0000007du, 0x70809060u, 0x1u},
    {0x0000007eu, 0x30000000u, 0x1u},
    {0x0000009du, 0x00000040u, 0x1u},
    {0x0000ae03u, 0x04000000u, 0x1u},
    {0x0000ae05u, 0x00000008u, 0x1u},
    {0x0000ae09u, 0x00c21800u, 0x1u},
    {0x00000440u, 0x00000001u, 0x1u},
    {0x00000500u, 0x00000001u, 0x1u},
    {0x000005ecu, 0x00000001u, 0x1u},
    {0x00000814u, 0x00000101u, 0x1u},
    {0x00000e01u, 0x80080000u, 0x1u},
    {0x00000e10u, 0x00000020u, 0x1u},
    {0x00000e12u, 0x010240e0u, 0x1u},
    {0x00000f01u, 0x00001000u, 0x1u},
    {0x00000f02u, 0x00000800u, 0x1u},
    {0x00008600u, 0x00200000u, 0x6u},
    {0x00008702u, 0x00000800u, 0x6u},
    {0x00008e07u, 0x00000068u, 0x2u},
    {0x00008e06u, 0x00002200u, 0x2u},
    {0x00008e04u, 0x00020000u, 0x6u},
    {0x00008e09u, 0x02600000u, 0x2u},
    {0x00008f01u, 0x00000007u, 0x2u},
    {0x00008f02u, 0x00004000u, 0x2u},
    {0x00009741u, 0x00000001u, 0x6u},
    {0x00009e0au, 0x00000001u, 0x6u},
    {0x00009e0du, 0x10010000u, 0x6u},
    {0x00009e22u, 0x00500000u, 0x6u},
    {0x00009e23u, 0x00500050u, 0x6u},
    {0x00009e50u, 0x00000003u, 0x6u},
    {0x00009e64u, 0x00000002u, 0x6u},
    {0x00009f20u, 0x00000200u, 0x6u},
    {0x0000a600u, 0x00008000u, 0x6u},
    {0x0000a639u, 0x00500050u, 0x6u},
    {0x0000a63au, 0x00600060u, 0x6u},
    {0x0000a63bu, 0x00200020u, 0x6u},
    {0x0000a63cu, 0x00000020u, 0x6u},
    {0x0000ae0au, 0x00300000u, 0x1u},
    {0x0000ae0fu, 0x0000003fu, 0x1u},
    {0x0000ae6cu, 0x00004000u, 0x1u},
    {0x0000ae73u, 0x00020000u, 0x1u},
    {0x0000ae74u, 0x01000000u, 0x1u},
    {0x0000ae6bu, 0x00000080u, 0x1u},
    {0x0000ae6du, 0x0001ff00u, 0x1u},
    {0x0000b600u, 0x10100000u, 0x1u},
    {0x0000b602u, 0x04000720u, 0x1u},
    {0x0000ae76u, 0x00000080u, 0x1u},
};

// Exact 54-entry gen8_2_0_protected_regs shared by adreno_gpu_core_gen8_9_0 in OPD2515 msm_kgsl.ko.
struct ProtectReg { uint32_t reg, val; };
constexpr ProtectReg kGen890Protect[] = {
    {0x0850u, 0x0e6c0008u}, {0x0851u, 0x022c03b4u}, {0x0852u, 0x807c0440u}, {0x0853u, 0x017c0580u},
    {0x0854u, 0x847c05e0u}, {0x0855u, 0x0014074au}, {0x0856u, 0x006c0759u}, {0x0857u, 0x80280775u},
    {0x0858u, 0x00000789u}, {0x0859u, 0x004c078cu}, {0x085au, 0x80a40800u}, {0x085bu, 0x82bc0837u},
    {0x085cu, 0x032408e7u}, {0x085du, 0x830c08ecu}, {0x085eu, 0x894009b1u}, {0x085fu, 0x80200c07u},
    {0x0860u, 0x00040ce0u}, {0x0861u, 0x00000df0u}, {0x0862u, 0x80000df1u}, {0x0863u, 0x80000e01u},
    {0x0864u, 0xfffc0e03u}, {0x0865u, 0x83143c00u}, {0x0866u, 0x00e43cc6u}, {0x0867u, 0xfffc3d00u},
    {0x0868u, 0x87fc8600u}, {0x0869u, 0x83fc8e00u}, {0x086au, 0x00008f00u}, {0x086bu, 0x86f88f01u},
    {0x086cu, 0x87fc9600u}, {0x086du, 0x0b94981au}, {0x086eu, 0x87fc9e00u}, {0x086fu, 0x87fca600u},
    {0x0870u, 0x8000a82eu}, {0x0871u, 0x8000ae00u}, {0x0872u, 0x8010ae02u}, {0x0873u, 0x8018ae08u},
    {0x0874u, 0x82fcae10u}, {0x0875u, 0x00bcaed0u}, {0x0876u, 0x89fcaf00u}, {0x0877u, 0xfffcb600u},
    {0x0878u, 0xfffcdc00u}, {0x0879u, 0x7ffcfc00u}, {0x087au, 0x80fd8400u}, {0x087bu, 0x04fd8440u},
    {0x087cu, 0xfffd8580u}, {0x087du, 0xfffdb400u}, {0x087eu, 0x91ddf400u}, {0x087fu, 0x141df878u},
    {0x0880u, 0x8ca5f930u}, {0x0881u, 0xfffdfd80u}, {0x0882u, 0x81fe7800u}, {0x0883u, 0x0e167880u},
    {0x0884u, 0x80267882u}, {0x088fu, 0x80027c06u},
};

constexpr uint32_t kBicubicWeights[20] = {
    0u, 0x3fe05ff4u, 0x3fa0ebeeu, 0x3f5193edu, 0x3f0243f0u,
    0u, 0x3fd093e8u, 0x3f4133dcu, 0x3ea1dfdbu, 0x3e0283e0u,
    0x0000ac2bu, 0x0000f01du, 0x00114412u, 0x0021980au, 0x0051ec05u,
    0x0000380eu, 0x3ff09001u, 0x3fc10bfau, 0x3f9193f7u, 0x3f7227f7u,
};

bool gCoreOob = false, gCoreSqeOn = false, gZapLoaded = false;
uint32_t gRingAt = 0;
int gCoreCb = -1, gCoreSmr[2] = {-1, -1};
uint32_t gCoreOldCbar = 0, gCoreOldCba2r = 0, gCoreOldActlr = 0;
volatile uint32_t *gFenceView = nullptr;
volatile uint32_t *gRingView = nullptr;

// ---- Stage 4.4 Persistent GPU Service State ----
// macOS desktop idles at ~18 AGXDeviceUserClient spaces; AppStore/Safari/Settings easily
// push past 32. SMMU CB0 has 16-bit ASIDs (2..129), so 128 spaces eliminates busy aborts.
constexpr uint32_t kMaxSpaces    = 128u;
constexpr uint32_t kSpaceKernel  = 0xffffffffu;
constexpr uint32_t kL3Slots      = 2048u;  // 4 GiB window / 2 MiB per L3 table

struct SharedStatLine {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    uint32_t flags;
    uint32_t submitted;
    uint32_t global_retired;
    uint32_t ring_retired[2];
    uint32_t fault_epoch;
    uint32_t suspends;
    uint32_t recovery_epoch;
    uint32_t reserved[5];
};
static_assert(sizeof(SharedStatLine) == 64, "NativeAdrenoSharedStatus parity");

struct GpuSpace {
    bool used;
    uint32_t asid;
    IOBufferMemoryDescriptor *l1l2Desc;   // 5 contiguous pages: L1 + 4x L2 (4..8 GiB)
    uint64_t *l1;
    uint64_t *l2[4];
    uint64_t l1Pa;
    uint64_t l2Pa[4];
    IOBufferMemoryDescriptor *l3Descs[kL3Slots];
    uint64_t *l3Va[kL3Slots];
    uint64_t l3Pa[kL3Slots];
};

IOLock *gSubmitLock = nullptr;
IOLock *gSpaceLock = nullptr;
GpuSpace *gSpaces = nullptr;
volatile bool gApertureOk = false;
uint32_t gCurSpace = kSpaceKernel;
volatile uint32_t gRestartLost = 0;
volatile uint32_t gRestartDone = 0;
volatile SharedStatLine *gStatLine = nullptr;
volatile uint32_t gStatSeq = 0;

volatile uint32_t gIrqActive = 0, gIrqCount = 0, gIrqStatus = 0, gIrqMasked = 0, gSpuriousIrqStreak = 0;
bool gIrqAttached = false;
int gFenceEvent = 0;

void statPublish() {
    volatile SharedStatLine *p = __atomic_load_n(&gStatLine, __ATOMIC_ACQUIRE);
    if (!p) return;
    const uint32_t s = __atomic_add_fetch(&gStatSeq, 2u, __ATOMIC_ACQ_REL) - 1u;  // odd while updating
    p->seq = s;
    __asm__ volatile("dmb ishst" ::: "memory");
    const bool up = __atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE);
    const volatile uint32_t *fv = gFenceView;
    const uint32_t retired = (up && fv) ? fv[kFenceOff / 4u] : 0u;
    const uint32_t issued = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
    p->flags = up ? 1u : 2u;  // bit 0 = IRQ retire active, bit 1 = poisoned/down
    p->submitted = issued;
    p->global_retired = retired;
    p->ring_retired[0] = retired;
    p->ring_retired[1] = retired;
    p->fault_epoch = __atomic_load_n(&gRestartLost, __ATOMIC_ACQUIRE);
    p->suspends = __atomic_load_n(&gRestartDone, __ATOMIC_ACQUIRE);
    p->recovery_epoch = p->suspends;
    __asm__ volatile("dmb ishst" ::: "memory");
    p->seq = s + 1u;  // even = stable
}

// Lock-free display fence-watch hook (mirrors Adreno740 M4.8 Component C):
// wakes NativeLegacyDisplay's IOInterruptEventSource directly from GIC SPI 300 gpuIrqHandler.
struct DisplayWatchState {
    void (*cb)(void *);
    void *ctx;
    volatile uint32_t inFlight;
    volatile uint32_t armed;
    volatile uint32_t target;
    volatile uint32_t fires;
};
DisplayWatchState gDisplayWatch = {};

static void fireDisplayWatchIfClaimed() {
    uint32_t expected = 1u;
    if (!__atomic_compare_exchange_n(&gDisplayWatch.armed, &expected, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        return;
    }
    __atomic_fetch_add(&gDisplayWatch.inFlight, 1u, __ATOMIC_SEQ_CST);
    void (*cb)(void *) = __atomic_load_n(&gDisplayWatch.cb, __ATOMIC_SEQ_CST);
    void *ctx = __atomic_load_n(&gDisplayWatch.ctx, __ATOMIC_ACQUIRE);
    if (cb) {
        __atomic_fetch_add(&gDisplayWatch.fires, 1u, __ATOMIC_RELAXED);
        cb(ctx);
    }
    __atomic_fetch_sub(&gDisplayWatch.inFlight, 1u, __ATOMIC_RELEASE);
}

static void checkDisplayWatchRetired() {
    if (__atomic_load_n(&gDisplayWatch.armed, __ATOMIC_ACQUIRE) == 0u) return;
    const volatile uint32_t *fv = gFenceView;
    const bool up = __atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE);
    if (!up || !fv) {
        fireDisplayWatchIfClaimed();
        return;
    }
    const uint32_t retired = fv[kFenceOff / 4u];
    const uint32_t tgt = __atomic_load_n(&gDisplayWatch.target, __ATOMIC_ACQUIRE);
    if (static_cast<int32_t>(retired - tgt) >= 0) {
        fireDisplayWatchIfClaimed();
    }
}

void gpuIrqHandler(void *) {
    if (!__atomic_load_n(&gIrqActive, __ATOMIC_ACQUIRE) || !gGpu) return;
    const bool guardKeepalive = !gCoreOob ||
        (__atomic_load_n(&gGpuIfpcOn, __ATOMIC_RELAXED) != 0u &&
         __atomic_load_n(&gGpuIfpcFast, __ATOMIC_RELAXED) != 0u);
    bool fenceOpen = true;
    if (guardKeepalive) {
        // Exact stock msm_kgsl.ko gen8_irq_handler (0x5492c-0x54ae8): assert KEEPALIVE and
        // wait for GMU_AO_AHB_FENCE_CTRL == 0 (up to 100 x 1us) before reading GX RBBM_INT_0_STATUS.
        wr32(gGpu + 4UL * GMU_GMU_PWR_COL_KEEPALIVE, 1u);
        __asm__ volatile("dsb sy" ::: "memory");
        if (rd32(gGpu + 4UL * GMU_AO_AHB_FENCE_CTRL) != 0u) {
            fenceOpen = false;
            for (uint32_t i = 0; i < 100u; ++i) {
                const uint64_t t0 = mach_absolute_time();
                while ((mach_absolute_time() - t0) < 24ULL) {
                    __asm__ volatile("yield" ::: "memory");
                }
                if (rd32(gGpu + 4UL * GMU_AO_AHB_FENCE_CTRL) == 0u) {
                    fenceOpen = true;
                    break;
                }
            }
        }
    }
    if (!fenceOpen) {
        wr32(gGpu + 4UL * GMU_GMU_PWR_COL_KEEPALIVE, 0u);
        // GX already collapsed after firing IRQ: still publish & wake fence/display waiters (zero lost wakeup).
        statPublish();
        thread_wakeup(reinterpret_cast<event_t>(&gFenceEvent));
        checkDisplayWatchRetired();
        return;
    }
    const uint32_t st = rd32(gGpu + 4UL * RBBM_INT_0_STATUS);
    if (st != 0) {
        wr32(gGpu + 4UL * RBBM_INT_CLEAR_CMD, st);
        __atomic_fetch_or(&gIrqStatus, st, __ATOMIC_RELAXED);
        __atomic_store_n(&gSpuriousIrqStreak, 0u, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gIrqCount, 1u, __ATOMIC_RELEASE);
        statPublish();
        thread_wakeup(reinterpret_cast<event_t>(&gFenceEvent));
        checkDisplayWatchRetired();
    } else {
        const uint32_t streak = __atomic_add_fetch(&gSpuriousIrqStreak, 1u, __ATOMIC_RELAXED);
        if (streak >= 128u) {
            (void)armcpu_spi_mask(kGpuIntId, true);
            __atomic_store_n(&gIrqMasked, 1u, __ATOMIC_RELEASE);
        }
    }
    if (guardKeepalive) {
        __asm__ volatile("dmb ishld" ::: "memory");
        wr32(gGpu + 4UL * GMU_GMU_PWR_COL_KEEPALIVE, 0u);
    }
}

void coreIrqOn() {
    gIrqCount = 0;
    gIrqStatus = 0;
    gIrqMasked = 0;
    W_G(RBBM_INT_CLEAR_CMD, 0xffffffffu);
    if (!gIrqAttached) {
        uint32_t rb = 0;
        uint64_t router = 0;
        const IOReturn kr = armcpu_spi_attach(kGpuIntId, false, gpuIrqHandler, nullptr, &rb, &router);
        gIrqAttached = (kr == kIOReturnSuccess);
        IOLog("OPD2515-GPU: core GIC SPI 300 (INTID %u, level): %s (kr=0x%x rb=0x%x router=0x%llx)\n",
              kGpuIntId, gIrqAttached ? "ATTACHED" : "NOT attached (polling fallback)",
              static_cast<unsigned>(kr), rb, (unsigned long long)router);
    } else {
        (void)armcpu_spi_mask(kGpuIntId, false);
    }
    __atomic_store_n(&gIrqActive, 1u, __ATOMIC_RELEASE);
    W_G(RBBM_INT_0_MASK, kIntRbDoneTs | kIntCacheFlushTs);
}

void coreIrqOff() {
    __atomic_store_n(&gIrqActive, 0u, __ATOMIC_RELEASE);
    if (gmuReadable() && (rdG(GMU_PWR_CLK_STATUS) & 3u) == 0) {
        W_G(RBBM_INT_0_MASK, 0);
        W_G(RBBM_INT_CLEAR_CMD, 0xffffffffu);
    }
    if (gIrqAttached) {
        (void)armcpu_spi_mask(kGpuIntId, true);
        IOLog("OPD2515-GPU: core GIC SPI 300 masked (irqs=%u status=0x%x masked=%u)\n",
              gIrqCount, gIrqStatus, gIrqMasked);
    }
}

inline void aperture(uint32_t pipe) {
    wlog(gGpu + 4UL * CP_APERTURE_CNTL_HOST, kGpuPhys + 4UL * CP_APERTURE_CNTL_HOST,
         "CP_APERTURE_CNTL_HOST", pipe << 12);
}

inline uint32_t oddParity(uint32_t v) {
    return (0x9669u >> (0xfu & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^ (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1u;
}

inline uint32_t makePkt7(uint32_t opcode, uint32_t words) {
    return (7u << 28) | words | (oddParity(words) << 15) | (opcode << 16) | (oddParity(opcode) << 23);
}

inline void ringPush(uint32_t w) {
    if (gRingView) {
        gRingView[gRingAt] = w;
    } else {
        reinterpret_cast<volatile uint32_t *>(gCoreRing.va)[gRingAt] = w;
    }
    gRingAt = (gRingAt + 1u) % kRingWords;
}

bool coreOobGet();

// Exact stock msm_kgsl.ko gen8_fenced_write (0x4fe88-0x4ff60): write CP_RB_WPTR inside
// GMU_AHB_FENCE_RANGE_0 (0x80c808c0), check GMU_AHB_FENCE_STATUS bit 0 (WRITEDROPPED0);
// if GX was in autonomous IFPC, the fenced write wakes GMU/GX — retry every 10us up to 2ms.
__attribute__((noinline))
bool gen8FencedWriteWptr(uint32_t wptr) {
    wr32(gGpu + 4UL * CP_RB_WPTR, wptr);
    __asm__ volatile("dsb sy" ::: "memory");
    if ((rd32(gGpu + 4UL * GMU_AHB_FENCE_STATUS) & 1u) == 0u) {
        return true;
    }
    __atomic_fetch_add(&gIfpcFastWakeups, 1u, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < 200u; ++i) {
        IODelay(10);
        wr32(gGpu + 4UL * CP_RB_WPTR, wptr);
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_fetch_add(&gIfpcFenceRetries, 1u, __ATOMIC_RELAXED);
        if ((rd32(gGpu + 4UL * GMU_AHB_FENCE_STATUS) & 1u) == 0u) {
            return true;
        }
    }
    // Defensive fallback: pulse OOB_GPU_SET to force GX wake, rewrite WPTR, then release OOB_GPU_CLEAR.
    const uint32_t fb = __atomic_add_fetch(&gIfpcFenceFallback, 1u, __ATOMIC_RELAXED);
    if (fb <= 4u) {
        IOLog("OPD2515-GPU: gen8FencedWriteWptr timeout (fb=%u fence_st=0x%x ctrl=0x%x pwr=0x%x); pulsing OOB\n",
              fb, rd32(gGpu + 4UL * GMU_AHB_FENCE_STATUS), rd32(gGpu + 4UL * GMU_AO_AHB_FENCE_CTRL),
              rd32(gGpu + 4UL * GMU_PWR_CLK_STATUS));
    }
    const bool prevQ = gWlogQuiet;
    gWlogQuiet = true;
    const bool ok = coreOobGet();
    if (ok) {
        wr32(gGpu + 4UL * CP_RB_WPTR, wptr);
        __asm__ volatile("dsb sy" ::: "memory");
        if (__atomic_load_n(&gGpuIfpcOn, __ATOMIC_ACQUIRE) != 0u &&
            __atomic_load_n(&gGpuIfpcFast, __ATOMIC_ACQUIRE) != 0u) {
            W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
            gCoreOob = false;
        }
    }
    gWlogQuiet = prevQ;
    return ok;
}

inline void ringKick() {
    if (!gRingView) toMemory(gCoreRing.va, kRingSize);
    settle();
    if (!gCoreOob) {
        (void)gen8FencedWriteWptr(gRingAt);
    } else {
        wr32(gGpu + 4UL * CP_RB_WPTR, gRingAt);
    }
    ++gWriteCount;
}

inline bool ringRoom(uint32_t need) {
    // Stock adreno_get_rptr reads the CP_RB_RPTR_ADDR shared-memory shadow (kScratchIova+0),
    // avoiding GX MMIO while GX is collapsed in autonomous IFPC.
    const uint32_t rptr = gFenceView ? (gFenceView[0] & (kRingWords - 1u)) : rdG(CP_RB_RPTR);
    const uint32_t freeWords = (rptr + kRingWords - gRingAt - 1u) % kRingWords;
    return freeWords >= need;
}

inline void ringPkt7(uint32_t opcode, uint32_t words) {
    ringPush(makePkt7(opcode, words));
}

bool coreFaulted(const char *when) {
    if (gCoreCb < 0 || !smmuReadable()) return false;
    const uint32_t fsr = rd32(gSmmu + smmuCb(0) + kCbFsr);
    if (!(fsr & kFsrAll)) return false;
    IOLog("OPD2515-GPU: CORE SMMU FAULT (%s): fsr=0x%x far=0x%x%08x fsynr0=0x%x\n",
          when, fsr,
          rd32(gSmmu + smmuCb(0) + kCbFar + 4),
          rd32(gSmmu + smmuCb(0) + kCbFar),
          rd32(gSmmu + smmuCb(0) + kCbFsynr0));
    return true;
}

void coreDumpState(const char *what) {
    IOLog("OPD2515-GPU: core[%s] rptr=%u wptr=%u rbbm_st=0x%x int0=0x%x cp_glob_int=0x%x\n",
          what, rdG(CP_RB_RPTR), rdG(CP_RB_WPTR), rdG(RBBM_STATUS),
          rdG(RBBM_INT_0_STATUS), rdG(CP_INTERRUPT_STATUS_GLOBAL));
    const bool prevQuiet = gWlogQuiet;
    gWlogQuiet = true;
    const uint32_t pipes[2] = {kPipeBr, kPipeBv};
    for (unsigned i = 0; i < 2; ++i) {
        aperture(pipes[i]);
        IOLog("OPD2515-GPU: core[%s] %s: hwfault=0x%x int=0x%x prot=0x%x sqe=0x%x\n",
              what, i ? "BV" : "BR",
              rdG(CP_HW_FAULT_STATUS_PIPE), rdG(CP_INTERRUPT_STATUS_PIPE),
              rdG(CP_PROTECT_STATUS_PIPE), rdG(CP_SQE_STATUS_PIPE));
    }
    aperture(kPipeNone);
    gWlogQuiet = prevQuiet;
    (void)coreFaulted(what);
}

bool ringRun(const char *what) {
    toMemory(gCoreRing.va, kRingSize);
    wr32(gGpu + 4UL * CP_RB_WPTR, gRingAt);
    ++gWriteCount;
    uint32_t rptr = ~0u, st = ~0u;
    for (int i = 0; i < 2000; ++i) {
        if (i < 20) IODelay(100);
        else IOSleep(1);
        rptr = rdG(CP_RB_RPTR);
        st = rdG(RBBM_STATUS);
        if (rptr == gRingAt && (st & ~1u) == 0) break;
    }
    if (rptr == gRingAt && (st & ~1u) == 0 && !coreFaulted(what)) {
        IOLog("OPD2515-GPU: core: %s OK (rptr=%u st=0x%x)\n", what, rptr, st);
        return true;
    }
    IOLog("OPD2515-GPU: core: %s TIMEOUT\n", what);
    coreDumpState(what);
    return false;
}

bool coreOobGet() {
    gCoreOob = true;
    W_G(GMU_HOST2GMU_INTR_SET, kOobGpuSet);
    uint32_t granted = 0;
    for (int i = 0; i < 1000 && !(granted & kOobGpuAck); ++i) {
        if (i < 20) IODelay(50);
        else IOSleep(1);
        granted = rdG(GMU_GMU2HOST_INTR_INFO);
    }
    W_G(GMU_GMU2HOST_INTR_CLR, kOobGpuAck);
    if (!(granted & kOobGpuAck) || !waitBits(gGpu + 4UL * GMU_PWR_CLK_STATUS, 3u, 0u, 100000)) {
        IOLog("OPD2515-GPU: core OOB_GPU_SET failed (g2h=0x%x pwr=0x%x)\n", granted, rdG(GMU_PWR_CLK_STATUS));
        return false;
    }
    return true;
}

__attribute__((noinline))
bool coreEnsureOobLocked() {
    if (gCoreOob) return true;
    const bool prevQ = gWlogQuiet;
    gWlogQuiet = true;
    const bool ok = coreOobGet();
    gWlogQuiet = prevQ;
    if (ok) {
        __atomic_fetch_add(&gIfpcWakeups, 1u, __ATOMIC_RELAXED);
        if (__atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) != 0u) {
            uint32_t opp = __atomic_load_n(&gIfpcSavedOpp, __ATOMIC_ACQUIRE);
            if (opp < 1u) opp = 1u;
            if (opp >= gNumGpu) opp = gFixedGpuOpp;
            if (gpuVoteOpp(opp, true, false)) {
                gDcvs.curOpp = opp;
                gDcvs.idleMs = 0ULL;
                gDcvs.downStreak = 0u;
            }
        }
    }
    return ok;
}

// Gen8 CP power-up register restore list at kPwrupIova (used by SQE on IFPC exit).
static constexpr uint16_t kIfpcPairRegs[] = {
    0x440, 0x5ec, 0xae02, 0xae03, 0xae05, 0xae08, 0xae09, 0xae0a, 0xae0f, 0x500, 0x58f,
    0xae6c, 0xae73, 0xae74, 0xae76, 0xae12, 0xae13, 0x8b6,
};
static constexpr uint16_t kPwrPairRegs[] = {
    0xae6b, 0xae6d, 0xe01, 0xe10, 0xe12, 0xf01, 0xf02, 0xe04, 0xf08, 0xf09, 0xf0a, 0xf0b,
    0xf06, 0xf07, 0xf04, 0xf05, 0xe16, 0xe06, 0xe07, 0xe08, 0xe09, 0xe11, 0x8f00, 0xae10,
    0xae11, 0xb604, 0xb600, 0xb602,
};
static constexpr uint16_t kExtTripRegs[] = {
    0x8600, 0x8700, 0x8702, 0x9e0a, 0x9e50, 0x9f20, 0x9e22, 0x9e23, 0x9e64, 0x9e0d, 0x8e07,
    0x8e06, 0x8e08, 0x8f00, 0x8e01, 0x8f01, 0x8e04, 0x8f02, 0xa600, 0xa639, 0xa63a, 0xa63b,
    0xa63c, 0x9741, 0x8b4, 0x8b8, 0x84e, 0x8af, 0x8e09, 0x8e0a, 0x8e50,
};
static constexpr uint8_t kExtTripPipes[] = {
    6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 2, 2, 2, 2, 6, 2, 6, 2, 6, 6, 6, 6, 6, 6, 0xfe, 0xfe,
    0xe, 0xe, 2, 2, 2,
};

__attribute__((noinline))
void coreFillPwrupList() {
    if (!gIfpcArmed || !gCorePwrup.va) return;
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(gCorePwrup.va);
    const uint32_t maxWords = kPwrupSize / 4u;
    uint32_t n = 4u, ifpc = 0u, pwr = 0u, ext = 0u;
    const bool prevQ = gWlogQuiet;
    gWlogQuiet = true;
    for (unsigned i = 0; i < sizeof(kIfpcPairRegs) / sizeof(kIfpcPairRegs[0]) && n + 2u < maxWords; ++i) {
        p[n++] = kIfpcPairRegs[i];
        p[n++] = rdG(kIfpcPairRegs[i]);
        ifpc++;
    }
    for (unsigned i = 0; i < sizeof(kGen890Protect) / sizeof(kGen890Protect[0]) && n + 2u < maxWords; ++i) {
        p[n++] = kGen890Protect[i].reg;
        p[n++] = rdG(kGen890Protect[i].reg);
        ifpc++;
    }
    for (unsigned i = 0; i < sizeof(kPwrPairRegs) / sizeof(kPwrPairRegs[0]) && n + 2u < maxWords; ++i) {
        p[n++] = kPwrPairRegs[i];
        p[n++] = rdG(kPwrPairRegs[i]);
        pwr++;
    }
    for (unsigned i = 0; i < 20u && n + 2u < maxWords; ++i) {
        const uint32_t reg = TPL1_BICUBIC_WEIGHTS_TABLE_BASE + i;
        p[n++] = reg;
        p[n++] = rdG(reg);
        pwr++;
    }
    for (uint32_t pipe = kPipeBr; pipe <= kPipeDdeBv; ++pipe) {
        if (pipe == kPipeLpac) continue;
        aperture(pipe);
        for (unsigned i = 0; i < sizeof(kExtTripRegs) / sizeof(kExtTripRegs[0]) && n + 3u < maxWords; ++i) {
            if (kExtTripPipes[i] & (1u << pipe)) {
                p[n++] = pipe << 12;
                p[n++] = kExtTripRegs[i];
                p[n++] = rdG(kExtTripRegs[i]);
                ext++;
            }
        }
    }
    aperture(kPipeNone);
    gWlogQuiet = prevQ;
    p[0] = 0u; p[1] = 0u; p[2] = 0u;
    p[3] = ifpc | (pwr << 8) | (ext << 16);
    toMemory(gCorePwrup.va, kPwrupSize);
    IOLog("OPD2515-GPU: IFPC pwrup list populated (ifpc=%u pwr=%u ext=%u words=%u)\n", ifpc, pwr, ext, n);
}

__attribute__((noinline))
void gpuIfpcTick() {
    if (!gGpu || !gmuReadable() || !gSubmitLock) return;
    const bool want = (__atomic_load_n(&gGpuIfpcWant, __ATOMIC_ACQUIRE) != 0u);
    const bool isOn = (__atomic_load_n(&gGpuIfpcOn, __ATOMIC_ACQUIRE) != 0u);
    if (want && !isOn) {
        if (!gIfpcArmed) {
            __atomic_store_n(&gGpuIfpcWant, 0u, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[gpu] ifpc REFUSED: GMU did not arm FEATURE_CTRL(IFPC)\r\n");
            return;
        }
        gIfpcIdleSinceNs = 0ULL;
        gIfpcLastFence = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
        __atomic_store_n(&gIfpcSamples, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&gIfpcOffSamples, 0ULL, __ATOMIC_RELAXED);
        gIfpcWinBits  = 0ULL;
        gIfpcWinCount = 0u;
        gIfpcWinIdx   = 0u;
        __atomic_store_n(&gIfpcPct, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gIfpcCumPct, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gGpuIfpcOn, 1u, __ATOMIC_RELEASE);
        const bool fast = (__atomic_load_n(&gGpuIfpcFast, __ATOMIC_ACQUIRE) != 0u);
        if (fast) {
            IOLockLock(gSubmitLock);
            if (gCoreOob) {
                const bool prevQ = gWlogQuiet;
                gWlogQuiet = true;
                W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
                gWlogQuiet = prevQ;
                gCoreOob = false;
                __atomic_fetch_add(&gIfpcCollapses, 1u, __ATOMIC_RELAXED);
            }
            IOLockUnlock(gSubmitLock);
        }
        sm8845_usbcon_printf("\r\n[gpu] ifpc ON (mode=%s)\r\n", fast ? "fast-autonomous-0.3ms" : "legacy-120ms");
    } else if (!want && isOn) {
        IOLockLock(gSubmitLock);
        (void)coreEnsureOobLocked();
        IOLockUnlock(gSubmitLock);
        __atomic_store_n(&gGpuIfpcOn, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[gpu] ifpc OFF (collapses=%u wakeups=%u fast_wakes=%u retries=%u fb=%u win=%u%% cum=%u%% gx=%u)\r\n",
                             gIfpcCollapses, gIfpcWakeups, gIfpcFastWakeups, gIfpcFenceRetries, gIfpcFenceFallback,
                             gIfpcPct, gIfpcCumPct, ((rdG(GMU_PWR_CLK_STATUS) & 3u) == 0u) ? 1u : 0u);
        return;
    }
    if (!__atomic_load_n(&gGpuIfpcOn, __ATOMIC_ACQUIRE)) return;

    const bool fastMode = (__atomic_load_n(&gGpuIfpcFast, __ATOMIC_ACQUIRE) != 0u);
    const uint32_t issued  = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
    const uint32_t retired = gFenceView ? gFenceView[kFenceOff / 4u] : 0u;
    const uint64_t nowAbs  = mach_absolute_time();
    uint64_t nowNs = 0ULL;
    absolutetime_to_nanoseconds(nowAbs, &nowNs);

    if (fastMode) {
        // Stock-KGSL autonomous per-frame IFPC: ensure OOB_GPU_CLEAR stays released so GMU
        // collapses GX 0.3ms after every frame; after 80ms full idle drop to OPP 1 + MINBW.
        if (gCoreOob) {
            IOLockLock(gSubmitLock);
            if (gCoreOob) {
                const bool prevQ = gWlogQuiet;
                gWlogQuiet = true;
                W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
                gWlogQuiet = prevQ;
                gCoreOob = false;
                __atomic_fetch_add(&gIfpcCollapses, 1u, __ATOMIC_RELAXED);
            }
            IOLockUnlock(gSubmitLock);
        }
        if (issued != retired || issued != gIfpcLastFence || gpuIsUiActive(nowAbs)) {
            gIfpcLastFence = issued;
            gIfpcIdleSinceNs = 0ULL;
        } else {
            if (gIfpcIdleSinceNs == 0ULL) gIfpcIdleSinceNs = nowNs;
            if (__atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) == 0u &&
                (nowNs - gIfpcIdleSinceNs) >= 80ULL * NSEC_PER_MSEC) {
                IOLockLock(gSubmitLock);
                const uint32_t iss2 = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
                const uint32_t ret2 = gFenceView ? gFenceView[kFenceOff / 4u] : 0u;
                if (iss2 == ret2 && (rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS) & kCxBusyGpu) == 0u &&
                    __atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) == 0u) {
                    uint32_t cur = __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE);
                    if (cur < 1u || cur >= gNumGpu) cur = 1u;
                    __atomic_store_n(&gIfpcSavedOpp, cur, __ATOMIC_RELEASE);
                    (void)gpuVoteOpp(1u, true, true); // 195 MHz + bus level 0 (MINBW)
                }
                IOLockUnlock(gSubmitLock);
            }
        }
    } else {
        // Legacy 120ms idle OOB_GPU_SET hold mode (retained for single-variable E3 A/B).
        if (issued != retired || issued != gIfpcLastFence || gpuIsUiActive(nowAbs)) {
            gIfpcLastFence = issued;
            gIfpcIdleSinceNs = 0ULL;
        } else {
            if (gIfpcIdleSinceNs == 0ULL) gIfpcIdleSinceNs = nowNs;
            if (gCoreOob && (nowNs - gIfpcIdleSinceNs) >= 120ULL * NSEC_PER_MSEC) {
                IOLockLock(gSubmitLock);
                const uint32_t iss2 = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
                const uint32_t ret2 = gFenceView ? gFenceView[kFenceOff / 4u] : 0u;
                const uint32_t rptr2 = gFenceView ? (gFenceView[0] & (kRingWords - 1u)) : gRingAt;
                if (gCoreOob && iss2 == ret2 && rptr2 == gRingAt &&
                    (rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS) & kCxBusyGpu) == 0u) {
                    uint32_t cur = __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE);
                    if (cur < 1u || cur >= gNumGpu) cur = 1u;
                    __atomic_store_n(&gIfpcSavedOpp, cur, __ATOMIC_RELEASE);
                    (void)gpuVoteOpp(1u, true, true); // 195 MHz + bus level 0 (MINBW)
                    const bool prevQ = gWlogQuiet;
                    gWlogQuiet = true;
                    W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
                    gWlogQuiet = prevQ;
                    gCoreOob = false;
                    __atomic_fetch_add(&gIfpcCollapses, 1u, __ATOMIC_RELAXED);
                }
                IOLockUnlock(gSubmitLock);
            }
        }
    }

    const bool gxOn = ((rdG(GMU_PWR_CLK_STATUS) & 3u) == 0u);
    const uint64_t tot = __atomic_add_fetch(&gIfpcSamples, 1ULL, __ATOMIC_RELAXED);
    const uint64_t off = gxOn ? __atomic_load_n(&gIfpcOffSamples, __ATOMIC_RELAXED)
                              : __atomic_add_fetch(&gIfpcOffSamples, 1ULL, __ATOMIC_RELAXED);
    if (tot > 0ULL) {
        __atomic_store_n(&gIfpcCumPct, static_cast<uint32_t>((off * 100ULL) / tot), __ATOMIC_RELEASE);
    }
    // 64-sample (~1.02s @ 16ms) sliding-window instantaneous IFPC duty cycle.
    const uint64_t bit = 1ULL << gIfpcWinIdx;
    if (gxOn) gIfpcWinBits &= ~bit;
    else      gIfpcWinBits |= bit;
    gIfpcWinIdx = (gIfpcWinIdx + 1u) & 63u;
    if (gIfpcWinCount < 64u) gIfpcWinCount++;
    const uint32_t winOff = static_cast<uint32_t>(__builtin_popcountll(gIfpcWinBits));
    __atomic_store_n(&gIfpcPct, (winOff * 100u) / gIfpcWinCount, __ATOMIC_RELEASE);
}

bool coreSmmuOn() {
    Snapshot &s = gAfter;
    takeSnapshot(s, true);
    if (!s.smmu || s.ncb == 0) return false;
    if (s.cbSctlr[0] & 1u) {
        IOLog("OPD2515-GPU: core CB0 already enabled (0x%x)\n", s.cbSctlr[0]);
        return false;
    }
    const uint32_t streams[2] = {0u, 1u};
    gCoreSmr[0] = gCoreSmr[1] = -1;
    for (uint32_t i = 0, k = 0; i < s.nsmr && k < 2; ++i) {
        if (!(s.smr[i] & kSmrValid) && static_cast<int>(i) != gCtxSmr) gCoreSmr[k++] = static_cast<int>(i);
    }
    if (gCoreSmr[1] < 0) return false;

    gCoreOldCbar = s.cbar[0];
    gCoreOldCba2r = rd32(gSmmu + smmuCba2r(0));
    gCoreOldActlr = rd32(gSmmu + smmuCb(0) + kCbActlr);
    gCoreCb = 0;
    const uint64_t root = gTablePa[0];  // ASID 0

    const bool prevQuiet = gWlogQuiet;
    gWlogQuiet = true;
    W_SMMU(smmuCb(0) + kCbSctlr, "CB0_SCTLR", 0);
    W_SMMU(smmuCb(0) + kCbActlr, "CB0_ACTLR", __atomic_load_n(&gGpuActlrTarget, __ATOMIC_ACQUIRE));
    W_SMMU(smmuCba2r(0), "CBA2R0", 1);
    W_SMMU(smmuCbar(0), "CBAR0", kCbarS1);
    W_SMMU(smmuCb(0) + kCbTcr2, "CB0_TCR2", kTcr2_36);
    W_SMMU(smmuCb(0) + kCbTcr, "CB0_TCR", kTcr39);
    W_SMMU(smmuCb(0) + kCbTtbr0, "CB0_TTBR0_LO", static_cast<uint32_t>(root));
    W_SMMU(smmuCb(0) + kCbTtbr0 + 4, "CB0_TTBR0_HI", static_cast<uint32_t>(root >> 32));
    W_SMMU(smmuCb(0) + kCbTtbr1, "CB0_TTBR1_LO", 0);
    W_SMMU(smmuCb(0) + kCbTtbr1 + 4, "CB0_TTBR1_HI", 0);
    W_SMMU(smmuCb(0) + kCbMair0, "CB0_MAIR0", kMair0Nc);
    W_SMMU(smmuCb(0) + kCbMair1, "CB0_MAIR1", 0);
    W_SMMU(smmuCb(0) + kCbFsr, "CB0_FSR", kFsrAll);
    W_SMMU(smmuCb(0) + kCbTlbiasid, "CB0_TLBIASID", 0);
    W_SMMU(smmuCb(0) + kCbTlbsync, "CB0_TLBSYNC", 0);
    gWlogQuiet = prevQuiet;

    if (!waitBits(gSmmu + smmuCb(0) + kCbTlbstatus, 1u, 0u, 100000)) {
        IOLog("OPD2515-GPU: core CB0 TLB sync timeout\n");
        return false;
    }
    W_SMMU(smmuCb(0) + kCbSctlr, "CB0_SCTLR", kSctlrOn | (1u << 8));  // HUPCF
    for (unsigned k = 0; k < 2; ++k) {
        W_SMMU(smmuS2cr(static_cast<uint32_t>(gCoreSmr[k])), "CORE_S2CR", 0);
        W_SMMU(smmuSmr(static_cast<uint32_t>(gCoreSmr[k])), "CORE_SMR", kSmrValid | streams[k]);
    }
    IOLog("OPD2515-GPU: core SMMU CB0 active (SMRs %d/%d streams 0/1 TTBR0=0x%llx)\n",
          gCoreSmr[0], gCoreSmr[1], (unsigned long long)root);
    return true;
}

void coreSmmuOff() {
    if (gCoreCb < 0) return;
    if (!smmuReadable()) {
        gCoreCb = gCoreSmr[0] = gCoreSmr[1] = -1;
        return;
    }
    const bool prevQuiet = gWlogQuiet;
    gWlogQuiet = true;
    for (unsigned k = 0; k < 2; ++k) {
        if (gCoreSmr[k] >= 0) {
            W_SMMU(smmuSmr(static_cast<uint32_t>(gCoreSmr[k])), "SMR", gFound.smmu ? gFound.smr[gCoreSmr[k]] : 0u);
            W_SMMU(smmuS2cr(static_cast<uint32_t>(gCoreSmr[k])), "S2CR", gFound.smmu ? gFound.s2cr[gCoreSmr[k]] : kS2crFault);
        }
    }
    W_SMMU(smmuCb(0) + kCbTlbiasid, "CB0_TLBIASID", 0);
    W_SMMU(smmuCb(0) + kCbTlbsync, "CB0_TLBSYNC", 0);
    (void)waitBits(gSmmu + smmuCb(0) + kCbTlbstatus, 1u, 0u, 100000);
    W_SMMU(smmuCb(0) + kCbSctlr, "CB0_SCTLR", 0);
    if (gFound.smmu) {
        W_SMMU(smmuCbar(0), "CBAR0", gCoreOldCbar);
        W_SMMU(smmuCba2r(0), "CBA2R0", gCoreOldCba2r);
        W_SMMU(smmuCb(0) + kCbActlr, "CB0_ACTLR", gCoreOldActlr);
    }
    gWlogQuiet = prevQuiet;
    gCoreCb = gCoreSmr[0] = gCoreSmr[1] = -1;
}

bool cb0TlbInvPageAsidNoSync(uint64_t iova, uint32_t asid) {
    const uint64_t val = (iova >> 12) | (static_cast<uint64_t>(asid) << 48);
    const vm_offset_t reg = gSmmu + smmuCb(0) + 0x600u;
    __asm__ volatile("str %0, [%1]" : : "r"(val), "r"(reg) : "memory");
    ++gWriteCount;
    return true;
}

bool cb0TlbSync() {
    wr32(gSmmu + smmuCb(0) + kCbTlbsync, 0);
    ++gWriteCount;
    return waitBits(gSmmu + smmuCb(0) + kCbTlbstatus, 1u, 0u, 100000);
}

bool cb0TlbInvAsid(uint32_t asid) {
    wr32(gSmmu + smmuCb(0) + kCbTlbiasid, asid);
    ++gWriteCount;
    return cb0TlbSync();
}

bool cb0TlbInvPageAsid(uint64_t iova, uint32_t asid) {
    (void)cb0TlbInvPageAsidNoSync(iova, asid);
    return cb0TlbSync();
}

bool coreUnmapKernelPage(uint64_t iova) {
    int t = 0;
    for (unsigned level = 0; level < 2; ++level) {
        const uint64_t e = gTables[t][(iova >> (30 - 9 * level)) & 0x1ffu];
        if (!(e & 1ULL) || (t = tableOf(e)) < 0) return false;
    }
    gTables[t][(iova >> 12) & 0x1ffu] = 0;
    toMemory(reinterpret_cast<vm_offset_t>(&gTables[t][(iova >> 12) & 0x1ffu]), 8);
    return cb0TlbInvPageAsid(iova, 0);
}

void coreCpProtect() {
    const uint32_t cntl = (1u << 0) | (1u << 1) | (1u << 3) | (0xffffu << 16);
    const bool prevQuiet = gWlogQuiet;
    gWlogQuiet = true;
    aperture(kPipeBr);
    W_G(CP_PROTECT_CNTL_PIPE, cntl);
    aperture(kPipeBv);
    W_G(CP_PROTECT_CNTL_PIPE, cntl);
    aperture(kPipeNone);
    constexpr unsigned kCount = sizeof(kGen890Protect) / sizeof(kGen890Protect[0]);
    for (unsigned i = 0; i < kCount; ++i) {
        wlog(gGpu + 4UL * kGen890Protect[i].reg, kGpuPhys + 4UL * kGen890Protect[i].reg,
             "CP_PROTECT_GLOBAL", kGen890Protect[i].val);
    }
    const uint32_t lastVal = kGen890Protect[kCount - 1].val;
    aperture(kPipeBr);
    wlog(gGpu + 4UL * (CP_PROTECT_PIPE_BASE + 15u), kGpuPhys + 4UL * (CP_PROTECT_PIPE_BASE + 15u),
         "CP_PROTECT_PIPE15", lastVal);
    aperture(kPipeBv);
    wlog(gGpu + 4UL * (CP_PROTECT_PIPE_BASE + 15u), kGpuPhys + 4UL * (CP_PROTECT_PIPE_BASE + 15u),
         "CP_PROTECT_PIPE15", lastVal);
    aperture(kPipeNone);
    gWlogQuiet = prevQuiet;
    IOLog("OPD2515-GPU: core CP_PROTECT enabled (%u ranges, last=0x%08x)\n", kCount, lastVal);
}

bool coreHwClockGating() {
    const bool prevQuiet = gWlogQuiet;
    gWlogQuiet = true;
    W_G(GPU_GMU_AO_GMU_CGC_MODE_CNTL, 0);
    W_G(GPU_GMU_AO_GMU_CGC_DELAY_CNTL, 0x110111u);
    W_G(GPU_GMU_AO_GMU_CGC_HYST_CNTL, 0x55555u);
    W_G(RBBM_CLOCK_CNTL_GLOBAL, 1);
    W_G(RBBM_CGC_GLOBAL_LOAD_CMD, 1);
    W_G(RBBM_CGC_P2S_TRIG_CMD, 1);
    const bool ok = waitBits(gGpu + 4UL * RBBM_CGC_P2S_STATUS, 1u, 1u, 1000);
    if (ok) W_G(RBBM_CLOCK_CNTL_GLOBAL, 0);
    gWlogQuiet = prevQuiet;
    IOLog("OPD2515-GPU: core HWCG %s (p2s=0x%x)\n", ok ? "ON" : "TIMEOUT", rdG(RBBM_CGC_P2S_STATUS));
    return ok;
}

// ============================================================================
// Wave 3B (docs/34 T2.2) Alor LLCC v6 Helpers (EL1 32-bit MMIO, ISV=1 safe)
// Verified byte-for-byte against OPD2515 llcc-qcom.ko & msm_kgsl.ko.
// ============================================================================
static inline void llccSetGlobalBit(uint32_t regOff, uint32_t scid, bool setBit) {
    const uint32_t off = regOff + ((scid >> 5) * 4u);
    const uint32_t mask = 1u << (scid & 31u);
    const uint32_t cur = rd32(gLlccOr + off);
    const uint32_t nxt = setBit ? (cur | mask) : (cur & ~mask);
    if (nxt != cur) {
        wr32(gLlccOr + off, nxt);
        settle();
    }
}

__attribute__((noinline))
static bool llccConfigAndActivate(const opd2515_power::LlccV6SliceSpec &spec) {
    if (!gLlcc0 || !gLlccOr || !gLlccAnd || spec.scid >= 64u) return false;
    if (__atomic_exchange_n(&gLlccActBusy, 1u, __ATOMIC_ACQ_REL) != 0u) return false;
    const uint32_t scid   = spec.scid;
    const uint32_t hwInfo = rd32(gLlccOr + 0x64000u);
    const uint32_t banks  = rd32(gLlcc0  + 0x6400cu) >> 28;
    if ((hwInfo >> 25) < 3u || banks == 0u || banks > 8u) {
        __atomic_store_n(&gLlccActBusy, 0u, __ATOMIC_RELEASE);
        IOLog("OPD2515-GPU: LLCC v6 guard failed (hwInfo=0x%08x banks=%u)\n", hwInfo, banks);
        return false;
    }
    const uint32_t actBase = (scid << 12);
    const uint32_t stBefore = rd32(gLlccOr + actBase + 0x4u);
    if ((stBefore & 3u) == 1u) {
        __atomic_store_n(&gLlccActBusy, 0u, __ATOMIC_RELEASE);
        return true; // already active
    }

    // 1. Per-slice TRP_ATTR0/2/1/3 config (stride 0x40; exact llcc_v6_reg_offset order!)
    //    +0x00 = res_ways, +0x08 = bonus_ways, +0x10 = TRP_ATTR1, +0x14 = TRP_ATTR3
    const uint32_t cfgBase = 0x41000u + scid * 0x40u;
    wr32(gLlccOr + cfgBase + 0x00u, spec.resWays);
    wr32(gLlccOr + cfgBase + 0x08u, spec.bonusWays);
    wr32(gLlccOr + cfgBase + 0x10u, spec.attr1);
    wr32(gLlccOr + cfgBase + 0x14u, opd2515_power::llccV6Attr3Cap(spec.maxCapKb, banks));
    settle();

    // 2. Single-bit RMW on global per-SCID flag registers (exact stock alor_data per-SCID flags)
    llccSetGlobalBit(0x42000u, scid, false);                    // dis_cap_alloc
    llccSetGlobalBit(0x42008u, scid, spec.staleEn);             // stale_en (1 for CPUSS, 0 for GPU/HTW)
    llccSetGlobalBit(0x42010u, scid, false);                    // stale_cap_en
    llccSetGlobalBit(0x42018u, scid, spec.mruUncapEn);          // mru_uncap_en
    llccSetGlobalBit(0x42020u, scid, false);                    // mru_rollover
    llccSetGlobalBit(0x42028u, scid, false);                    // alloc_oneway_en
    llccSetGlobalBit(0x42030u, scid, false);                    // ovcap_en
    llccSetGlobalBit(0x42038u, scid, false);                    // ovcap_prio
    llccSetGlobalBit(0x42040u, scid, spec.victPrio);            // vict_prio
    llccSetGlobalBit(0x42080u, scid, spec.writeScidEn);         // write_scid_en (1 for CPUSS, 0 for GPU/HTW)
    llccSetGlobalBit(0x42088u, scid, spec.writeScidCacheableEn);// write_scid_cacheable_en (1 for GPU)

    // 3. Exact llcc_update_act_ctrl activate sequence (opcode=0x2, trigger=0x1)
    wr32(gLlccOr + actBase + 0x0u, 0x3u);
    settle();
    wr32(gLlccOr + actBase + 0x0u, 0x2u);
    settle();

    bool done = false;
    for (unsigned i = 0u; i < 1000u; ++i) {
        if ((rd32(gLlccAnd + actBase + 0x4u) & 0x10u) != 0u) { done = true; break; }
        IODelay(1);
    }
    bool active = false;
    if (done) {
        for (unsigned i = 0u; i < 1000u; ++i) {
            if ((rd32(gLlccOr + actBase + 0x4u) & 0x2u) == 0u) { active = true; break; }
            IODelay(1);
        }
    }
    wr32(gLlccOr + actBase + 0x8u, 0x1u); // TRP_ACT_CLEAR
    settle();
    const uint32_t stOr  = rd32(gLlccOr  + actBase + 0x4u);
    const uint32_t stAnd = rd32(gLlccAnd + actBase + 0x4u);
    __atomic_store_n(&gLlccActBusy, 0u, __ATOMIC_RELEASE);
    IOLog("OPD2515-GPU: LLCC activate SCID=%u (%u KiB, attr1=0x%x, wrEn=%u wrC=%u stl=%u) -> done=%u active=%u st=0x%x/0x%x\n",
          scid, spec.maxCapKb, spec.attr1, spec.writeScidEn ? 1u : 0u,
          spec.writeScidCacheableEn ? 1u : 0u, spec.staleEn ? 1u : 0u,
          done ? 1u : 0u, active ? 1u : 0u, stOr, stAnd);
    return done && active;
}

__attribute__((noinline))
static void llccDeactivate(uint32_t scid) {
    if (!gLlccOr || !gLlccAnd || scid >= 64u) return;
    const uint32_t actBase = (scid << 12);
    wr32(gLlccOr + actBase + 0x0u, 0x5u); // opcode=0x4 (DEACTIVATE) | trigger=0x1
    settle();
    wr32(gLlccOr + actBase + 0x0u, 0x4u);
    settle();
    for (unsigned i = 0u; i < 1000u; ++i) {
        if ((rd32(gLlccAnd + actBase + 0x4u) & 0x10u) != 0u) break;
        IODelay(1);
    }
    for (unsigned i = 0u; i < 1000u; ++i) {
        if ((rd32(gLlccOr + actBase + 0x4u) & 0x1u) == 0u) break;
        IODelay(1);
    }
    wr32(gLlccOr + actBase + 0x8u, 0x1u);
    settle();
}

__attribute__((noinline))
static void llccDumpScidRo(const char *label, uint32_t scid) {
    if (!gLlccOr || !gLlccAnd || scid >= 64u) return;
    const uint32_t actBase = (scid << 12);
    const uint32_t cfgBase = 0x41000u + scid * 0x40u;
    const uint32_t stOr  = rd32(gLlccOr  + actBase + 0x4u);
    const uint32_t stAnd = rd32(gLlccAnd + actBase + 0x4u);
    const uint32_t resW  = rd32(gLlccOr + cfgBase + 0x00u);
    const uint32_t bonW  = rd32(gLlccOr + cfgBase + 0x08u);
    const uint32_t attr1 = rd32(gLlccOr + cfgBase + 0x10u);
    const uint32_t cap3  = rd32(gLlccOr + cfgBase + 0x14u);
    const uint32_t bit = scid & 31u;
    const uint32_t woff = (scid >> 5) * 4u;
    const uint32_t wrEn = (rd32(gLlccOr + 0x42080u + woff) >> bit) & 1u;
    const uint32_t wrC  = (rd32(gLlccOr + 0x42088u + woff) >> bit) & 1u;
    const uint32_t stl  = (rd32(gLlccOr + 0x42008u + woff) >> bit) & 1u;
    const uint32_t mruU = (rd32(gLlccOr + 0x42018u + woff) >> bit) & 1u;
    const uint32_t vicP = (rd32(gLlccOr + 0x42040u + woff) >> bit) & 1u;
    sm8845_usbcon_printf(
        "[gpu]   %-7s SCID=%2u st=0x%x/0x%x res=0x%x bonus=0x%06x attr1=0x%04x cap=0x%04x wrEn=%u wrC=%u stl=%u mruU=%u vicP=%u\r\n",
        label, scid, stOr, stAnd, resW, bonW, attr1, cap3, wrEn, wrC, stl, mruU, vicP);
}

void coreProgramRegs(bool enableProtect) {
    const bool prevQuiet = gWlogQuiet;
    gWlogQuiet = true;
    const uint32_t hbb = 16u - 13u;  // UBWC 6.0 HBB=16 -> 3

    aperture(kPipeNone);
    W_G(GBIF_HALT, 0);
    (void)rdG(GBIF_HALT);
    W_G(RBBM_GBIF_HALT, 0);
    (void)rdG(RBBM_GBIF_HALT);
    W_G(RBBM_SECVID_TSB_CNTL, 0);
    wlogG64(RBBM_SECVID_TSB_TRUSTED_BASE, "RBBM_SECVID_TSB_TRUSTED_BASE", 0);
    W_G(RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
    W_G(RBBM_PERFCTR_GPU_BUSY_MASKED, 0xffffffffu);
    wlogG64(UCHE_CCHE_GC_GMEM_RANGE_MIN, "UCHE_CCHE_GC_GMEM_RANGE_MIN", kGmemRangeMin);
    wlogG64(SP_HLSQ_GC_GMEM_RANGE_MIN, "SP_HLSQ_GC_GMEM_RANGE_MIN", kGmemRangeMin);
    wlogG64(UCHE_TRAP_BASE, "UCHE_TRAP_BASE", kUcheTrapBase);
    wlogG64(UCHE_WRITE_THRU_BASE, "UCHE_WRITE_THRU_BASE", kUcheTrapBase);
    wlogG64(UCHE_CCHE_TRAP_BASE, "UCHE_CCHE_TRAP_BASE", kUcheTrapBase);
    wlogG64(UCHE_CCHE_WRITE_THRU_BASE, "UCHE_CCHE_WRITE_THRU_BASE", kUcheTrapBase);
    W_G(RBBM_PERFCTR_CNTL, 1);
    W_G(RBBM_SLICE_PERFCTR_CNTL, 1);
    wlog(gGpu + 4UL * CP_PERFCTR_CP_SEL_BASE, kGpuPhys + 4UL * CP_PERFCTR_CP_SEL_BASE, "CP_PERFCTR_CP_SEL0", 1);

    // UBWC 6.0 (live.dts qcom,ubwc-mode=6, min-access-length=0x20)
    aperture(kPipeBv);
    W_G(GRAS_NC_MODE_CNTL, hbb << 5);
    aperture(kPipeBr);
    W_G(GRAS_NC_MODE_CNTL, hbb << 5);
    W_G(RB_CCU_NC_MODE_CNTL, (1u << 6) | ((hbb >> 2) << 3) | ((hbb & 3u) << 1));
    W_G(RB_CMP_NC_MODE_CNTL, (5u << 15) | (1u << 6) | (1u << 2) | (1u << 1));
    aperture(kPipeNone);
    W_G(SP_NC_MODE_CNTL, ((hbb >> 2) << 10) | (2u << 4) | ((hbb & 3u) << 1));
    W_G(TPL1_NC_MODE_CNTL, ((hbb >> 2) << 4) | ((hbb & 3u) << 1));
    for (unsigned i = 0; i < 20; ++i) {
        wlog(gGpu + 4UL * (TPL1_BICUBIC_WEIGHTS_TABLE_BASE + i),
             kGpuPhys + 4UL * (TPL1_BICUBIC_WEIGHTS_TABLE_BASE + i), "BICUBIC", kBicubicWeights[i]);
    }
    W_G(UCHE_CLIENT_PF, (1u << 7) | 1u);

    // gen8_9_0_nonctxt_regs per pipe
    constexpr unsigned kNonCtxtCount = sizeof(kGen890NonCtxt) / sizeof(kGen890NonCtxt[0]);
    for (uint32_t pipe = kPipeNone; pipe <= kPipeDdeBv; ++pipe) {
        if (pipe == kPipeLpac) continue;
        aperture(pipe);
        for (unsigned i = 0; i < kNonCtxtCount; ++i) {
            if (kGen890NonCtxt[i].pipes & (1u << pipe)) {
                wlog(gGpu + 4UL * kGen890NonCtxt[i].reg, kGpuPhys + 4UL * kGen890NonCtxt[i].reg,
                     "nonctxt", kGen890NonCtxt[i].val);
            }
        }
    }
    aperture(kPipeNone);
    W_G(RBBM_INTERFACE_HANG_INT_CNTL, (1u << 30) | 0xcfffffu);
    W_G(RBBM_SLICE_INTERFACE_HANG_INT_CNTL, 1u << 30);

    gWlogQuiet = prevQuiet;
    if (enableProtect) coreCpProtect();

    // Wave 3B T2.2: Cold-init Alor GPU (SCID 9, 4.5 MiB) & HTW (SCID 11, 256 KiB) LLCC
    // Strictly gated by boot-arg `gpuprobe` bit 0x40 (exact gen8_start order: after CP_PROTECT, before SQE).
    if (__atomic_load_n(&gGpuLlccReq, __ATOMIC_ACQUIRE) != 0u) {
        if (llccConfigAndActivate(opd2515_power::kAlorLlccGpuSpec)) {
            const uint32_t cntl1 = opd2515_power::gen8GbifScacheCntl1(opd2515_power::kAlorLlccGpuScid);
            const uint32_t cntl0 = opd2515_power::gen8GbifScacheCntl0(opd2515_power::kAlorLlccGpuScid);
            W_G(GBIF_SCACHE_CNTL1, cntl1); // CNTL1 first
            W_G(GBIF_SCACHE_CNTL0, cntl0); // CNTL0 second (sets EN bit 8)
            __atomic_store_n(&gGpuLlccOn, 1u, __ATOMIC_RELEASE);
            IOLog("OPD2515-GPU: Alor GPU LLCC ON (SCID=9 CNTL1=0x%08x CNTL0=0x%08x)\n", cntl1, cntl0);
        }
        if (llccConfigAndActivate(opd2515_power::kAlorLlccHtwSpec)) {
            __atomic_store_n(&gGpuHtwLlccOn, 1u, __ATOMIC_RELEASE);
        }
    }

    gWlogQuiet = true;
    aperture(kPipeBr);
    W_G(RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE, 1);
    for (uint32_t pipe = kPipeBr; pipe <= kPipeDdeBv; ++pipe) {
        if (pipe == kPipeLpac) continue;
        aperture(pipe);
        W_G(CP_APRIV_CNTL_PIPE, pipe == kPipeBr ? 0x6fu : 0x0fu);
    }
    aperture(kPipeNone);
    wlogG64(CP_SQE_INSTR_BASE, "CP_SQE_INSTR_BASE", kSqeIova);
    wlogG64(CP_RB_BASE, "CP_RB_BASE", kRingIova);
    W_G(CP_RB_CNTL, 12u | (2u << 8));
    wlogG64(CP_RB_RPTR_ADDR, "CP_RB_RPTR_ADDR", kScratchIova);
    wlogG64(CP_RB_RPTR_ADDR_BV, "CP_RB_RPTR_ADDR_BV", kScratchIova + 0x40u);
    gWlogQuiet = prevQuiet;
    IOLog("OPD2515-GPU: core hw_init regs programmed (%u nonctxt, UBWC 6.0, GMEM 2432 KiB)\n", kNonCtxtCount);
}

bool zapLoad() {
    const uint8_t *img = reinterpret_cast<const uint8_t *>(reinterpret_cast<uintptr_t>(opd2515_zap_fw_image));
    if (opd2515_zap_fw_size < 52 ||
        img[0] != 0x7f || img[1] != 'E' || img[2] != 'L' || img[3] != 'F' || img[4] != 1) {
        IOLog("OPD2515-GPU: zap ELF32 invalid (size=%llu)\n", (unsigned long long)opd2515_zap_fw_size);
        return false;
    }
    uint32_t phoff = 0;
    memcpy(&phoff, img + 28, 4);
    const uint32_t phnum = img[44] | (static_cast<uint32_t>(img[45]) << 8);
    if (phnum == 0 || phnum > 16 || static_cast<uint64_t>(phoff) + 32ULL * phnum > opd2515_zap_fw_size) {
        IOLog("OPD2515-GPU: zap bad phdrs (%u @ 0x%x)\n", phnum, phoff);
        return false;
    }
    uint32_t ph[16][8] = {};
    uint32_t hash = ~0u, minAddr = ~0u, maxAddr = 0;
    for (uint32_t i = 0; i < phnum; ++i) {
        memcpy(ph[i], img + phoff + 32u * i, 32);
        if (((ph[i][6] >> 24) & 7u) == 2u) {
            hash = i;
        } else if (ph[i][0] == 1u && ph[i][5] != 0) {
            if (ph[i][3] < minAddr) minAddr = ph[i][3];
            if (ph[i][3] + ph[i][5] > maxAddr) maxAddr = ph[i][3] + ph[i][5];
            if (static_cast<uint64_t>(ph[i][1]) + ph[i][4] > opd2515_zap_fw_size || ph[i][4] > ph[i][5]) return false;
        }
    }
    maxAddr = (maxAddr + 0xfffu) & ~0xfffu;
    const uint32_t metaSize = 52u + 32u * phnum + (hash != ~0u ? ph[hash][4] : 0u);
    if (hash == ~0u || minAddr == ~0u || (maxAddr - minAddr) > kZapSize || metaSize > kZapMetaMax ||
        static_cast<uint64_t>(ph[hash][1]) + ph[hash][4] > opd2515_zap_fw_size) {
        IOLog("OPD2515-GPU: zap layout out of bounds\n");
        return false;
    }

    const uint32_t metaBytes = (metaSize + 0xfffu) & ~0xfffu;
    IOBufferMemoryDescriptor *metaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        metaBytes, kPhysMask36);
    if (!metaDesc || metaDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (metaDesc) metaDesc->release();
        return false;
    }
    uint8_t *metaVa = static_cast<uint8_t *>(metaDesc->getBytesNoCopy());
    bzero(metaVa, metaBytes);
    IOByteCount segLen = 0;
    const uint64_t metaPa = metaDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    memcpy(metaVa, img, 52u + 32u * phnum);
    memcpy(metaVa + 52u + 32u * phnum, img + ph[hash][1], ph[hash][4]);
    toMemory(reinterpret_cast<vm_offset_t>(metaVa), metaBytes);

    uint64_t answer = ~0ULL;
    // QCOM_SCM_PAS_INIT_IMAGE (svc 2 cmd 1, arginfo = 2 | (2<<6): arg0=VAL, arg1=RW_PTR)
    int32_t r = scmCall((1ULL << 30) | (2ULL << 24) | (2ULL << 8) | 1ULL,
                        2ULL | (2ULL << 6), kPasGpu, metaPa, 0, 0, &answer);
    IOLog("OPD2515-GPU: zap TZ PAS_INIT_IMAGE(13, pa=0x%llx, %u B) ret=%d ans=0x%llx\n",
          (unsigned long long)metaPa, metaSize, r, (unsigned long long)answer);
    if (r != 0 || answer != 0) {
        metaDesc->complete(kIODirectionInOut);
        metaDesc->release();
        return false;
    }

    // QCOM_SCM_PAS_MEM_SETUP (svc 2 cmd 2)
    r = scmCall((1ULL << 30) | (2ULL << 24) | (2ULL << 8) | 2ULL,
                3ULL, kPasGpu, kZapPhys, maxAddr - minAddr, 0, &answer);
    IOLog("OPD2515-GPU: zap TZ PAS_MEM_SETUP(0x%llx, 0x%x) ret=%d ans=0x%llx\n",
          (unsigned long long)kZapPhys, maxAddr - minAddr, r, (unsigned long long)answer);
    if (r != 0 || answer != 0) {
        metaDesc->complete(kIODirectionInOut);
        metaDesc->release();
        return false;
    }

    const vm_offset_t winVa = ml_io_map_unmappable(kZapPhys, kZapSize, VM_WIMG_IO);
    if (!winVa) {
        metaDesc->complete(kIODirectionInOut);
        metaDesc->release();
        return false;
    }
    volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(winVa);
    for (uint32_t at = 0; at < kZapSize; ++at) dst[at] = 0;
    for (uint32_t i = 0; i < phnum; ++i) {
        if (i == hash || ph[i][0] != 1u || ph[i][5] == 0) continue;
        for (uint32_t at = 0; at < ph[i][4]; ++at) {
            dst[(ph[i][3] - minAddr) + at] = img[ph[i][1] + at];
        }
    }
    settle();
    ml_io_unmap(winVa, kZapSize);

    // QCOM_SCM_PAS_AUTH_AND_RESET (svc 2 cmd 5)
    r = scmCall((1ULL << 30) | (2ULL << 24) | (2ULL << 8) | 5ULL, 1ULL, kPasGpu, 0, 0, 0, &answer);
    IOLog("OPD2515-GPU: zap TZ PAS_AUTH_AND_RESET(13) ret=%d ans=0x%llx\n", r, (unsigned long long)answer);
    metaDesc->complete(kIODirectionInOut);
    metaDesc->release();
    if (r != 0 || answer != 0) return false;

    gZapLoaded = true;
    IOLog("OPD2515-GPU: >>> TRUSTZONE ZAP SHADER AUTHENTICATED & RUNNING <<<\n");
    return true;
}

void ringTableSwitch(uint64_t ttbrPa, uint32_t asid) {
    ringPkt7(kCpWaitForIdle, 0);
    ringPkt7(kCpThreadControl, 1);
    ringPush(kThreadSync | kThreadBoth);
    ringPkt7(kCpSmmuTableUpdate, 4);
    ringPush(static_cast<uint32_t>(ttbrPa));
    ringPush((static_cast<uint32_t>(ttbrPa >> 32) & 0xffffu) | (asid << 16));
    ringPush(0);
    ringPush(0);  // CB 0
    ringPkt7(kCpThreadControl, 1);
    ringPush(kThreadSync | kThreadBr);
    ringPkt7(kCpEventWrite7, 1);
    ringPush(kEvCacheClean);
}

bool waitFenceIrqOrPoll(uint32_t target, uint32_t ms, bool &byIrq) {
    byIrq = false;
    const uint32_t irqsBefore = __atomic_load_n(&gIrqCount, __ATOMIC_ACQUIRE);
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
    for (;;) {
        if (gFenceView && static_cast<int32_t>(gFenceView[kFenceOff / 4u] - target) >= 0) {
            byIrq = (__atomic_load_n(&gIrqCount, __ATOMIC_ACQUIRE) != irqsBefore);
            return true;
        }
        if (mach_absolute_time() > deadline) return false;
        assert_wait_timeout(reinterpret_cast<event_t>(&gFenceEvent), THREAD_UNINT, 10, NSEC_PER_MSEC);
        (void)thread_block(THREAD_CONTINUE_NULL);
    }
}

bool perProcessSmmuSelfTest() {
    // 1. Ask TrustZone to open the CP's SMMU aperture for CB 0 (svc 0xc cmd 0x1b)
    uint64_t answer = ~0ULL;
    const int32_t r = scmCall((1ULL << 30) | (2ULL << 24) | (0xcULL << 8) | 0x1bULL,
                              4ULL, 0xffff0000ULL | 0ULL, 0xffffffffULL, 0xffffffffULL, 0xffffffffULL, &answer);
    IOLog("OPD2515-GPU: TZ set_gpu_smmu_aperture(CB0) ret=%d ans=0x%llx\n", r, (unsigned long long)answer);
    if (r != 0 || answer != 0) return false;

    // 2. Build two isolated per-process spaces (ASID 2 and ASID 3), both mapping GPU VA 0x100000000 (data)
    //    and 0x100001000 (IB) to DIFFERENT physical pages while sharing kernel 0..2 GiB (L1[0..1]).
    constexpr uint64_t kDataGpuVa = 0x100000000ULL;
    constexpr uint64_t kIbGpuVa   = 0x100001000ULL;

    struct TestSpace {
        uint32_t asid;
        IOBufferMemoryDescriptor *ptDesc;
        IOBufferMemoryDescriptor *memDesc;  // 8 KiB: +0x0000 data page, +0x1000 IB page
        uint64_t *l1, *l2, *l3;
        uint64_t l1Pa, l2Pa, l3Pa;
        volatile uint32_t *dataVa;
        volatile uint32_t *ibVa;
        uint64_t dataPa, ibPa;
    } sp[2] = {};

    bool ok = true;
    for (unsigned s = 0; s < 2 && ok; ++s) {
        sp[s].asid = 2u + s;
        sp[s].ptDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            4u * kTableBytes, kPhysMask36);
        sp[s].memDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
            2u * kTableBytes, kPhysMask36);
        if (!sp[s].ptDesc || !sp[s].memDesc ||
            sp[s].ptDesc->prepare(kIODirectionInOut) != kIOReturnSuccess ||
            sp[s].memDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            ok = false;
            break;
        }
        const vm_offset_t ptVa = reinterpret_cast<vm_offset_t>(sp[s].ptDesc->getBytesNoCopy());
        bzero(reinterpret_cast<void *>(ptVa), 4u * kTableBytes);
        IOByteCount len = 0;
        const uint64_t ptPa = sp[s].ptDesc->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
        sp[s].l1 = reinterpret_cast<uint64_t *>(ptVa);
        sp[s].l2 = reinterpret_cast<uint64_t *>(ptVa + kTableBytes);
        sp[s].l3 = reinterpret_cast<uint64_t *>(ptVa + 2u * kTableBytes);
        sp[s].l1Pa = ptPa;
        sp[s].l2Pa = ptPa + kTableBytes;
        sp[s].l3Pa = ptPa + 2u * kTableBytes;

        const vm_offset_t mVa = reinterpret_cast<vm_offset_t>(sp[s].memDesc->getBytesNoCopy());
        bzero(reinterpret_cast<void *>(mVa), 2u * kTableBytes);
        const uint64_t mPa = sp[s].memDesc->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
        sp[s].dataVa = reinterpret_cast<volatile uint32_t *>(mVa);
        sp[s].ibVa   = reinterpret_cast<volatile uint32_t *>(mVa + kTableBytes);
        sp[s].dataPa = mPa;
        sp[s].ibPa   = mPa + kTableBytes;

        // Share kernel 0..2 GiB (ring, SQE, scratch, GMU) + map 4 GiB -> dataPa & 4 GiB+4K -> ibPa
        sp[s].l1[0] = gTables[0][0];
        sp[s].l1[1] = gTables[0][1];
        sp[s].l1[(kDataGpuVa >> 30) & 0x1ffu] = sp[s].l2Pa | kPteValid;
        sp[s].l2[(kDataGpuVa >> 21) & 0x1ffu] = sp[s].l3Pa | kPteValid;
        sp[s].l3[(kDataGpuVa >> 12) & 0x1ffu] = (sp[s].dataPa & kPteAddrMask) | kPteCore | kPteValid;
        sp[s].l3[(kIbGpuVa   >> 12) & 0x1ffu] = (sp[s].ibPa   & kPteAddrMask) | kPteCore | kPteValid;
        toMemory(ptVa, 3u * kTableBytes);
    }

    if (ok) {
        uint32_t fence = 16u;
        uint32_t irqWakes = 0;
        const uint64_t t0 = mach_absolute_time();
        for (unsigned iter = 0; iter < 16 && ok; ++iter) {
            const unsigned s = iter & 1u;
            const uint32_t magic = (s == 0 ? 0xaaaa0000u : 0xbbbb0000u) | (0x0829u + iter);
            sp[s].ibVa[0] = makePkt7(kCpMemWrite, 3);
            sp[s].ibVa[1] = static_cast<uint32_t>(kDataGpuVa);
            sp[s].ibVa[2] = static_cast<uint32_t>(kDataGpuVa >> 32);
            sp[s].ibVa[3] = magic;
            toMemory(reinterpret_cast<vm_offset_t>(sp[s].ibVa), kTableBytes);

            ringTableSwitch(sp[s].l1Pa, sp[s].asid);
            ringPkt7(kCpIndirectBuffer, 3);
            ringPush(static_cast<uint32_t>(kIbGpuVa));
            ringPush(static_cast<uint32_t>(kIbGpuVa >> 32));
            ringPush(4u);
            ringPkt7(kCpWaitForIdle, 0);
            ringPkt7(kCpEventWrite7, 4);
            ringPush(kEvCacheClean | kEv7WriteEnabled | kEv7Irq);
            ringPush(kScratchIova + kFenceOff);
            ringPush(0);
            ringPush(++fence);

            toMemory(gCoreRing.va, kRingSize);
            settle();
            wr32(gGpu + 4UL * CP_RB_WPTR, gRingAt);
            ++gWriteCount;

            bool byIrq = false;
            if (!waitFenceIrqOrPoll(fence, 2000, byIrq) || coreFaulted("per-process submit")) {
                IOLog("OPD2515-GPU: per-process iter %u (ASID %u) FAILED\n", iter, sp[s].asid);
                coreDumpState("per-process");
                ok = false;
                break;
            }
            if (byIrq) ++irqWakes;
            toMemory(reinterpret_cast<vm_offset_t>(sp[s].dataVa), kTableBytes);
            if (sp[s].dataVa[0] != magic) {
                IOLog("OPD2515-GPU: per-process iter %u mismatch: got=0x%x expect=0x%x\n",
                      iter, sp[s].dataVa[0], magic);
                ok = false;
                break;
            }
        }
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        if (ok) {
            toMemory(reinterpret_cast<vm_offset_t>(sp[0].dataVa), kTableBytes);
            toMemory(reinterpret_cast<vm_offset_t>(sp[1].dataVa), kTableBytes);
            const bool isolated = (sp[0].dataVa[0] == (0xaaaa0000u | (0x0829u + 14u))) &&
                                  (sp[1].dataVa[0] == (0xbbbb0000u | (0x0829u + 15u)));
            IOLog("OPD2515-GPU: >>> PER-PROCESS SMMU 16x ALTERNATING %s <<< (%llu us, irq_wakes=%u/16, sp0=0x%08x sp1=0x%08x)\n",
                  isolated ? "ISOLATED & PASSED" : "ISOLATION MISMATCH",
                  (unsigned long long)(ns / 1000ULL), irqWakes, sp[0].dataVa[0], sp[1].dataVa[0]);
            ok = isolated;
        }

        // Switch CP back to kernel ASID 0 before unmapping & freeing per-process tables!
        ringTableSwitch(gTablePa[0], 0);
        if (!ringRun("CP_SMMU_TABLE_UPDATE back to kernel ASID 0")) ok = false;

        // Exercise per-ASID TLBIVA unmap on Space 0
        sp[0].l3[(kDataGpuVa >> 12) & 0x1ffu] = 0;
        toMemory(reinterpret_cast<vm_offset_t>(&sp[0].l3[(kDataGpuVa >> 12) & 0x1ffu]), 8);
        if (!cb0TlbInvPageAsid(kDataGpuVa, sp[0].asid)) {
            IOLog("OPD2515-GPU: per-ASID TLBIVA sync failed\n");
            ok = false;
        }
    }

    for (unsigned s = 0; s < 2; ++s) {
        if (sp[s].memDesc) { sp[s].memDesc->complete(kIODirectionInOut); sp[s].memDesc->release(); }
        if (sp[s].ptDesc)  { sp[s].ptDesc->complete(kIODirectionInOut);  sp[s].ptDesc->release();  }
    }
    return ok;
}

__attribute__((noinline))
bool coreUp(unsigned level) {
    const uint8_t *sqeImg = reinterpret_cast<const uint8_t *>(reinterpret_cast<uintptr_t>(opd2515_sqe_fw_image));
    if (opd2515_sqe_fw_size < 8 || (opd2515_sqe_fw_size - 4) > kSqeSize) {
        IOLog("OPD2515-GPU: gen80900_sqe.fw invalid size %llu\n", (unsigned long long)opd2515_sqe_fw_size);
        return false;
    }
    uint32_t sqeVer = 0;
    memcpy(&sqeVer, sqeImg + 4, 4);
    IOLog("OPD2515-GPU: gen80900_sqe.fw %llu B (ver=0x%x)\n", (unsigned long long)opd2515_sqe_fw_size, sqeVer);
    memcpy(reinterpret_cast<void *>(gCoreSqe.va), sqeImg + 4, opd2515_sqe_fw_size - 4);
    toMemory(gCoreSqe.va, kSqeSize);

    gFenceView = reinterpret_cast<volatile uint32_t *>(ml_io_map_unmappable(gCoreScratch.pa0, kScratchSize, VM_WIMG_WCOMB));
    if (!gFenceView) return false;
    gRingView = reinterpret_cast<volatile uint32_t *>(ml_io_map_unmappable(gCoreRing.pa0, kRingSize, VM_WIMG_WCOMB));
    if (!gRingView) return false;

    if (!coreOobGet()) return false;
    if (!coreSmmuOn()) return false;

    const bool stage5 = (level >= 5);
    coreProgramRegs(stage5);
    if (coreFaulted("hw_init")) return false;

    gCoreSqeOn = true;
    W_G(CP_SQE_CNTL, 1);
    IOSleep(20);
    IOLog("OPD2515-GPU: SQE started (st=0x%x int0=0x%x rptr=%u)\n",
          rdG(RBBM_STATUS), rdG(RBBM_INT_0_STATUS), rdG(CP_RB_RPTR));

    gRingAt = 0;
    ringPkt7(kCpThreadControl, 1);
    ringPush(1u << 27);
    ringPkt7(kCpMeInit, 7);
    ringPush((1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8));
    ringPush(0x00000003u);
    ringPush(0x20000000u);
    ringPush(0x00000002u);
    ringPush(kPwrupIova);
    ringPush(0u);
    ringPush(1u << 31);
    if (!ringRun("CP_ME_INIT")) return false;
    IOLog("OPD2515-GPU: >>> COMMAND PROCESSOR RUNNING (CP_ME_INIT OK) <<<\n");

    if (!zapLoad()) return false;
    ringPkt7(kCpSetSecureMode, 1);
    ringPush(0u);
    if (!ringRun("CP_SET_SECURE_MODE 0")) return false;
    aperture(kPipeBr);
    W_G(RB_GC_GMEM_PROTECT, kGmemProtectA829);
    aperture(kPipeNone);
    IOLog("OPD2515-GPU: >>> OUT OF SECURE MODE (GMEM protect=0x%08x / 2432 KiB) <<<\n", kGmemProtectA829);

    if (stage5) {
        (void)coreHwClockGating();
        coreIrqOn();
        coreFillPwrupList();
    }

    // First fence: CP_NOP + CP_MEM_WRITE + CP_EVENT_WRITE7
    gFenceView[kTest1Off / 4u] = 0;
    gFenceView[kFenceOff / 4u] = 0;
    settle();
    ringPkt7(kCpNop, 0);
    ringPkt7(kCpMemWrite, 3);
    ringPush(kScratchIova + kTest1Off);
    ringPush(0u);
    ringPush(kTest1Val);
    ringPkt7(kCpWaitForIdle, 0);
    ringPkt7(kCpEventWrite7, 4);
    ringPush(kEvCacheClean | kEv7WriteEnabled);
    ringPush(kScratchIova + kFenceOff);
    ringPush(0u);
    ringPush(1u);
    if (!ringRun("first fence (CP_MEM_WRITE + CP_EVENT_WRITE7)")) return false;
    for (int i = 0; i < 100 && gFenceView[kFenceOff / 4u] != 1u; ++i) IOSleep(1);
    if (gFenceView[kTest1Off / 4u] != kTest1Val || gFenceView[kFenceOff / 4u] != 1u) {
        IOLog("OPD2515-GPU: first fence mismatch: word=0x%x fence=0x%x\n",
              gFenceView[kTest1Off / 4u], gFenceView[kFenceOff / 4u]);
        coreDumpState("fence1");
        return false;
    }
    IOLog("OPD2515-GPU: >>> FIRST FENCE BACK! word=0x%08x fence=%u rptr_shadow=%u <<<\n",
          gFenceView[kTest1Off / 4u], gFenceView[kFenceOff / 4u], gFenceView[0]);

    if (stage5) {
        volatile uint32_t *ib = reinterpret_cast<volatile uint32_t *>(gCoreIb.va);
        ib[0] = makePkt7(kCpMemWrite, 3);
        ib[1] = kScratchIova + kTest2Off;
        ib[2] = 0u;
        ib[3] = kTest2Val;
        toMemory(gCoreIb.va, kIbSize);
        gFenceView[kTest2Off / 4u] = 0;
        settle();

        ringPkt7(kCpIndirectBuffer, 3);
        ringPush(kIbIova);
        ringPush(0u);
        ringPush(4u);
        ringPkt7(kCpWaitForIdle, 0);
        ringPkt7(kCpEventWrite7, 4);
        ringPush(kEvCacheClean | kEv7WriteEnabled | kEv7Irq);
        ringPush(kScratchIova + kFenceOff);
        ringPush(0u);
        ringPush(2u);
        toMemory(gCoreRing.va, kRingSize);
        settle();
        wr32(gGpu + 4UL * CP_RB_WPTR, gRingAt);
        ++gWriteCount;

        bool byIrq = false;
        if (!waitFenceIrqOrPoll(2u, 2000, byIrq) || gFenceView[kTest2Off / 4u] != kTest2Val) {
            IOLog("OPD2515-GPU: IB fence 2 FAILED (word=0x%x fence=%u irqs=%u)\n",
                  gFenceView[kTest2Off / 4u], gFenceView[kFenceOff / 4u], gIrqCount);
            coreDumpState("ib");
            return false;
        }
        IOLog("OPD2515-GPU: >>> INDIRECT BUFFER + SPI 300 IRQ OK! word=0x%08x fence=%u by_irq=%u irqs=%u st=0x%x <<<\n",
              gFenceView[kTest2Off / 4u], gFenceView[kFenceOff / 4u], byIrq ? 1u : 0u, gIrqCount, gIrqStatus);

        if (!coreUnmapKernelPage(kIbIova)) {
            IOLog("OPD2515-GPU: per-page TLBIVA unmap failed\n");
            return false;
        }
        IOLog("OPD2515-GPU: kernel IB page 0x%x unmapped + TLBIVA synced\n", kIbIova);
    }

    if (level >= 6) {
        if (!perProcessSmmuSelfTest()) return false;
    }
    return true;
}

void coreDown() {
    if (!gCoreOob && gCoreSqeOn && gmuReadable()) {
        (void)coreOobGet();
    }
    coreIrqOff();
    if (gCoreSqeOn && gmuReadable() && (rdG(GMU_PWR_CLK_STATUS) & 3u) == 0) {
        IOLog("OPD2515-GPU: core down (GBIF halt + SQE off)\n");
        W_G(GBIF_HALT, kGbifClientHalt);
        (void)waitBits(gGpu + 4UL * GBIF_HALT_ACK, kGbifClientHalt, kGbifClientHalt, 100000);
        W_G(GBIF_HALT, kGbifArbHalt);
        (void)waitBits(gGpu + 4UL * GBIF_HALT_ACK, kGbifArbHalt, kGbifArbHalt, 100000);
        W_G(GBIF_HALT, 0);
        W_G(CP_SQE_CNTL, 0);
    }
    if (__atomic_exchange_n(&gGpuLlccOn, 0u, __ATOMIC_ACQ_REL) != 0u) {
        if (gGpu && gmuReadable()) {
            W_G(GBIF_SCACHE_CNTL0, 0u);
            W_G(GBIF_SCACHE_CNTL1, 0u);
        }
        llccDeactivate(opd2515_power::kAlorLlccGpuScid);
    }
    if (__atomic_exchange_n(&gGpuHtwLlccOn, 0u, __ATOMIC_ACQ_REL) != 0u) {
        llccDeactivate(opd2515_power::kAlorLlccGpuHtwScid);
    }
    // NEVER deactivate CPUSS SCID=1 while CPUs are live (matches stock llcc-qcom.ko qcom_llcc_remove).
    gCoreSqeOn = false;
    if (gZapLoaded) {
        uint64_t answer = 0;
        const int32_t r = scmCall((1ULL << 30) | (2ULL << 24) | (2ULL << 8) | 6ULL, 1ULL, kPasGpu, 0, 0, 0, &answer);
        IOLog("OPD2515-GPU: zap TZ PAS_SHUTDOWN(13) ret=%d ans=0x%llx\n", r, (unsigned long long)answer);
        gZapLoaded = false;
    }
    if (gCoreOob && gmuReadable()) {
        W_G(GMU_HOST2GMU_INTR_SET, kOobGpuClear);
    }
    gCoreOob = false;
    if (gRingView) {
        ml_io_unmap(reinterpret_cast<vm_offset_t>(gRingView), kRingSize);
        gRingView = nullptr;
    }
    if (gFenceView) {
        ml_io_unmap(reinterpret_cast<vm_offset_t>(gFenceView), kScratchSize);
        gFenceView = nullptr;
    }
}

volatile uint32_t gCcLive = 0u;
uint32_t gCcProbeK[4] = { 0u, 0u, 0u, 0u };

// Self-proving Adreno 829 CB0 hardware IO-coherency probe (mirrors hakios_iceland_gpu.c cc_probe):
// Verifies CPU VA is hardware WB-RWA via AT S1E1R (PAR_EL1 == 0xff), then submits CP_MEMCPY on
// non-shareable non-cacheable (control) vs write-back inner-shareable (kPteCoreWb) pages.
// Enables gCcLive = 7 (owned BOs coherent + RO/RW imports hardware-snooped) ONLY when hardware snooping is proven.
__attribute__((noinline))
__attribute__((noinline))
void gpuCcProbe() {
    uint32_t ccArg = 2u;
    (void)PE_parse_boot_argn("iceagx_cc", &ccArg, sizeof(ccArg));
    if (ccArg < 2u) {
        __atomic_store_n(&gCcLive, 0u, __ATOMIC_RELEASE);
        IOLog("OPD2515-GPU: cc_probe skipped (iceagx_cc=%u)\n", ccArg);
        return;
    }

    constexpr uint64_t kCcIova   = kWindowBase + 0x800000ULL;
    constexpr uint64_t kCcIbIova = kCcIova + 0x200000ULL;
    constexpr uint32_t kCcTries  = 3u;
    constexpr uint32_t kCcDw     = 25u;
    constexpr uint64_t kPteCoreNoSnoop = kPteCore & ~(3ULL << 8); // SH=0 (Non-Shareable), AttrIndx=0 (NC)

    IOBufferMemoryDescriptor *setDesc[2] = { nullptr, nullptr };
    IOBufferMemoryDescriptor *ibDesc = nullptr;
    vm_offset_t setVa[2] = { 0, 0 };
    vm_offset_t ibVa = 0;
    uint32_t sp = ~0u;
    uint32_t k[4] = { 0u, 0u, 0u, 0u };
    uint32_t tries = 0u;
    uint32_t parAttr = 0u;
    bool parOk = false;
    const char *stop = nullptr;
    bool pass = false;
    bool kept = false;
    const char *mode = "FAIL";

    const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                              static_cast<IOOptionBits>(kIOMemoryMapperNone);
    for (unsigned s = 0; s < 2u; ++s) {
        setDesc[s] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, opts, 4u * kTableBytes, kPhysMask36);
        if (!setDesc[s] || setDesc[s]->prepare() != kIOReturnSuccess) {
            stop = "no set mem";
            goto out;
        }
        setVa[s] = reinterpret_cast<vm_offset_t>(setDesc[s]->getBytesNoCopy());
        bzero(reinterpret_cast<void *>(setVa[s]), 4u * kTableBytes);
    }
    // Verify via ARM64 hardware AT S1E1R that setVa[0] is mapped Normal Write-Back RWA (MAIR 0xff) on CPU.
    {
        const boolean_t prevIrq = ml_set_interrupts_enabled(FALSE);
        uint64_t par = 1ULL;
        __asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(setVa[0]) : "memory");
        ml_set_interrupts_enabled(prevIrq);
        parOk = ((par & 1ULL) == 0ULL);
        parAttr = static_cast<uint32_t>((par >> 56) & 0xffu);
    }
    ibDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, opts, kTableBytes, kPhysMask36);
    if (!ibDesc || ibDesc->prepare() != kIOReturnSuccess) {
        stop = "no ib mem";
        goto out;
    }
    ibVa = reinterpret_cast<vm_offset_t>(ibDesc->getBytesNoCopy());
    bzero(reinterpret_cast<void *>(ibVa), kTableBytes);

    if (opd2515_gpu_space_create(&sp) != 0) {
        sp = ~0u;
        stop = "no space";
        goto out;
    }

    for (uint32_t a = 0; a < kCcTries && !stop; ++a) {
        volatile uint32_t *ib = reinterpret_cast<volatile uint32_t *>(ibVa + 256u * a);
        uint32_t n = 0;
        for (uint32_t s = 0; s < 2u && !stop; ++s) {
            const uint64_t base = kCcIova + 0x40000ULL * a + 0x10000ULL * s;
            const uint64_t pteAttr = (s == 1u) ? kPteCoreWb : kPteCoreNoSnoop;
            for (uint32_t pg = 0; pg < 4u && !stop; ++pg) {
                IOByteCount segLen = 0;
                const uint64_t pa = setDesc[s]->getPhysicalSegment(pg * kTableBytes, &segLen, kIOMemoryMapperNone);
                if (!pa || gpuAgxMapAttr(sp, base + 4096ULL * pg, &pa, 1u, (pg == 0u || pg == 2u), pteAttr) != 0) {
                    stop = "map refused";
                }
            }
            for (uint32_t pg = 0; pg < 4u; pg += 2u) {
                ib[n++] = makePkt7(kCpMemcpy, 5u);
                ib[n++] = 1024u;
                ib[n++] = static_cast<uint32_t>(base + 4096ULL * pg);
                ib[n++] = static_cast<uint32_t>((base + 4096ULL * pg) >> 32);
                ib[n++] = static_cast<uint32_t>(base + 4096ULL * (pg + 1u));
                ib[n++] = static_cast<uint32_t>((base + 4096ULL * (pg + 1u)) >> 32);
            }
        }
        ib[n++] = makePkt7(kCpWaitMemWrites, 0u);
    }
    if (!stop) {
        IOByteCount segLen = 0;
        const uint64_t ibPa = ibDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (!ibPa || opd2515_gpu_agx_map_cc(sp, kCcIbIova, &ibPa, 1u, true, false) != 0) {
            stop = "ib map refused";
        }
    }
    toMemory(ibVa, kTableBytes);

    for (uint32_t a = 0; a < kCcTries && !stop && !pass; ++a) {
        const uint32_t salt = 0x12500000u + 0x100000u * a;
        const uint64_t reqIb = kCcIbIova + 256u * a;
        uint32_t reqDw = kCcDw;
        uint32_t f = 0;

        tries = a + 1u;
        for (uint32_t s = 0; s < 2u; ++s) {
            volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(setVa[s]);
            for (uint32_t j = 0; j < 1024u; ++j) {
                p[j]          = salt + j;
                p[1024u + j]  = 0u;
                p[2048u + j]  = salt + 0x4000u + j;
                p[3072u + j]  = 0u;
            }
            toMemory(setVa[s], 4u * kTableBytes);
        }
        // Dirty 64 cache lines in page 0 (for GPU read test) and populate CPU cache for page 3 (for GPU write test).
        for (uint32_t line = 0; line < 64u; ++line) {
            const uint32_t j = ((line * 17u + a) % 64u) * 16u;
            for (uint32_t s = 0; s < 2u; ++s) {
                volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(setVa[s]);
                p[j] = p[j] + 0x2000u;
                (void)p[3072u + j];
            }
        }
        __asm__ volatile("dsb sy" ::: "memory");
        if (opd2515_gpu_agx_submit(sp, &reqIb, &reqDw, 1u, &f) != 0) {
            stop = "submit refused";
            break;
        }
        if (opd2515_gpu_wait(f, 500u) != 0) {
            stop = "fence timeout 500ms";
            kept = true;
            break;
        }
        k[0] = k[1] = k[2] = k[3] = 0u;
        for (uint32_t s = 0; s < 2u; ++s) {
            volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(setVa[s]);
            for (uint32_t j = 0; j < 1024u; ++j) {
                k[2u + s] += (p[3072u + j] == salt + 0x4000u + j) ? 1u : 0u;
            }
            toMemory(setVa[s] + kTableBytes, kTableBytes);
            for (uint32_t j = 0; j < 1024u; j += 16u) {
                k[s] += (p[1024u + j] == (s == 0u ? (salt + j) : (salt + 0x2000u + j))) ? 1u : 0u;
            }
        }
        const bool cpuIsWb = (parOk && parAttr == 0xffu);
        const bool wbSnoops = (k[1] == 64u && k[3] == 1024u);
        const bool ctrlSplit = (k[0] >= 48u && k[2] <= 256u);
        const bool hwAlways = (k[0] == 0u && k[2] == 1024u);
        if (cpuIsWb && wbSnoops && (ctrlSplit || hwAlways)) {
            pass = true;
            mode = ctrlSplit ? "PASS(split)" : "PASS(hw_always)";
        }
    }

out:
    if (!kept) {
        if (sp != ~0u) opd2515_gpu_space_destroy(sp);
        for (unsigned s = 0; s < 2u; ++s) {
            if (setDesc[s]) {
                if (setVa[s]) toMemory(setVa[s], 4u * kTableBytes);
                setDesc[s]->complete();
                setDesc[s]->release();
            }
        }
        if (ibDesc) {
            ibDesc->complete();
            ibDesc->release();
        }
    }
    for (unsigned i = 0; i < 4u; ++i) gCcProbeK[i] = k[i];
    const uint32_t live = pass ? 7u : 0u;
    __atomic_store_n(&gCcLive, live, __ATOMIC_RELEASE);
    IOLog("OPD2515-GPU: cc_probe try=%u/%u par=0x%02x(ok=%u) read(ctrl=%u/64 wb=%u/64) write(ctrl=%u/1024 wb=%u/1024) -> %s (cc_live=%u)\n",
          tries, kCcTries, parAttr, parOk ? 1u : 0u, k[0], k[1], k[2], k[3], stop ? stop : mode, live);
    sm8845_usbcon_printf("\r\n[gpu] cc_probe: %s (try=%u par=0x%02x k=%u/%u/%u/%u cc_live=%u)\r\n",
                         stop ? stop : mode, tries, parAttr, k[0], k[1], k[2], k[3], live);
}

void runGpuProbe(void *arg, wait_result_t) {
    const unsigned rawLevel = static_cast<unsigned>(reinterpret_cast<uintptr_t>(arg));
    const unsigned mode     = rawLevel & 0xfu;
    const unsigned flags    = rawLevel & ~0xfu;
    __atomic_store_n(&gGpuAcdReq, (flags & kGpuProbeFlagAcd) ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuActlrTarget, (flags & kGpuProbeFlagActlr) ? kActlrAdrenoStock : kActlrAdrenoGmu, __ATOMIC_RELEASE);
    __atomic_store_n(&gGpuLlccReq, (flags & kGpuProbeFlagLlcc) ? 1u : 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gCpuLlccReq, (flags & kGpuProbeFlagCpuLlcc) ? 1u : 0u, __ATOMIC_RELEASE);

    // Give root/SystemOS/App mountroot time to settle cleanly before bringing up the GMU.
    if (mode >= 2) IOSleep(4500);

    IOLog("OPD2515-GPU: === Stage 4 probe start (gpuprobe=0x%x mode=%u acd=%u actlr=0x%x llcc=%u cpullcc=%u) ===\n",
          rawLevel, mode, __atomic_load_n(&gGpuAcdReq, __ATOMIC_ACQUIRE),
          __atomic_load_n(&gGpuActlrTarget, __ATOMIC_ACQUIRE),
          __atomic_load_n(&gGpuLlccReq, __ATOMIC_ACQUIRE),
          __atomic_load_n(&gCpuLlccReq, __ATOMIC_ACQUIRE));
    gScmLock = IOLockAlloc();
    gGcc = ml_io_map_unmappable(kGccPhys, kGccSize, VM_WIMG_IO);
    gGpu = ml_io_map_unmappable(kGpuPhys, kGpuSize, VM_WIMG_IO);
    gSmmu = ml_io_map_unmappable(kSmmuPhys, kSmmuSize, VM_WIMG_IO);
    gCmdDbVa = ml_io_map_unmappable(kCmdDbPhys, kCmdDbSize, VM_WIMG_WCOMB);
    gCmdDb = reinterpret_cast<const volatile uint8_t *>(gCmdDbVa);
    gLlcc0   = ml_io_map_unmappable(kLlcc0Phys,        kLlccMapSize, VM_WIMG_IO);
    gLlccOr  = ml_io_map_unmappable(kLlccBcastOrPhys,  kLlccMapSize, VM_WIMG_IO);
    gLlccAnd = ml_io_map_unmappable(kLlccBcastAndPhys, kLlccMapSize, VM_WIMG_IO);

    // Wave 4 T4.1: Optional boot-arg activation of Alor CPUSS SCID=1 (4.5 MiB LLCC, no GPU/GMU dependency).
    if (__atomic_load_n(&gCpuLlccReq, __ATOMIC_ACQUIRE) != 0u && gLlcc0 && gLlccOr && gLlccAnd) {
        if (llccConfigAndActivate(opd2515_power::kAlorLlccCpussSpec)) {
            __atomic_store_n(&gCpuLlccOn, 1u, __ATOMIC_RELEASE);
        }
    }

    if (!gGcc || !gGpu || !gSmmu || !gCmdDbVa) {
        IOLog("OPD2515-GPU: MMIO map failed (gcc=%p gpu=%p smmu=%p cmddb=%p)\n",
              (void *)gGcc, (void *)gGpu, (void *)gSmmu, (void *)gCmdDbVa);
        goto cleanup_maps;
    }

    // Step 1: Always start with pure read-only survey + FW & HFI table verification
    takeSnapshot(gFound, false);
    {
        const bool fwOk = fwCheck();
        const bool tblOk = buildHfiTables();
        if (mode < 2) {
            IOLog("OPD2515-GPU: Stage 4.1 RO survey complete (writes=%u fw=%u tables=%u)\n",
                  gWriteCount, fwOk ? 1u : 0u, tblOk ? 1u : 0u);
            goto cleanup_maps;
        }
        if (!fwOk || !tblOk) {
            IOLog("OPD2515-GPU: prerequisites missing (fw=%u tables=%u); stopping before any write\n",
                  fwOk ? 1u : 0u, tblOk ? 1u : 0u);
            goto cleanup_maps;
        }
    }

    // Step 2: Stage 4.2 (GMU/HFI/OOB) + Stage 4.3 (3D Core) + Stage 4.4 (Persistent Service)
    {
        uint32_t oppSpeed = (mode >= 7) ? 5u : 1u;
        (void)PE_parse_boot_argn("gpu-opp", &oppSpeed, sizeof(oppSpeed));
        if (gNumGpu > 1) {
            if (oppSpeed < 1u) oppSpeed = 1u;
            if (oppSpeed >= gNumGpu) oppSpeed = gNumGpu - 1u;
        } else {
            oppSpeed = 1u;
        }

        // T-4.1a: Send AOP QMP ACD state strictly BEFORE enabling CX GDSC (`powerUp()`).
        // If QMP fails, abort ACD cleanly to avoid GFX voltage-margin desync.
        if (__atomic_load_n(&gGpuAcdReq, __ATOMIC_ACQUIRE) != 0u) {
            const bool qmpOk = sendAopAcdQmp(true);
            __atomic_store_n(&gGpuAcdQmpOk, qmpOk ? 1u : 0u, __ATOMIC_RELEASE);
        }

        bool ok = false;
        const bool gmuMemOk = gmuMemoryMake();
        const bool pwrOk    = gmuMemOk && powerUp();
        const bool smmuOk   = pwrOk && smmuContextOn();
        const bool gmuOk    = smmuOk && gmuUp(oppSpeed);
        if (!gmuOk) {
            sm8845_usbcon_printf("\r\n[gpu] bringup FAILED (mem=%u pwr=%u smmu=%u gmu=%u chip=0x%08x)\r\n",
                                 gmuMemOk ? 1u : 0u, pwrOk ? 1u : 0u, smmuOk ? 1u : 0u, gmuOk ? 1u : 0u, gChipId);
        }
        if (gmuOk) {
            ok = (mode >= 4) ? coreUp(mode) : true;
            if (!ok) {
                sm8845_usbcon_printf("\r\n[gpu] coreUp FAILED (mode=%u chip=0x%08x)\r\n", mode, gChipId);
            }
            if (ok && mode >= 7) {
                gFixedGpuOpp = oppSpeed;
                gSubmitLock = IOLockAlloc();
                gSpaceLock = IOLockAlloc();
                gHfiLock = IOLockAlloc();
                gSpaces = static_cast<GpuSpace *>(IOMallocZero(sizeof(GpuSpace) * kMaxSpaces));
                if (gSubmitLock && gSpaceLock && gHfiLock && gSpaces) {
                    gLastFence = gFenceView ? gFenceView[kFenceOff / 4u] : 32u;
                    gCurSpace = kSpaceKernel;
                    __atomic_store_n(&gApertureOk, true, __ATOMIC_RELEASE);
                    __atomic_store_n(&gApiUp, true, __ATOMIC_RELEASE);
                    statPublish();
                    gpuCcProbe();
                    IOLog("OPD2515-GPU: === Stage 4.4 PERSISTENT SERVICE LIVE (chip=0x%08x opp=%u/%uMHz fence=%u cc=%u) ===\n",
                          gChipId, oppSpeed, gGpuMhz[oppSpeed], gLastFence, __atomic_load_n(&gCcLive, __ATOMIC_ACQUIRE));
                    sm8845_usbcon_printf("\r\n[gpu] Stage 4.4 LIVE (chip=0x%08x opp=%u/%uMHz cc=%u)\r\n",
                                         gChipId, oppSpeed, gGpuMhz[oppSpeed], __atomic_load_n(&gCcLive, __ATOMIC_ACQUIRE));
                    (void)opd2515_agx_publish("opd2515-a829");

                    // Stay alive permanently serving AGXAccelerator; also runs hot-toggle GPU DCVS (16ms) & 2s watchdog.
                    uint32_t lastLoggedFsr = 0;
                    uint32_t stallTicks = 0;
                    uint32_t stallFence = 0;
                    uint32_t ipsPoll = 0;
                    uint64_t lastWatchAbs = mach_absolute_time();
                    for (;;) {
                        const bool wantDcvs = (__atomic_load_n(&gGpuDcvsWant, __ATOMIC_ACQUIRE) != 0u);
                        const bool isDcvs   = (__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) != 0u);
                        if (wantDcvs && !isDcvs) gpuDcvsEnable();
                        else if (!wantDcvs && isDcvs) gpuDcvsDisable("cmd");

                        const uint32_t waitMs = (__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) != 0u ||
                                                 __atomic_load_n(&gGpuIfpcOn, __ATOMIC_ACQUIRE) != 0u ||
                                                 __atomic_load_n(&gGpuIfpcWant, __ATOMIC_ACQUIRE) != 0u) ? 16u : 2000u;
                        assert_wait_timeout(reinterpret_cast<event_t>(&gGpuDcvsEvt), THREAD_UNINT, waitMs, NSEC_PER_MSEC);
                        (void)thread_block(THREAD_CONTINUE_NULL);
                        if (!__atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE)) break;

                        if (__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) != 0u) {
                            gpuDcvsTick();
                        }
                        if (__atomic_load_n(&gGpuIfpcOn, __ATOMIC_ACQUIRE) != 0u ||
                            __atomic_load_n(&gGpuIfpcWant, __ATOMIC_ACQUIRE) != 0u) {
                            gpuIfpcTick();
                        }

                        uint64_t nowAbs = mach_absolute_time(), watchNs = 0ULL;
                        if (nowAbs > lastWatchAbs) absolutetime_to_nanoseconds(nowAbs - lastWatchAbs, &watchNs);
                        if (watchNs < 2000ULL * NSEC_PER_MSEC) continue;
                        lastWatchAbs = nowAbs;

                        if ((++ipsPoll % 5u) == 0u) {
                            (void)opd2515_dump_ws_crash(0);
                        }
                        const uint32_t fsr = smmuReadable() ? rd32(gSmmu + smmuCb(0) + kCbFsr) : 0u;
                        if ((fsr & kFsrAll) && fsr != lastLoggedFsr) {
                            lastLoggedFsr = fsr;
                            sm8845_usbcon_printf(
                                "\r\n[gpu] CORE SMMU FAULT (live): fsr=0x%x far=0x%x%08x fsynr0=0x%x curSpace=%u\r\n",
                                fsr, rd32(gSmmu + smmuCb(0) + kCbFar + 4),
                                rd32(gSmmu + smmuCb(0) + kCbFar), rd32(gSmmu + smmuCb(0) + kCbFsynr0), gCurSpace);
                            wr32(gSmmu + smmuCb(0) + kCbFsr, fsr);
                        }
                        const uint32_t issued = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
                        const uint32_t retired = gFenceView ? gFenceView[kFenceOff / 4u] : 0u;
                        if (issued != retired) {
                            if (retired == stallFence) {
                                if (++stallTicks == 5u) {
                                    const bool gxOnW = (gGpu && gmuReadable()) && ((rdG(GMU_PWR_CLK_STATUS) & 3u) == 0u) && gCoreOob;
                                    const uint32_t rptrW = gxOnW ? rdG(CP_RB_RPTR) : (gFenceView ? (gFenceView[0] & (kRingWords - 1u)) : 0u);
                                    const uint32_t wptrW = gxOnW ? rdG(CP_RB_WPTR) : gRingAt;
                                    const uint32_t rbbmW = gxOnW ? rdG(RBBM_STATUS) : 0u;
                                    const uint32_t int0W = gxOnW ? rdG(RBBM_INT_0_STATUS) : 0u;
                                    const uint32_t cpIntW = gxOnW ? rdG(CP_INTERRUPT_STATUS_GLOBAL) : 0u;
                                    sm8845_usbcon_printf(
                                        "\r\n[gpu] WATCHDOG STALL >10s: issued=%u retired=%u irqs=%u gx=%u oob=%u rptr=%u wptr=%u rbbm=0x%x int0=0x%x cpInt=0x%x fsr=0x%x curSpace=%u\r\n",
                                        issued, retired, gIrqCount, gxOnW ? 1u : 0u, gCoreOob ? 1u : 0u,
                                        rptrW, wptrW, rbbmW, int0W, cpIntW, fsr, gCurSpace);
                                    if (gxOnW) coreDumpState("watchdog");
                                }
                            } else {
                                stallFence = retired;
                                stallTicks = 0;
                            }
                        } else {
                            stallTicks = 0;
                        }
                    }
                }
            }
            if (ok && mode < 4) {
                for (unsigned s = 1; s <= 3; ++s) {
                    IOSleep(1000);
                    uint32_t unused = 0;
                    IOLog("OPD2515-GPU: hold %u/3s: init=0x%x hfi=0x%x rpmh=0x%x busy=0x%x pwr=0x%x rscc=0x%x ao=0x%x\n",
                          s, rdG(GMU_CM3_FW_INIT_RESULT), rdG(GMU_HFI_CTRL_STATUS),
                          rdG(GPU_GMU_CX_GMU_RPMH_POWER_STATE), rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS),
                          rdG(GMU_PWR_CLK_STATUS), rdRscc(GPU_RSCC_RSC_STATUS0_DRV0), rdG(GMU_ALWAYS_ON_COUNTER_L));
                    (void)hfiReceive(2, ~0u, &unused);
                    (void)smmuFaulted("hold");
                }
            }
        }

        // Always unwind cleanly in exact reverse order
        coreDown();
        if (gmuReadable()) {
            if (ok && mode >= 3) {
                (void)gmuShutdownClean();
            } else if (gGmuStarted || gOobSet) {
                gmuForceOff();
            }
            gxCheck();
        }
        if (gHfi) {
            ml_io_unmap(reinterpret_cast<vm_offset_t>(gHfi), kHfiSize);
            gHfi = nullptr;
        }
        coreSmmuOff();
        smmuContextOff();
        powerBack();
        if (__atomic_load_n(&gGpuAcdQmpOk, __ATOMIC_ACQUIRE) != 0u) {
            (void)sendAopAcdQmp(false);
            __atomic_store_n(&gGpuAcdQmpOk, 0u, __ATOMIC_RELEASE);
        }
        gmuMemoryFree();

        takeSnapshot(gAfter, true);
        const uint32_t diffs = compareSnapshots(gFound, gAfter);
        IOLog("OPD2515-GPU: === Stage 4.%u %s (mode=%u chip_id=0x%08x writes=%u post_diffs=%u) ===\n",
              mode >= 4 ? 3u : 2u, ok ? "PASSED" : "FAILED", mode, gChipId, gWriteCount, diffs);
    }

cleanup_maps:
    if (gLlccAnd) { ml_io_unmap(gLlccAnd, kLlccMapSize); gLlccAnd = 0; }
    if (gLlccOr)  { ml_io_unmap(gLlccOr,  kLlccMapSize); gLlccOr  = 0; }
    if (gLlcc0)   { ml_io_unmap(gLlcc0,   kLlccMapSize); gLlcc0   = 0; }
    if (gCmdDbVa) { ml_io_unmap(gCmdDbVa, kCmdDbSize); gCmdDbVa = 0; gCmdDb = nullptr; }
    if (gSmmu)    { ml_io_unmap(gSmmu, kSmmuSize); gSmmu = 0; }
    if (gGpu)     { ml_io_unmap(gGpu, kGpuSize); gGpu = 0; }
    if (gGcc)     { ml_io_unmap(gGcc, kGccSize); gGcc = 0; }
    if (gScmLock) { IOLockFree(gScmLock); gScmLock = nullptr; }
    thread_terminate(current_thread());
}

// ---- Stage 4.4 Per-Process Space Pool & AGX Backend Helpers ----
GpuSpace *spaceGetLocked(uint32_t id) {
    if (!gSpaces || id >= kMaxSpaces || !gSpaces[id].used) return nullptr;
    return &gSpaces[id];
}

void spaceFreeResources(GpuSpace &s) {
    for (uint32_t i = 0; i < kL3Slots; ++i) {
        if (s.l3Descs[i]) {
            s.l3Descs[i]->complete(kIODirectionInOut);
            s.l3Descs[i]->release();
            s.l3Descs[i] = nullptr;
            s.l3Va[i] = nullptr;
            s.l3Pa[i] = 0;
        }
    }
    if (s.l1l2Desc) {
        s.l1l2Desc->complete(kIODirectionInOut);
        s.l1l2Desc->release();
        s.l1l2Desc = nullptr;
    }
    s.l1 = nullptr;
    s.l1Pa = 0;
    for (unsigned k = 0; k < 4; ++k) { s.l2[k] = nullptr; s.l2Pa[k] = 0; }
    s.used = false;
    s.asid = 0;
}

}  // namespace

extern "C" {

bool opd2515_gpu_agx_up(void) {
    return __atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE) &&
           __atomic_load_n(&gApertureOk, __ATOMIC_ACQUIRE) &&
           gFenceView != nullptr;
}

int opd2515_gpu_space_create(uint32_t *space) {
    if (!opd2515_gpu_agx_up() || !space || !gSpaceLock || !gSpaces) return -1;
    IOLockLock(gSpaceLock);
    int slot = -1;
    for (uint32_t i = 0; i < kMaxSpaces; ++i) {
        if (!gSpaces[i].used) { slot = static_cast<int>(i); break; }
    }
    if (slot < 0) {
        IOLockUnlock(gSpaceLock);
        IOLog("OPD2515-GPU: space_create FULL (%u/%u spaces used)\n", kMaxSpaces, kMaxSpaces);
        return -1;
    }

    GpuSpace &s = gSpaces[slot];
    bzero(&s, sizeof(s));
    s.l1l2Desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        5u * kTableBytes, kPhysMask36);
    if (!s.l1l2Desc || s.l1l2Desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (s.l1l2Desc) { s.l1l2Desc->release(); s.l1l2Desc = nullptr; }
        IOLockUnlock(gSpaceLock);
        return -1;
    }
    const vm_offset_t baseVa = reinterpret_cast<vm_offset_t>(s.l1l2Desc->getBytesNoCopy());
    bzero(reinterpret_cast<void *>(baseVa), 5u * kTableBytes);
    IOByteCount segLen = 0;
    const uint64_t basePa = s.l1l2Desc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!basePa || segLen < 5u * kTableBytes || (basePa >> 36) != 0) {
        s.l1l2Desc->complete(kIODirectionInOut);
        s.l1l2Desc->release();
        s.l1l2Desc = nullptr;
        IOLockUnlock(gSpaceLock);
        return -1;
    }

    s.l1 = reinterpret_cast<uint64_t *>(baseVa);
    s.l1Pa = basePa;
    // Share kernel 0..2 GiB (ring, SQE, scratch, pwrup, GMU)
    s.l1[0] = gTables[0][0];
    s.l1[1] = gTables[0][1];
    // Pre-populate L1[4..7] -> 4x L2 tables covering GPU VA [4 GiB, 8 GiB)
    for (unsigned k = 0; k < 4; ++k) {
        s.l2[k] = reinterpret_cast<uint64_t *>(baseVa + (1u + k) * kTableBytes);
        s.l2Pa[k] = basePa + (1u + k) * kTableBytes;
        s.l1[4u + k] = s.l2Pa[k] | kPteValid;
    }
    toMemory(baseVa, 5u * kTableBytes);

    s.asid = 2u + static_cast<uint32_t>(slot);
    s.used = true;
    (void)cb0TlbInvAsid(s.asid);
    *space = static_cast<uint32_t>(slot);
    IOLockUnlock(gSpaceLock);
    return 0;
}

void opd2515_gpu_space_destroy(uint32_t space) {
    if (!gSpaceLock || !gSubmitLock || !gSpaces || space >= kMaxSpaces) return;

    // Ensure the GPU is no longer pointing CB0 TTBR0 at this space before freeing its L1.
    IOLockLock(gSubmitLock);
    if (opd2515_gpu_agx_up() && gCurSpace == space && ringRoom(28)) {
        ringPkt7(kCpSetMarker, 1);
        ringPush(0x101u);  // IFPC off
        ringTableSwitch(gTablePa[0], 0);
        const uint32_t f = __atomic_add_fetch(&gLastFence, 1u, __ATOMIC_ACQ_REL);
        ringPkt7(kCpEventWrite7, 4);
        ringPush(kEvCacheClean | kEv7WriteEnabled | kEv7Irq);
        ringPush(kScratchIova + kFenceOff);
        ringPush(0);
        ringPush(f);
        ringPkt7(kCpSetMarker, 1);
        ringPush(0x100u);  // IFPC on
        gCurSpace = kSpaceKernel;
        ringKick();
        statPublish();
        IOLockUnlock(gSubmitLock);
        (void)opd2515_gpu_wait(f, 500);
    } else {
        IOLockUnlock(gSubmitLock);
    }

    IOLockLock(gSpaceLock);
    GpuSpace *s = spaceGetLocked(space);
    if (s) {
        const uint32_t asid = s->asid;
        if (opd2515_gpu_agx_up() && smmuReadable()) {
            (void)cb0TlbInvAsid(asid);
        }
        spaceFreeResources(*s);
    }
    IOLockUnlock(gSpaceLock);
}

int gpuAgxMapAttr(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only, uint64_t pteAttr) {
    if (!opd2515_gpu_agx_up() || !gSpaceLock || !pa || pages == 0) return -1;
    const uint64_t bytes = static_cast<uint64_t>(pages) * 4096ULL;
    if ((va & 0xfffULL) != 0 || va < kWindowBase || va + bytes > kWindowBase + kWindowSize || va + bytes < va) {
        return -1;
    }

    const uint64_t baseAttr = pteAttr | (read_only ? kPteReadOnly : 0ULL) | kPteValid;
    IOLockLock(gSpaceLock);
    GpuSpace *s = spaceGetLocked(id);
    if (!s) {
        IOLockUnlock(gSpaceLock);
        return -1;
    }

    int rc = 0;
    uint32_t lastL3 = ~0u;
    bool l2Dirty = false;
    for (uint32_t i = 0; i < pages; ++i) {
        const uint64_t curPa = pa[i];
        if ((curPa & 0xfffULL) != 0 || (curPa >> 36) != 0) {
            rc = -1;
            break;
        }
        const uint64_t curVa = va + static_cast<uint64_t>(i) * 4096ULL;
        const uint32_t l3Idx = static_cast<uint32_t>((curVa - kWindowBase) >> 21);
        const uint32_t pteIdx = static_cast<uint32_t>((curVa >> 12) & 0x1ffu);

        if (!s->l3Va[l3Idx]) {
            IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task,
                static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
                kTableBytes, kPhysMask36);
            if (!d || d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                if (d) d->release();
                rc = -1;
                break;
            }
            IOByteCount segLen = 0;
            const uint64_t tPa = d->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
            if (!tPa || segLen < kTableBytes || (tPa >> 36) != 0) {
                d->complete(kIODirectionInOut);
                d->release();
                rc = -1;
                break;
            }
            void *tVa = d->getBytesNoCopy();
            bzero(tVa, kTableBytes);
            s->l3Descs[l3Idx] = d;
            s->l3Va[l3Idx] = static_cast<uint64_t *>(tVa);
            s->l3Pa[l3Idx] = tPa;
            s->l2[l3Idx >> 9][l3Idx & 0x1ffu] = tPa | kPteValid;
            l2Dirty = true;
        }
        if (lastL3 != ~0u && lastL3 != l3Idx && s->l3Va[lastL3]) {
            toMemory(reinterpret_cast<vm_offset_t>(s->l3Va[lastL3]), kTableBytes);
        }
        s->l3Va[l3Idx][pteIdx] = (curPa & kPteAddrMask) | baseAttr;
        lastL3 = l3Idx;
    }
    if (lastL3 != ~0u && s->l3Va[lastL3]) {
        toMemory(reinterpret_cast<vm_offset_t>(s->l3Va[lastL3]), kTableBytes);
    }
    if (l2Dirty) {
        toMemory(reinterpret_cast<vm_offset_t>(s->l1), 5u * kTableBytes);
    }
    IOLockUnlock(gSpaceLock);

    if (rc != 0) {
        (void)opd2515_gpu_unmap(id, va, bytes);
    }
    return rc;
}

int opd2515_gpu_agx_map_cc(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only, bool cached) {
    return gpuAgxMapAttr(id, va, pa, pages, read_only, cached ? kPteCoreWb : kPteCore);
}

int opd2515_gpu_agx_map(uint32_t id, uint64_t va, const uint64_t *pa, uint32_t pages, bool read_only) {
    return opd2515_gpu_agx_map_cc(id, va, pa, pages, read_only, false);
}

uint32_t opd2515_gpu_agx_cc(void) {
    return __atomic_load_n(&gCcLive, __ATOMIC_ACQUIRE);
}

int opd2515_gpu_unmap(uint32_t space, uint64_t gpuva, uint64_t size) {
    if (!gSpaceLock || size == 0 || (gpuva & 0xfffULL) != 0 || (size & 0xfffULL) != 0) return -1;
    if (gpuva < kWindowBase || gpuva + size > kWindowBase + kWindowSize || gpuva + size < gpuva) return -1;

    IOLockLock(gSpaceLock);
    GpuSpace *s = spaceGetLocked(space);
    if (!s) {
        IOLockUnlock(gSpaceLock);
        return -1;
    }

    const uint32_t pages = static_cast<uint32_t>(size >> 12);
    uint32_t lastL3 = ~0u;
    bool clearedAny = false;
    for (uint32_t i = 0; i < pages; ++i) {
        const uint64_t curVa = gpuva + static_cast<uint64_t>(i) * 4096ULL;
        const uint32_t l3Idx = static_cast<uint32_t>((curVa - kWindowBase) >> 21);
        const uint32_t pteIdx = static_cast<uint32_t>((curVa >> 12) & 0x1ffu);
        if (!s->l3Va[l3Idx]) continue;
        if (lastL3 != ~0u && lastL3 != l3Idx && s->l3Va[lastL3]) {
            toMemory(reinterpret_cast<vm_offset_t>(s->l3Va[lastL3]), kTableBytes);
        }
        if (s->l3Va[l3Idx][pteIdx] != 0) {
            s->l3Va[l3Idx][pteIdx] = 0;
            clearedAny = true;
        }
        lastL3 = l3Idx;
    }
    if (lastL3 != ~0u && s->l3Va[lastL3]) {
        toMemory(reinterpret_cast<vm_offset_t>(s->l3Va[lastL3]), kTableBytes);
    }

    if (clearedAny && opd2515_gpu_agx_up() && smmuReadable()) {
        if (pages <= 64u) {
            for (uint32_t i = 0; i < pages; ++i) {
                (void)cb0TlbInvPageAsidNoSync(gpuva + static_cast<uint64_t>(i) * 4096ULL, s->asid);
            }
            (void)cb0TlbSync();
        } else {
            (void)cb0TlbInvAsid(s->asid);
        }
    }
    IOLockUnlock(gSpaceLock);
    return 0;
}

int opd2515_gpu_agx_submit(uint32_t id, const uint64_t *ib, const uint32_t *dwords, uint32_t n, uint32_t *fence) {
    if (!opd2515_gpu_agx_up() || !gSubmitLock || !gSpaceLock || !ib || !dwords || !fence || n == 0 || n > 128u) {
        return -1;
    }
    for (uint32_t i = 0; i < n; ++i) {
        if (dwords[i] == 0 || dwords[i] > 0xfffffu) return -1;
    }

    IOLockLock(gSpaceLock);
    GpuSpace *s = spaceGetLocked(id);
    const uint64_t ttbrPa = s ? s->l1Pa : 0ULL;
    const uint32_t asid = s ? s->asid : 0u;
    IOLockUnlock(gSpaceLock);
    if (!ttbrPa) return -1;

    const uint32_t need = 16u + 4u * n + 5u + 40u;
    IOLockLock(gSubmitLock);
    if (!opd2515_gpu_agx_up()) {
        IOLockUnlock(gSubmitLock);
        return -1;
    }
    const bool fastIfpc = (__atomic_load_n(&gGpuIfpcOn, __ATOMIC_ACQUIRE) != 0u &&
                           __atomic_load_n(&gGpuIfpcFast, __ATOMIC_ACQUIRE) != 0u);
    if (!fastIfpc) {
        if (!coreEnsureOobLocked()) {
            IOLockUnlock(gSubmitLock);
            return -1;
        }
    } else if (__atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) != 0u) {
        uint32_t opp = __atomic_load_n(&gIfpcSavedOpp, __ATOMIC_ACQUIRE);
        if (opp < 1u) opp = 1u;
        if (opp >= gNumGpu) opp = gFixedGpuOpp;
        if (gpuVoteOpp(opp, true, false)) {
            gDcvs.curOpp = opp;
            gDcvs.idleMs = 0ULL;
            gDcvs.downStreak = 0u;
        }
    }
    if (!ringRoom(need)) {
        IOLockUnlock(gSubmitLock);
        return -2;  // kIOReturnBusy: ring full, Turnip retries cleanly
    }

    // Full A8XX Turnip submission form: BR/BV sync, per-process TTBR0 switch, IFPC markers,
    // CCU depth/color invalidate, BV fence + BR wait_timestamp, main EV7_IRQ fence.
    ringPkt7(kCpThreadControl, 1);
    ringPush(kThreadSync | kThreadBr);
    if (id != gCurSpace) {
        ringTableSwitch(ttbrPa, asid);
        gCurSpace = id;
    }
    ringPkt7(kCpThreadControl, 1);
    ringPush(kThreadBoth);
    ringPkt7(kCpSetMarker, 1);
    ringPush(0x101u);  // IFPC off

    for (uint32_t i = 0; i < n; ++i) {
        ringPkt7(kCpIndirectBuffer, 3);
        ringPush(static_cast<uint32_t>(ib[i]));
        ringPush(static_cast<uint32_t>(ib[i] >> 32));
        ringPush(dwords[i] & 0xfffffu);
    }

    const uint32_t f = __atomic_add_fetch(&gLastFence, 1u, __ATOMIC_ACQ_REL);
    ringPkt7(kCpThreadControl, 1);
    ringPush(kThreadBr);
    ringPkt7(kCpEventWrite7, 1);
    ringPush(kEvCcuInvalidateDepth);
    ringPkt7(kCpEventWrite7, 1);
    ringPush(kEvCcuInvalidateColor);
    ringPkt7(kCpThreadControl, 1);
    ringPush(kThreadBv);
    ringPkt7(kCpEventWrite7, 4);
    ringPush(kEvCacheClean | kEv7WriteEnabled);
    ringPush(kScratchIova + kBvFenceOff);
    ringPush(0);
    ringPush(f);
    ringPkt7(kCpThreadControl, 1);
    ringPush(kThreadBr);
    ringPkt7(kCpWaitTimestamp, 4);
    ringPush(0);
    ringPush(kScratchIova + kBvFenceOff);
    ringPush(0);
    ringPush(f);
    ringPkt7(kCpEventWrite7, 4);
    ringPush(kEvCacheClean | kEv7WriteEnabled | kEv7Irq);
    ringPush(kScratchIova + kFenceOff);
    ringPush(0);
    ringPush(f);
    ringPkt7(kCpThreadControl, 1);
    ringPush(kThreadBoth);
    ringPkt7(kCpSetMarker, 1);
    ringPush(0x100u);  // IFPC on

    ringKick();
    statPublish();
    IOLockUnlock(gSubmitLock);
    // Only wake DCVS immediately if legacy sub-OPP-5 wakeup mode is explicitly requested.
    if (__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) != 0u &&
        __atomic_load_n(&gGpuDcvsWakeLow, __ATOMIC_ACQUIRE) != 0u &&
        __atomic_load_n(&gCurGpuOpp, __ATOMIC_RELAXED) < gFixedGpuOpp) {
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
    }
    *fence = f;
    return 0;
}

void opd2515_gpu_register_display_wake(void (*cb)(void *ctx), void *ctx) {
    if (!cb) {
        __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_SEQ_CST);
        __atomic_store_n(&gDisplayWatch.cb, static_cast<void (*)(void *)>(nullptr), __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&gDisplayWatch.inFlight, __ATOMIC_SEQ_CST) != 0u) {}
        __atomic_store_n(&gDisplayWatch.ctx, static_cast<void *>(nullptr), __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.ctx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.cb, cb, __ATOMIC_RELEASE);
}

void opd2515_gpu_disarm_display_watch(void) {
    __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_RELEASE);
}

void opd2515_gpu_arm_display_watch(uint32_t r0Target, uint32_t r1Target, uint32_t globalTarget, bool useSurface) {
    (void)r0Target;
    (void)r1Target;
    (void)useSurface;
    __atomic_store_n(&gDisplayWatch.armed, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.target, globalTarget, __ATOMIC_RELEASE);
    __atomic_store_n(&gDisplayWatch.armed, 1u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    // Dekker re-check: if GPU already retired before arm completed, fire immediately (zero lost-wakeup).
    checkDisplayWatchRetired();
}

bool opd2515_gpu_agx_done(uint32_t fence) {
    const volatile uint32_t *fv = gFenceView;
    return __atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE) && fv != nullptr &&
           static_cast<int32_t>(fv[kFenceOff / 4u] - fence) >= 0;
}

int opd2515_gpu_wait(uint32_t fence, uint32_t ms) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
    for (;;) {
        const volatile uint32_t *fv = gFenceView;
        if (!__atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE) || !fv) return -1;
        if (static_cast<int32_t>(fv[kFenceOff / 4u] - fence) >= 0) {
            statPublish();
            return 0;
        }
        if (mach_absolute_time() > deadline) return -1;
        assert_wait_timeout(reinterpret_cast<event_t>(&gFenceEvent), THREAD_UNINT, 10, NSEC_PER_MSEC);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        // Re-check after assert_wait_timeout to eliminate 10 ms lost-wakeup race with SPI 300 gpuIrqHandler.
        if (static_cast<int32_t>(fv[kFenceOff / 4u] - fence) >= 0) {
            (void)clear_wait(current_thread(), THREAD_AWAKENED);
            statPublish();
            return 0;
        }
        (void)thread_block(THREAD_CONTINUE_NULL);
    }
}

uint64_t opd2515_gpu_agx_ticks(void) {
    if (!__atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE) || !gmuReadable()) return 0;
    uint32_t hi = 0, lo = 0;
    do {
        hi = rdG(GMU_ALWAYS_ON_COUNTER_H);
        lo = rdG(GMU_ALWAYS_ON_COUNTER_L);
    } while (hi != rdG(GMU_ALWAYS_ON_COUNTER_H));
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

void opd2515_gpu_agx_facts(uint32_t *chip, uint32_t *gmem_bytes, uint64_t *gmem_base,
                           uint64_t *trap, uint64_t *va_start, uint64_t *va_size) {
    if (chip) *chip = gChipId;
    if (gmem_bytes) *gmem_bytes = kGmemBytesA829;
    if (gmem_base) *gmem_base = kGmemRangeMin;
    if (trap) *trap = kUcheTrapBase;
    if (va_start) *va_start = kWindowBase;
    if (va_size) *va_size = kWindowSize;
}

void opd2515_gpu_agx_status(uint32_t *lost, uint32_t *back, uint32_t *issued, uint32_t *retired) {
    const volatile uint32_t *fv = gFenceView;
    if (lost) *lost = __atomic_load_n(&gRestartLost, __ATOMIC_ACQUIRE);
    if (back) *back = __atomic_load_n(&gRestartDone, __ATOMIC_ACQUIRE);
    if (issued) *issued = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
    if (retired) *retired = (__atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE) && fv) ? fv[kFenceOff / 4u] : 0u;
}

void opd2515_gpu_agx_stat(void *line) {
    if (!line) return;
    SharedStatLine *p = static_cast<SharedStatLine *>(line);
    p->magic = 0x41445253u;  // 'ADRS'
    p->version = 1u;
    __atomic_store_n(&gStatLine, p, __ATOMIC_RELEASE);
    statPublish();
}

void opd2515_gpu_set_dcvs(int on) {
    __atomic_store_n(&gGpuDcvsWant, on ? 1u : 0u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
}

void opd2515_gpu_set_ifpc(int on) {
    __atomic_store_n(&gGpuIfpcWant, on ? 1u : 0u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
}

void opd2515_gpu_get_telemetry(Opd2515GpuTelemetry *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    const bool up = __atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE);
    out->up = up ? 1u : 0u;
    if (!up) return;
    const uint32_t issued  = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
    const uint32_t retired = gFenceView ? gFenceView[kFenceOff / 4u] : 0u;
    out->pending = issued - retired;
    out->oppIdx  = static_cast<uint8_t>(__atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE));
    out->bwKbps  = __atomic_load_n(&gCurGpuBwKbps, __ATOMIC_ACQUIRE);
    bool gxOn = false;
    bool busy = (out->pending != 0u);
    if (gGpu && gmuReadable()) {
        uint32_t pwrClk = rdG(GMU_PWR_CLK_STATUS);
        gxOn = ((pwrClk & 3u) == 0u);
        uint32_t cxBusy = rdG(GPU_GMU_AO_GPU_CX_BUSY_STATUS);
        if (cxBusy & kCxBusyGpu) busy = true;
        if (gxOn && gCoreOob) {
            uint32_t rbbm = rdG(RBBM_STATUS);
            uint32_t rptr = rdG(CP_RB_RPTR);
            uint32_t wptr = rdG(CP_RB_WPTR);
            if (((rbbm & ~1u) != 0u) || (rptr != wptr)) busy = true;
        }
    }
    out->gxOn    = gxOn ? 1u : 0u;
    out->busy    = busy ? 1u : 0u;
    out->dcvsOn  = static_cast<uint8_t>(__atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) ? 1u : 0u);
    out->busyPct = static_cast<uint8_t>(__atomic_load_n(&gGpuBusyPct, __ATOMIC_ACQUIRE));
    out->ifpcOn  = static_cast<uint8_t>(__atomic_load_n(&gGpuIfpcOn, __ATOMIC_ACQUIRE) ? 1u : 0u);
    out->ifpcPct = static_cast<uint8_t>(__atomic_load_n(&gIfpcPct, __ATOMIC_ACQUIRE));
    out->gpuMhz  = gxOn ? __atomic_load_n(&gCurGpuMhz, __ATOMIC_ACQUIRE) : 0u;
    if (smmuReadable()) {
        out->cb0Fsr = rd32(gSmmu + smmuCb(0) + kCbFsr) & kFsrAll;
    }
}

static volatile uint32_t gPendingGpuOpp = 0u;
static void gpuOppWorker(void *, wait_result_t) {
    const uint32_t opp = __atomic_exchange_n(&gPendingGpuOpp, 0u, __ATOMIC_ACQ_REL);
    if (opp >= 1u && opp < gNumGpu) {
        const bool ok = gpuVoteOpp(opp, true);
        if (ok && __atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE) != 0u) {
            gDcvs.curOpp = opp;
        }
        sm8845_usbcon_printf("\r\n[gpu] opp set -> opp=%u (%u MHz, bw=%uK) ok=%u\r\n",
                             opp, gGpuMhz[opp], __atomic_load_n(&gCurGpuBwKbps, __ATOMIC_ACQUIRE), ok ? 1u : 0u);
    } else {
        sm8845_usbcon_printf("\r\n[gpu] opp invalid: %u (valid 1..%u)\r\n", opp, gNumGpu > 1u ? gNumGpu - 1u : 1u);
    }
    thread_terminate(current_thread());
}

static int opd2515GpuUsbconCmd(const char *line) {
    if (strncmp(line, "gpu", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return 0;
    const char *arg = line + 3;
    while (*arg == ' ') ++arg;
    if (strncmp(arg, "opp ", 4) == 0) {
        uint32_t opp = 0u;
        const char *p = arg + 4;
        while (*p == ' ') ++p;
        while (*p >= '0' && *p <= '9') { opp = opp * 10u + static_cast<uint32_t>(*p - '0'); ++p; }
        __atomic_store_n(&gPendingGpuOpp, opp, __ATOMIC_RELEASE);
        thread_t th = nullptr;
        if (kernel_thread_start(gpuOppWorker, nullptr, &th) == KERN_SUCCESS) thread_deallocate(th);
        return 1;
    }
    if (strcmp(arg, "dcvs on") == 0) {
        __atomic_store_n(&gGpuDcvsWant, 1u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
        return 1;
    }
    if (strcmp(arg, "dcvs off") == 0) {
        __atomic_store_n(&gGpuDcvsWant, 0u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
        return 1;
    }
    if (strcmp(arg, "dcvs status") == 0 || strcmp(arg, "dcvs") == 0) {
        sm8845_usbcon_printf(
            "\r\n[gpu] dcvs=%u opp=%u(%uMHz) busy_pct=%u%% changes=%u idle_ms=%llu tcap=%u minbw=%u bwdcvs=%u(bw_idx=%u gbif=%uMB/s wait=%u%% ab=%uMB/s gxcap=%u ent=%u abt=%u)\r\n",
            __atomic_load_n(&gGpuDcvsOn, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gCurGpuMhz, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGpuBusyPct, __ATOMIC_ACQUIRE),
            gDcvs.changes, (unsigned long long)gDcvs.idleMs, gDcvs.thermalCapOpp,
            __atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGpuBwDcvsOn, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gCurGpuBwIdx, __ATOMIC_ACQUIRE),
            gBwDcvs.lastBwMbps, gBwDcvs.lastWaitPct, gBwDcvs.lastAbMbps,
            gBwDcvs.gxCapOpp, gBwDcvs.capEntries, gBwDcvs.bwGuardAborts);
        return 1;
    }
    if (strncmp(arg, "bwdcvs", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
        const char *p = arg + 6;
        while (*p == ' ') p++;
        if (strcmp(p, "on") == 0 || strcmp(p, "1") == 0) {
            __atomic_store_n(&gGpuBwDcvsOn, 1u, __ATOMIC_RELEASE);
        } else if (strcmp(p, "off") == 0 || strcmp(p, "0") == 0) {
            __atomic_store_n(&gGpuBwDcvsOn, 0u, __ATOMIC_RELEASE);
            const uint32_t cur = __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE);
            const bool mbw = (__atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) != 0u);
            if (cur >= 1u && cur < gNumGpu) (void)gpuVoteOpp(cur, true, mbw);
        } else if (strncmp(p, "floor ", 6) == 0) {
            const char *q = p + 6;
            while (*q == ' ') q++;
            uint32_t v = 0u;
            while (*q >= '0' && *q <= '9') { v = v * 10u + static_cast<uint32_t>(*q - '0'); q++; }
            if (v >= 5u && v < gNumGpu) __atomic_store_n(&gGpuBwGxFloorOpp, v, __ATOMIC_RELEASE);
        }
        sm8845_usbcon_printf(
            "\r\n[gpu] bwdcvs=%u floor_opp=%u(%uMHz) cur_opp=%u(%uMHz) bw_idx=%u(%uK) gbif=%uMB/s wait=%u%% ab=%uMB/s gxcap=%u ent=%u abt=%u\r\n",
            __atomic_load_n(&gGpuBwDcvsOn, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGpuBwGxFloorOpp, __ATOMIC_ACQUIRE),
            (__atomic_load_n(&gGpuBwGxFloorOpp, __ATOMIC_ACQUIRE) < gNumGpu)
                ? gGpuMhz[__atomic_load_n(&gGpuBwGxFloorOpp, __ATOMIC_ACQUIRE)] : 0u,
            __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gCurGpuMhz, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gCurGpuBwIdx, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gCurGpuBwKbps, __ATOMIC_ACQUIRE),
            gBwDcvs.lastBwMbps, gBwDcvs.lastWaitPct, gBwDcvs.lastAbMbps,
            gBwDcvs.gxCapOpp, gBwDcvs.capEntries, gBwDcvs.bwGuardAborts);
        return 1;
    }
    if (strcmp(arg, "minbw on") == 0) {
        __atomic_store_n(&gGpuMinbwWant, 1u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
        sm8845_usbcon_printf("\r\n[gpu] minbw ON\r\n");
        return 1;
    }
    if (strcmp(arg, "minbw off") == 0) {
        __atomic_store_n(&gGpuMinbwWant, 0u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
        sm8845_usbcon_printf("\r\n[gpu] minbw OFF\r\n");
        return 1;
    }
    if (strcmp(arg, "ifpc on") == 0) {
        __atomic_store_n(&gGpuIfpcWant, 1u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
        return 1;
    }
    if (strcmp(arg, "ifpc fast") == 0) {
        __atomic_store_n(&gGpuIfpcFast, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gGpuIfpcWant, 1u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
        sm8845_usbcon_printf("\r\n[gpu] ifpc mode -> fast (autonomous 0.3ms per-frame IFPC)\r\n");
        return 1;
    }
    if (strcmp(arg, "ifpc legacy") == 0) {
        __atomic_store_n(&gGpuIfpcFast, 0u, __ATOMIC_RELEASE);
        if (gSubmitLock && __atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE)) {
            IOLockLock(gSubmitLock);
            (void)coreEnsureOobLocked();
            IOLockUnlock(gSubmitLock);
        }
        gIfpcIdleSinceNs = 0ULL;
        __atomic_store_n(&gGpuIfpcWant, 1u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
        sm8845_usbcon_printf("\r\n[gpu] ifpc mode -> legacy (120ms idle OOB hold)\r\n");
        return 1;
    }
    if (strcmp(arg, "ifpc off") == 0) {
        __atomic_store_n(&gGpuIfpcWant, 0u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(&gGpuDcvsEvt));
        return 1;
    }
    if (strcmp(arg, "ifpc status") == 0 || strcmp(arg, "ifpc") == 0) {
        const bool gxOn = (gGpu && gmuReadable()) ? ((rdG(GMU_PWR_CLK_STATUS) & 3u) == 0u) : false;
        sm8845_usbcon_printf("\r\n[gpu] ifpc armed=%u on=%u mode=%s oob=%u gx=%u collapses=%u wakeups=%u fast_wakes=%u retries=%u fb=%u win=%u%% cum=%u%%\r\n",
                             gIfpcArmed ? 1u : 0u, __atomic_load_n(&gGpuIfpcOn, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gGpuIfpcFast, __ATOMIC_ACQUIRE) ? "fast" : "legacy",
                             gCoreOob ? 1u : 0u, gxOn ? 1u : 0u, gIfpcCollapses, gIfpcWakeups,
                             gIfpcFastWakeups, gIfpcFenceRetries, gIfpcFenceFallback,
                             __atomic_load_n(&gIfpcPct, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gIfpcCumPct, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strcmp(arg, "dcvs_wake 0") == 0 || strcmp(arg, "dcvs_wake off") == 0) {
        __atomic_store_n(&gGpuDcvsWakeLow, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[gpu] dcvs_wake=0\r\n");
        return 1;
    }
    if (strcmp(arg, "dcvs_wake 1") == 0 || strcmp(arg, "dcvs_wake on") == 0) {
        __atomic_store_n(&gGpuDcvsWakeLow, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[gpu] dcvs_wake=1\r\n");
        return 1;
    }
    if (strcmp(arg, "rtnc on") == 0 || strcmp(arg, "rtnc 1") == 0) {
        opd2515_agx_set_rt_nc(1u);
        sm8845_usbcon_printf("\r\n[agx] rtnc=1 (VM_WIMG_RT CPU-NC zero dc civac)\r\n");
        return 1;
    }
    if (strcmp(arg, "rtnc off") == 0 || strcmp(arg, "rtnc 0") == 0) {
        opd2515_agx_set_rt_nc(0u);
        sm8845_usbcon_printf("\r\n[agx] rtnc=0 (legacy VM_WIMG_RT dc civac fallback)\r\n");
        return 1;
    }
    if (strcmp(arg, "rtnc status") == 0 || strcmp(arg, "rtnc") == 0) {
        sm8845_usbcon_printf("\r\n[agx] rtnc=%u\r\n", opd2515_agx_get_rt_nc());
        return 1;
    }
    if (strncmp(arg, "abq", 3) == 0 && (arg[3] == '\0' || arg[3] == ' ')) {
        const char *p = arg + 3;
        while (*p == ' ') p++;
        bool changed = false;
        if (strcmp(p, "on") == 0 || strcmp(p, "1") == 0) {
            __atomic_store_n(&gGpuAbqOn, 1u, __ATOMIC_RELEASE);
            changed = true;
        } else if (strcmp(p, "off") == 0 || strcmp(p, "0") == 0) {
            __atomic_store_n(&gGpuAbqOn, 0u, __ATOMIC_RELEASE);
            changed = true;
        }
        if (changed) {
            const uint32_t cur = __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE);
            const bool mbw = (__atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) != 0u);
            if (cur >= 1u && cur < gNumGpu) (void)gpuVoteOpp(cur, true, mbw);
        }
        const uint32_t cur = __atomic_load_n(&gCurGpuOpp, __ATOMIC_ACQUIRE);
        const uint32_t curBw = __atomic_load_n(&gCurGpuBwKbps, __ATOMIC_ACQUIRE);
        const uint32_t maxIb = (gNumBw > 1u) ? gBwKbps[gNumBw - 1u] : opd2515_power::kAdrenoGen8MaxDdrIbKbps;
        const uint32_t on = __atomic_load_n(&gGpuAbqOn, __ATOMIC_ACQUIRE);
        const uint32_t qWord = opd2515_power::adrenoGmuBwVoteWord(
            1u, curBw, __atomic_load_n(&gGpuMinbwActive, __ATOMIC_ACQUIRE) != 0u, on != 0u, maxIb);
        sm8845_usbcon_printf("\r\n[gpu] abq=%u opp=%u bw=%uK sample_ab_word=0x%08x\r\n",
                             on, cur, curBw, qWord);
        return 1;
    }
    if (strncmp(arg, "acd", 3) == 0 && (arg[3] == '\0' || arg[3] == ' ')) {
        const char *p = arg + 3;
        while (*p == ' ') p++;
        if (strcmp(p, "on") == 0 || strcmp(p, "off") == 0 || strcmp(p, "1") == 0 || strcmp(p, "0") == 0) {
            sm8845_usbcon_printf("\r\n[gpu] acd live toggle REFUSED: GMU FW 0xcd76 + AOP QMP require cold GMU boot (use gpuprobe bit 0x10)\r\n");
        }
        sm8845_usbcon_printf("\r\n[gpu] acd req=%u qmp=%u armed=%u setval=%u ack=0x%x/0x%x\r\n",
                             __atomic_load_n(&gGpuAcdReq, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gGpuAcdQmpOk, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gGpuAcdArmed, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gGpuAcdSetValOk, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gGpuAcdAck2, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gGpuAcdAck3, __ATOMIC_ACQUIRE));
        return 1;
    }
    if (strncmp(arg, "actlr", 5) == 0 && (arg[5] == '\0' || arg[5] == ' ')) {
        const char *p = arg + 5;
        while (*p == ' ') p++;
        if (strcmp(p, "on") == 0 || strcmp(p, "off") == 0 || strcmp(p, "0x32b") == 0 || strcmp(p, "0x303") == 0) {
            sm8845_usbcon_printf("\r\n[gpu] actlr live toggle REFUSED: CB0_SCTLR.M==1 requires init-only write (use gpuprobe bit 0x20)\r\n");
        }
        uint32_t cb0Actlr = 0u, gmuActlr = 0u, cb0Fsr = 0u;
        if (smmuReadable()) {
            cb0Actlr = rd32(gSmmu + smmuCb(0) + kCbActlr);
            cb0Fsr   = rd32(gSmmu + smmuCb(0) + kCbFsr);
            if (gCtxCb >= 0) gmuActlr = rd32(gSmmu + smmuCb(static_cast<uint32_t>(gCtxCb)) + kCbActlr);
        }
        sm8845_usbcon_printf("\r\n[gpu] actlr target=0x%x cb0=0x%x gmu_cb%d=0x%x cb0_fsr=0x%08x\r\n",
                             __atomic_load_n(&gGpuActlrTarget, __ATOMIC_ACQUIRE),
                             cb0Actlr, gCtxCb, gmuActlr, cb0Fsr);
        return 1;
    }
    if (strncmp(arg, "llcc", 4) == 0 && (arg[4] == '\0' || arg[4] == ' ')) {
        const char *p = arg + 4;
        while (*p == ' ') p++;
        if (strcmp(p, "cpu on") == 0 || strcmp(p, "cpu 1") == 0) {
            if (gLlcc0 && gLlccOr && gLlccAnd) {
                if (llccConfigAndActivate(opd2515_power::kAlorLlccCpussSpec)) {
                    __atomic_store_n(&gCpuLlccOn, 1u, __ATOMIC_RELEASE);
                    sm8845_usbcon_printf("\r\n[gpu] llcc CPUSS SCID=1 (4.5 MiB) ACTIVATED (one-way; matches stock llcc-qcom.ko)\r\n");
                } else {
                    sm8845_usbcon_printf("\r\n[gpu] llcc CPUSS SCID=1 activation FAILED\r\n");
                }
            } else {
                sm8845_usbcon_printf("\r\n[gpu] llcc MMIO not mapped\r\n");
            }
        } else if (strcmp(p, "cpu off") == 0 || strcmp(p, "cpu 0") == 0) {
            sm8845_usbcon_printf("\r\n[gpu] llcc cpu off REFUSED: live CPUSS SCID=1 deactivation is forbidden (matches stock qcom_llcc_remove)\r\n");
        } else if (strcmp(p, "on") == 0 || strcmp(p, "off") == 0 || strcmp(p, "1") == 0 || strcmp(p, "0") == 0) {
            sm8845_usbcon_printf("\r\n[gpu] llcc live toggle REFUSED: stock msm_kgsl requires cold power-cycle (use gpuprobe bit 0x40; for CPUSS use 'gpu llcc cpu on')\r\n");
        }
        uint32_t sc0 = 0u, sc1 = 0u, gxCfg = 0u, llccVer = 0u, banks = 0u;
        const bool cxOk = (gGpu && gmuReadable());
        const bool gxOk = cxOk && ((rdG(GMU_PWR_CLK_STATUS) & 3u) == 0u) && gCoreOob;
        if (cxOk) {
            sc0 = rdG(GBIF_SCACHE_CNTL0);
            sc1 = rdG(GBIF_SCACHE_CNTL1);
        }
        if (gxOk) gxCfg = rdG(UCHE_GBIF_GX_CONFIG);
        if (gLlcc0 && gLlccOr) {
            llccVer = rd32(gLlccOr + 0x64000u);
            banks   = rd32(gLlcc0  + 0x6400cu) >> 28;
        }
        sm8845_usbcon_printf(
            "\r\n[gpu] llcc req=%u/%u cpu=%u gpu=%u htw=%u ver=0x%08x banks=%u cx=%u SCACHE0=0x%08x SCACHE1=0x%08x gx=%u UCHE_GBIF=0x%08x\r\n",
            __atomic_load_n(&gGpuLlccReq, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gCpuLlccReq, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gCpuLlccOn, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGpuLlccOn, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gGpuHtwLlccOn, __ATOMIC_ACQUIRE),
            llccVer, banks, cxOk ? 1u : 0u, sc0, sc1, gxOk ? 1u : 0u, gxCfg);
        if (gLlccOr && gLlccAnd) {
            llccDumpScidRo("CPUSS",  opd2515_power::kAlorLlccCpussScid);
            llccDumpScidRo("GPU",    opd2515_power::kAlorLlccGpuScid);
            llccDumpScidRo("GPUHTW", opd2515_power::kAlorLlccGpuHtwScid);
        }
        return 1;
    }
    if (strcmp(arg, "agx") == 0) {
        opd2515_agx_usbcon_dump();
        return 1;
    }
    if (*arg == '\0' || strcmp(arg, "status") == 0) {
        const bool up = __atomic_load_n(&gApiUp, __ATOMIC_ACQUIRE);
        const uint32_t issued = __atomic_load_n(&gLastFence, __ATOMIC_ACQUIRE);
        const uint32_t retired = (up && gFenceView) ? gFenceView[kFenceOff / 4u] : 0u;
        uint32_t rptr = 0, wptr = 0, rbbm = 0, int0 = 0, cpInt = 0, fsr = 0, farH = 0, farL = 0;
        Opd2515GpuTelemetry gt = {};
        opd2515_gpu_get_telemetry(&gt);
        if (up && gGpu && gt.gxOn && gCoreOob) {
            rptr  = rdG(CP_RB_RPTR);
            wptr  = rdG(CP_RB_WPTR);
            rbbm  = rdG(RBBM_STATUS);
            int0  = rdG(RBBM_INT_0_STATUS);
            cpInt = rdG(CP_INTERRUPT_STATUS_GLOBAL);
        }
        if (up && smmuReadable()) {
            fsr  = rd32(gSmmu + smmuCb(0) + kCbFsr);
            farH = rd32(gSmmu + smmuCb(0) + kCbFar + 4);
            farL = rd32(gSmmu + smmuCb(0) + kCbFar);
        }
        uint32_t usedSpaces = 0;
        if (gSpaces) {
            for (uint32_t i = 0; i < kMaxSpaces; ++i) {
                if (gSpaces[i].used) usedSpaces++;
            }
        }
        sm8845_usbcon_printf(
            "\r\n[gpu] up=%u chip=0x%08x gpu_mhz=%u opp=%u gx=%u busy=%u busy_pct=%u%% dcvs=%u ifpc=%u(%u%%) bw=%uK issued=%u retired=%u irqs=%u lost=%u back=%u curSpace=%u spaces=%u/%u\r\n"
            "[gpu] rptr=%u wptr=%u rbbm=0x%08x int0=0x%08x cpInt=0x%08x CB0_FSR=0x%08x FAR=0x%x%08x dwake=%u cc=%u(%u/%u/%u/%u)\r\n",
            up ? 1u : 0u, gChipId, gt.gpuMhz, gt.oppIdx, gt.gxOn, gt.busy, gt.busyPct, gt.dcvsOn,
            gt.ifpcOn, gt.ifpcPct, gt.bwKbps, issued, retired, gIrqCount,
            __atomic_load_n(&gRestartLost, __ATOMIC_ACQUIRE),
            __atomic_load_n(&gRestartDone, __ATOMIC_ACQUIRE),
            gCurSpace, usedSpaces, kMaxSpaces, rptr, wptr, rbbm, int0, cpInt, fsr, farH, farL,
            __atomic_load_n(&gDisplayWatch.fires, __ATOMIC_RELAXED),
            __atomic_load_n(&gCcLive, __ATOMIC_ACQUIRE),
            gCcProbeK[0], gCcProbeK[1], gCcProbeK[2], gCcProbeK[3]);
        return 1;
    }
    if (strncmp(line, "gpu idle_util", 13) == 0 && (line[13] == '\0' || line[13] == ' ')) {
        const char *p = line + 13;
        while (*p == ' ') p++;
        if (*p != '\0') {
            uint32_t v = 0u;
            while (*p >= '0' && *p <= '9') { v = v * 10u + static_cast<uint32_t>(*p - '0'); p++; }
            if (v >= 50u && v <= 90u) __atomic_store_n(&gGpuIdleUtilPct, v, __ATOMIC_RELEASE);
        }
        sm8845_usbcon_printf("\r\n[gpu] idle_util=%u%% (50..90%%)\r\n",
                             __atomic_load_n(&gGpuIdleUtilPct, __ATOMIC_ACQUIRE));
        return 1;
    }
    sm8845_usbcon_printf("\r\n[gpu] usage: gpu | gpu status | gpu agx | gpu opp <1..17> | gpu dcvs|bwdcvs|ifpc|abq <on|off|status> | gpu acd|actlr|llcc | gpu idle_util <50..90>\r\n");
    return 1;
}

void opd2515_gpu_probe(void) {
    unsigned level = 0;
    if (!PE_parse_boot_argn("gpuprobe", &level, sizeof(level)) || level == 0) return;
    sm8845_usbcon_register_cmd(opd2515GpuUsbconCmd);
    thread_t thread = nullptr;
    if (kernel_thread_start(runGpuProbe, reinterpret_cast<void *>(static_cast<uintptr_t>(level)), &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
}

}  // extern "C"
