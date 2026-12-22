// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P / Alor): Unified Remoteproc + SMEM + IPCC + GLINK subsystem.
//
// Hardware truth verified from capture/live.dts:
//   - SMEM:          0x81d00000 (size 0x200000, $TOC @ +0x1ff000)
//   - TCSR mutex 3:  0x01f40000 + 3 * 0x1000 = 0x01f43000
//   - IPCC:          0x01106000 (size 0x1000, GIC SPI 0xf6 = 246 -> intid 278)
//       * AOP:       client 0,  signal 0 (QMP)
//       * ADSP:      client 3,  signal 0 (GLINK), signal 2 (SMP2P 443 in / 429 out), remote-pid 2
//       * SOCCP:     client 13, signal 0 (GLINK), signal 2 (SMP2P 617 in / 616 out), remote-pid 19 (0x13)
//       * WPSS:      client 17, signal 0 (GLINK), signal 2 (SMP2P 617 in / 616 out), remote-pid 13 (0x0d)
//   - AOSS QMP:      0x0c300000 (size 0x400)
//   - apps_rsc DRV2: 0x18920000 (size 0x10000, TCS @ +0xd00, GIC SPI 5 -> intid 37; active TCS #1; Touch uses TCS #2)
//   - cmd-db:        0x81c60000 (size 0x20000)
//   - ADSP carveout: 0x9f100000 (0x4b00000), DTB 0x9f080000 (0x80000), PAS 1 / DTB PAS 36, rails lcx.lvl / lmx.lvl
//   - SOCCP:         0xa4400000 (0x600000),  DTB 0xa4a00000 (0x40000), PAS 51 / DTB PAS 65 (early_boot=true)
//   - WPSS:          0x99f00000 (0x1900000), firmware wcn7750/wpss
//
// Engineering discipline:
//   - Strictly Read-Only First: boot only registers the `rproc` USB-C serial command (no MMIO writes at boot
//     unless explicitly requested by boot-arg `rproc=2` or interactive serial command).
//   - Gunyah EL2 ISV=1 safe: all MMIO uses explicit non-writeback inline asm ldr/str.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "qcom/QcomGlink.h"
#include "qcom/QcomMdt.h"
#include "qcom/QcomQmp.h"
#include "qcom/QcomRpmh.h"
#include "qcom/QcomScm.h"
#include "qcom/QcomSmem.h"
#include "qcom/QcomSmp2p.h"
#include "qcom/ShengGpr.h"
#include "qcom/ShengAudioReach.h"
#include "qcom/GeniI2c.h"
#include "Opd2515Rproc.h"
#include "Opd2515HwMon.h"
#include "Opd2515Sensors.h"
#include "Opd2515Usb.h"
#include "Opd2515Dp.h"
#include "Opd2515Lpm.h"
#include "Opd2515WifiDiagProto.h"

int opd2515_fw_open(const char *path, void **handle, uint64_t *size);
int opd2515_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void opd2515_fw_close(void *handle);
void opd2515_fw_survey(void);

void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void opd2515_thermal_power_init(void);
void opd2515_boot_guard_init(void);
void opd2515_audio_set_sink(void (*fn)(const int16_t *frames, uint32_t count));
void opd2515_audio_set_dp_sink(void (*fn)(const int16_t *frames, uint32_t count));
int  opd2515_audio_dp_is_running(void);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
}

static int rpmhDirectTcs1(const uint32_t *addrs, const uint32_t *vals, unsigned count, const char *tag);

namespace {

constexpr uint64_t kSmemPhys       = 0x81d00000ULL;
constexpr uint64_t kSmemSize       = 0x00200000ULL;
constexpr uint64_t kTcsrMutex3Phys = 0x01f43000ULL;
constexpr uint64_t kIpccPhys       = 0x01106000ULL;
constexpr uint64_t kAossPhys       = 0x0c300000ULL;
constexpr uint64_t kRscDrv2Phys    = 0x18920000ULL;
constexpr uint64_t kRscTcsOff      = 0x00000d00ULL;
constexpr uint64_t kCmdDbPhys      = 0x81c60000ULL;
constexpr uint64_t kCmdDbSize      = 0x00020000ULL;
constexpr uint64_t kTlmmPhys       = 0x0f100000ULL;
constexpr uint64_t kTzLogPhys      = 0x14680720ULL; // live.dts tz-log@14680720 (0x3000)

constexpr uint64_t kAdspBase       = 0x9f100000ULL;
constexpr uint64_t kAdspSize       = 0x04b00000ULL;
constexpr uint64_t kAdspDtbBase    = 0x9f080000ULL;
constexpr uint64_t kAdspDtbSize    = 0x00080000ULL;
constexpr uint64_t kWpssBase       = 0x99f00000ULL;
constexpr uint64_t kWpssSize       = 0x01900000ULL;

constexpr uint32_t kPasAdsp        = 1u;
constexpr uint32_t kPasWpss        = 6u;
constexpr uint32_t kPasAdspDtb     = 36u;

constexpr uint32_t kBcmCommit      = 1u << 30;
constexpr uint32_t kBcmValid       = 1u << 29;
constexpr uint32_t kBcmVoteMax     = 0x3fffu;

constexpr uint32_t kSpiIpcc        = 246u; // 0xf6 -> intid 278
constexpr uint32_t kSpiRsc         = 5u;   // intid 37

constexpr uint32_t kClientAop      = 0u;
constexpr uint32_t kClientAdsp     = 3u;
constexpr uint32_t kClientSoccp    = 13u;  // 0x0d
constexpr uint32_t kClientWpss     = 17u;  // 0x11

constexpr uint16_t kPidAdsp        = 2u;
constexpr uint16_t kPidWpss        = 13u;
constexpr uint16_t kPidSoccp       = 19u;  // 0x13

constexpr uint16_t kAdspSmp2pIn    = 443u; // 0x1bb
constexpr uint16_t kAdspSmp2pOut   = 429u; // 0x1ad
constexpr uint16_t kAdspCrashItem  = 423u;
constexpr uint16_t kSoccpSmp2pIn   = 617u; // 0x269
constexpr uint16_t kSoccpSmp2pOut  = 616u; // 0x268
constexpr uint16_t kSoccpCrashItem = 656u;
constexpr uint16_t kWpssSmp2pIn    = 617u;
constexpr uint16_t kWpssSmp2pOut   = 616u;
constexpr uint16_t kWpssCrashItem  = 626u; // Qualcomm WPSS_CRASH_REASON_SMEM (605 is subsystem sleep stats!)

constexpr uint16_t kItemGlinkDesc  = 478u;
constexpr uint16_t kItemGlinkTx    = 479u;
constexpr uint16_t kItemGlinkRx    = 480u;
constexpr uint32_t kGlinkFifoSize  = 0x4000u;

constexpr uint32_t kSmp2pFatal     = 1u << 0;
constexpr uint32_t kSmp2pReady     = 1u << 1;
constexpr uint32_t kSmp2pHandover  = 1u << 2;

constexpr uint32_t kEvAop          = 1u << 0;
constexpr uint32_t kEvRsc          = 1u << 1;
constexpr uint32_t kEvSoccpSmp2p   = 1u << 2;
constexpr uint32_t kEvSoccpGlink   = 1u << 3;
constexpr uint32_t kEvAdspSmp2p    = 1u << 4;
constexpr uint32_t kEvAdspGlink    = 1u << 5;
constexpr uint32_t kEvSend         = 1u << 6;
constexpr uint32_t kEvCmd          = 1u << 7;
constexpr uint32_t kEvWpssSmp2p    = 1u << 8;
constexpr uint32_t kEvWpssGlink    = 1u << 9;

constexpr unsigned kMaxClients     = 8u;
constexpr unsigned kQueueDepth     = 24u;

// Gunyah EL2 ISV=1 safe single-instruction MMIO load/store (zero post-increment writeback)
static inline uint32_t mmioRd32(volatile uint8_t *base, uint64_t off) {
    uint32_t v;
    uintptr_t addr = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(addr) : "memory");
    return v;
}

static inline void mmioWr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    uintptr_t addr = reinterpret_cast<uintptr_t>(base) + static_cast<uintptr_t>(off);
    __asm__ volatile("str %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(addr) : "memory");
}

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    bool open(uint64_t phys, uint64_t size, IOOptionBits cache = kIOMapInhibitCache) {
        if (va) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
        if (!mem) return false;
        map = mem->map(kIOMapAnywhere | cache);
        mem->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
    }
};

struct Msg {
    uint32_t length;
    uint8_t data[OPD2515_GLINK_MAX_MSG];
};

} // namespace

struct OpdGlinkHandle {
    OpdGlinkEdgeId edge;
    char name[QCOM_GLINK_NAME];
    uint32_t intent_size;
    uint32_t intent_count;
    int initiator;
    OpdGlinkClient client;
    void *context;
    uint8_t *storage;
    QcomGlinkChannel *glink;
    Msg *queue;
    uint32_t head;
    uint32_t count;
};

namespace {

Window gSmemW, gMutexW, gIpccW, gAossW, gRscW;
QcomSmem gSmem;
QcomRscLayout gRscLayout;
QcomQmp gQmp;
bool gMapped = false;
bool gIrqsAttached = false;
bool gQmpOpen = false;
uint32_t gRscIrqBits = 0;

struct EdgeState {
    OpdGlinkEdgeId id;
    const char *label;
    uint16_t remotePid;
    uint32_t ipccClient;
    uint16_t smp2pInId;
    uint16_t smp2pOutId;
    QcomSmemPartition part;
    bool partValid;
    QcomSmp2p p2p;
    int stopEntry;
    int wakeEntry;
    uint32_t slaveBits;
    bool handedOver;
    QcomGlink glink;
    bool glinkStarted;
    uint32_t rxIrqs;
    uint32_t smp2pIrqs;
};

EdgeState gEdges[3] = {
    { OPD_EDGE_SOCCP, "soccp", kPidSoccp, kClientSoccp, kSoccpSmp2pIn, kSoccpSmp2pOut, {}, false, {}, -1, -1, 0, false, {}, false, 0, 0 },
    { OPD_EDGE_ADSP,  "adsp",  kPidAdsp,  kClientAdsp,  kAdspSmp2pIn,  kAdspSmp2pOut,  {}, false, {}, -1, -1, 0, false, {}, false, 0, 0 },
    { OPD_EDGE_WPSS,  "wpss",  kPidWpss,  kClientWpss,  kWpssSmp2pIn,  kWpssSmp2pOut,  {}, false, {}, -1, -1, 0, false, {}, false, 0, 0 },
};

OpdGlinkHandle gClients[kMaxClients];
uint32_t gClientCount = 0;
IOLock *gClientLock = nullptr;
uint8_t *gWpssBigTxBuf = nullptr;
uint32_t gWpssBigTxLen = 0;

volatile uint32_t gPending = 0;
volatile uint32_t gRscDone = 0;
volatile uint32_t gIpccIrqCount = 0;
volatile uint32_t gIpccUnknownId = 0;

// Command dispatch from USB-C serial to our worker thread
enum CmdKind : uint32_t {
    kCmdNone        = 0,
    kCmdSurvey      = 1,
    kCmdSoccp       = 2,
    kCmdSoccpWake   = 3,
    kCmdAdsp        = 4,
    kCmdGpr         = 5,
    kCmdBatDump     = 6,
    kCmdBatScan     = 7,
    kCmdTfa         = 8,
    kCmdTzLog       = 9,
    kCmdWpss        = 10,
    kCmdTfaId       = 11,
    kCmdTfaRead     = 12,
    kCmdTfaWrite    = 13,
    kCmdTfaRst      = 14,
    kCmdAudioProbe  = 15,
    kCmdSmmu        = 16,
    kCmdTfaScan     = 17,
    kCmdTfaDump     = 18,
    kCmdTfaInit     = 19,
    kCmdTfaUp       = 20,
    kCmdTfaDown     = 21,
    kCmdAudioStart  = 22,
    kCmdAudioStop   = 23,
    kCmdAudioBeep   = 24,
    kCmdAudioStatus = 25,
    kCmdSpeakerUp   = 26,
    kCmdWpssStop    = 27,
    kCmdQmpSend     = 28,
    kCmdWpssRestart = 29,
    kCmdWpssSocWake = 30,
    kCmdDpAudioStatus = 31,
    kCmdDpAudioBeep   = 32,
    kCmdDpAudioStop   = 33,
};
constexpr uint32_t kCmdRingCap   = 16u;
IOSimpleLock *gCmdLock           = nullptr;
IOLock   *gCmdApiLock            = nullptr;
IOLock   *gRpmhLock              = nullptr;
uint32_t gCmdRing[kCmdRingCap]   = {};
uint32_t gCmdHead                = 0u;
uint32_t gCmdCount               = 0u;
volatile uint32_t gCmdDropCount  = 0u;
volatile uint32_t gRpmhDone0Cnt  = 0u;
uint32_t gCe0RefCount            = 0u;
char     gQmpArgMsg[96]          = {};
volatile int32_t  gQmpArgRc      = 0;
volatile uint32_t gQmpDoneSeq    = 0;

bool enqueueCmd(uint32_t cmd) {
    if (!gCmdLock || cmd == kCmdNone) return false;
    bool ok = false;
    IOSimpleLockLock(gCmdLock);
    if (gCmdCount < kCmdRingCap) {
        gCmdRing[(gCmdHead + gCmdCount) % kCmdRingCap] = cmd;
        gCmdCount++;
        ok = true;
    } else {
        __atomic_fetch_add(&gCmdDropCount, 1u, __ATOMIC_RELAXED);
    }
    IOSimpleLockUnlock(gCmdLock);
    if (!ok) {
        sm8845_usbcon_printf("[rproc] WARNING: cmd ring full, dropped cmd=%u (drops=%u)\r\n", cmd, gCmdDropCount);
    }
    return ok;
}

bool dequeueCmd(uint32_t *outCmd) {
    if (!gCmdLock || !outCmd) return false;
    bool ok = false;
    IOSimpleLockLock(gCmdLock);
    if (gCmdCount > 0u) {
        *outCmd = gCmdRing[gCmdHead];
        gCmdHead = (gCmdHead + 1u) % kCmdRingCap;
        gCmdCount--;
        ok = true;
    }
    IOSimpleLockUnlock(gCmdLock);
    return ok;
}
bool     gWpssForceColdBoot     = false;
int      gWpssWlanEntry         = -1;
int      gWpssSocWakeEntry      = -1;
int      gWpssEpPsEntry         = -1;
uint16_t gWpssSocWakeSeq        = 0u;
uint16_t gWpssEpPsSeq           = 0u;
uint32_t gWpssInWlanLast        = 0u;
uint32_t gWpssInSocWakeLast     = 0u;
volatile uint32_t gWpssSocWakeAckSeq = 0u;
volatile uint32_t gWpssSocWakeArg    = 0u;
volatile int32_t  gWpssSocWakeRc     = 0;
volatile uint32_t gWpssSocWakeDoneSeq = 0u;
volatile uint32_t gTfaArgAddr   = 0x34u;
volatile uint32_t gTfaArgReg    = 0x03u;
volatile uint32_t gTfaArgVal    = 0u;
volatile uint32_t gAudArgMs     = 1500u;
volatile uint32_t gAudSdLine    = 2u; // 2=SD1 (GPIO124, hardware-verified on OPD2515 Boot #60), 1=SD0, 3=SD0|SD1
volatile uint32_t gAudI2sFunc   = 1u; // TLMM mux function for GPIO 121..124 (i2s1_*)

void wakeWorker(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gPending);
}

uint32_t waitEvents(uint32_t ms) {
    uint32_t bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout((event_t)&gPending, THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
    if (bits) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return bits;
    }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&gPending, 0, __ATOMIC_ACQ_REL);
}

void ringIpcc(uint32_t client, uint32_t signal) {
    mmioWr32(gIpccW.va, QCOM_IPCC_SEND, qcom_ipcc_id(client, signal));
}

void kickAop(void *) { ringIpcc(kClientAop, QCOM_IPCC_SIGNAL_GLINK_QMP); }
void kickEdgeGlink(void *ctx) {
    EdgeState *e = static_cast<EdgeState *>(ctx);
    ringIpcc(e->ipccClient, QCOM_IPCC_SIGNAL_GLINK_QMP);
}
void kickEdgeSmp2p(EdgeState &e) {
    ringIpcc(e.ipccClient, QCOM_IPCC_SIGNAL_SMP2P);
}

void ipccIrqHandler(void *) {
    uint32_t bits = 0;
    for (unsigned n = 0; n < 32; ++n) {
        const uint32_t id = mmioRd32(gIpccW.va, QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        mmioWr32(gIpccW.va, QCOM_IPCC_RECV_CLEAR, id);
        if (id == qcom_ipcc_id(kClientAop, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            bits |= kEvAop;
        } else if (id == qcom_ipcc_id(kClientSoccp, QCOM_IPCC_SIGNAL_SMP2P)) {
            gEdges[OPD_EDGE_SOCCP].smp2pIrqs++;
            bits |= kEvSoccpSmp2p;
        } else if (id == qcom_ipcc_id(kClientSoccp, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            gEdges[OPD_EDGE_SOCCP].rxIrqs++;
            bits |= kEvSoccpGlink;
        } else if (id == qcom_ipcc_id(kClientAdsp, QCOM_IPCC_SIGNAL_SMP2P)) {
            gEdges[OPD_EDGE_ADSP].smp2pIrqs++;
            bits |= kEvAdspSmp2p;
        } else if (id == qcom_ipcc_id(kClientAdsp, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            gEdges[OPD_EDGE_ADSP].rxIrqs++;
            bits |= kEvAdspGlink;
        } else if (id == qcom_ipcc_id(kClientWpss, QCOM_IPCC_SIGNAL_SMP2P)) {
            gEdges[OPD_EDGE_WPSS].smp2pIrqs++;
            bits |= kEvWpssSmp2p;
        } else if (id == qcom_ipcc_id(kClientWpss, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            gEdges[OPD_EDGE_WPSS].rxIrqs++;
            bits |= kEvWpssGlink;
        } else {
            gIpccUnknownId = id;
        }
    }
    __atomic_fetch_add(&gIpccIrqCount, 1u, __ATOMIC_RELAXED);
    if (bits) wakeWorker(bits);
}

void rscIrqHandler(void *) {
    const uint32_t st = mmioRd32(gRscW.va, kRscTcsOff + gRscLayout.irq_status) & gRscIrqBits;
    if (!st) return;
    mmioWr32(gRscW.va, kRscTcsOff + gRscLayout.irq_clear, st);
    __atomic_fetch_or(&gRscDone, st, __ATOMIC_RELEASE);
    wakeWorker(kEvRsc);
}

bool ensureMapped() {
    if (gMapped) return true;
    if (!gSmemW.open(kSmemPhys, kSmemSize) ||
        !gMutexW.open(kTcsrMutex3Phys, 0x1000) ||
        !gIpccW.open(kIpccPhys, 0x1000) ||
        !gAossW.open(kAossPhys, 0x1000) ||
        !gRscW.open(kRscDrv2Phys, 0x10000)) {
        sm8845_usbcon_printf("[rproc] MMIO map failed\r\n");
        return false;
    }
    gSmem = { gSmemW.va, static_cast<uint32_t>(kSmemSize) };
    gRscLayout = qcom_rsc_layout(mmioRd32(gRscW.va, 0));
    gMapped = true;
    return true;
}

bool ensureIrqs() {
    if (gIrqsAttached) return true;
    uint32_t rb = 0;
    uint64_t rt = 0;
    IOReturn kr = kIOReturnNotReady;
    for (unsigned tries = 0; tries < 60; ++tries) {
        kr = armcpu_spi_attach(32u + kSpiIpcc, false, ipccIrqHandler, nullptr, &rb, &rt);
        if (kr != kIOReturnNotReady) break;
        IOSleep(250);
    }
    if (kr != kIOReturnSuccess) {
        sm8845_usbcon_printf("[rproc] IPCC SPI %u attach failed kr=0x%x\r\n", kSpiIpcc, kr);
        return false;
    }
    IOReturn krRsc = armcpu_spi_attach(32u + kSpiRsc, false, rscIrqHandler, nullptr, &rb, &rt);
    sm8845_usbcon_printf("[rproc] IRQs attached: IPCC SPI %u OK, RSC SPI %u kr=0x%x\r\n", kSpiIpcc, kSpiRsc, krRsc);
    const uint32_t enableIds[] = {
        qcom_ipcc_id(kClientAop,   QCOM_IPCC_SIGNAL_GLINK_QMP),
        qcom_ipcc_id(kClientSoccp, QCOM_IPCC_SIGNAL_SMP2P),
        qcom_ipcc_id(kClientSoccp, QCOM_IPCC_SIGNAL_GLINK_QMP),
        qcom_ipcc_id(kClientAdsp,  QCOM_IPCC_SIGNAL_SMP2P),
        qcom_ipcc_id(kClientAdsp,  QCOM_IPCC_SIGNAL_GLINK_QMP),
        qcom_ipcc_id(kClientWpss,  QCOM_IPCC_SIGNAL_SMP2P),
        qcom_ipcc_id(kClientWpss,  QCOM_IPCC_SIGNAL_GLINK_QMP),
    };
    for (uint32_t id : enableIds) mmioWr32(gIpccW.va, QCOM_IPCC_RECV_ENABLE, id);
    gIrqsAttached = true;
    return true;
}

bool lockSmem() {
    for (unsigned i = 0; i < 1000; ++i) {
        mmioWr32(gMutexW.va, 0, 1u);
        if (mmioRd32(gMutexW.va, 0) == 1u) return true;
        IODelay(10);
    }
    return false;
}

void unlockSmem() {
    mmioWr32(gMutexW.va, 0, 0u);
}

int allocSmemItem(const QcomSmemPartition &part, uint16_t itemId, uint32_t size) {
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(&gSmem, &part, itemId, size);
    unlockSmem();
    return (rc == QcomSmemExists) ? 0 : rc;
}

volatile uint8_t *findSmemItem(const QcomSmemPartition &part, uint16_t itemId, uint32_t *outSize) {
    uint32_t at = 0, sz = 0;
    if (qcom_smem_find(&gSmem, &part, itemId, &at, &sz) != QcomSmemOk) return nullptr;
    if (outSize) *outSize = sz;
    return gSmemW.va + at;
}

void dumpCrashReason(const char *tag, uint16_t itemId, const QcomSmemPartition *edgePart = nullptr) {
    QcomSmemPartition global = {};
    uint32_t at = 0, sz = 0;
    const char *where = nullptr;
    if (edgePart && qcom_smem_find(&gSmem, edgePart, itemId, &at, &sz) == QcomSmemOk && sz) {
        where = "edge";
    } else if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) == QcomSmemOk &&
               qcom_smem_find(&gSmem, &global, itemId, &at, &sz) == QcomSmemOk && sz) {
        where = "global";
    }
    if (!where) {
        sm8845_usbcon_printf("[rproc] %s crash reason (item %u): not found in SMEM\r\n", tag, itemId);
        return;
    }
    // Wait briefly if the remoteproc just raised fatal SMP2P and is still flushing SMEM crash string.
    uint32_t probeLen = sz < 64u ? sz : 64u;
    uint32_t nz = 0;
    for (uint32_t i = 0; i < probeLen; ++i) {
        if (gSmemW.va[at + i] != 0u) nz++;
    }
    if (nz <= 2u) {
        IOSleep(80);
    }
    uint8_t raw[128];
    uint32_t copyLen = sz < sizeof(raw) ? sz : static_cast<uint32_t>(sizeof(raw));
    for (uint32_t i = 0; i < copyLen; ++i) raw[i] = gSmemW.va[at + i];

    char text[129];
    size_t out = 0;
    uint32_t lastPrint = 0;
    for (uint32_t i = 0; i < copyLen; ++i) {
        if (raw[i] >= 32u && raw[i] < 127u) lastPrint = i + 1u;
    }
    for (uint32_t i = 0; i < lastPrint && out < sizeof(text) - 1u; ++i) {
        const uint8_t b = raw[i];
        if (b >= 32u && b < 127u) text[out++] = static_cast<char>(b);
        else if (out > 0u && text[out - 1u] != ' ') text[out++] = ' ';
    }
    text[out] = 0;
    sm8845_usbcon_printf("[rproc] %s crash reason (item %u %s sz=%u): '%s'\r\n",
                         tag, itemId, where, sz, out ? text : "<empty>");
    uint32_t hexLen = copyLen < 64u ? copyLen : 64u;
    sm8845_usbcon_printf("[rproc] %s item %u hex(%uB):", tag, itemId, hexLen);
    for (uint32_t i = 0; i < hexLen; ++i) {
        sm8845_usbcon_printf(" %02x", raw[i]);
    }
    sm8845_usbcon_printf("\r\n");
}

__attribute__((noinline))
void dumpSmemTextItem(const char *tag, uint16_t itemId, const QcomSmemPartition *edgePart) {
    if (!gSmemW.va || !edgePart) return;
    uint32_t at = 0, sz = 0;
    if (qcom_smem_find(&gSmem, edgePart, itemId, &at, &sz) != QcomSmemOk || sz == 0u) return;
    uint32_t limit = sz < 4096u ? sz : 4096u;
    sm8845_usbcon_printf("[rproc] %s SMEM item %u full text (sz=%u):\r\n", tag, itemId, sz);
    char line[112];
    uint32_t n = 0u, lines = 0u;
    for (uint32_t i = 0u; i <= limit && lines < 48u; ++i) {
        uint8_t b = (i < limit) ? gSmemW.va[at + i] : 0u;
        bool printable = (b >= 32u && b < 127u);
        if (printable && n < sizeof(line) - 1u) {
            line[n++] = static_cast<char>(b);
            continue;
        }
        if (n > 0u) {
            line[n] = '\0';
            sm8845_usbcon_printf("[rproc]   |%s\r\n", line);
            n = 0u;
            lines++;
        }
        if (printable && n < sizeof(line) - 1u) {
            line[n++] = static_cast<char>(b);
        }
    }
}

void dumpSmemPartitionScan(const char *tag, const QcomSmemPartition &p) {
    if (!gSmemW.va) return;
    const uint32_t end = qcom_smem_read32(&gSmem, p.offset + 12u);
    sm8845_usbcon_printf("[rproc] %s SMEM partition (0x%x sz=0x%x cl=%u uncached_end=0x%x cached_start=0x%x):\r\n",
                         tag, p.offset, p.size, p.cacheline, end, qcom_smem_read32(&gSmem, p.offset + 16u));
    uint32_t at = 32u;
    unsigned n = 0;
    while (at + 16u <= end && at < p.size && n < 48u) {
        const uint32_t w0 = qcom_smem_read32(&gSmem, p.offset + at);
        const uint32_t bytes = qcom_smem_read32(&gSmem, p.offset + at + 4u);
        const uint32_t pads = qcom_smem_read32(&gSmem, p.offset + at + 8u);
        if ((w0 & 0xffffu) != 0xa5a5u) break;
        const uint16_t item = static_cast<uint16_t>(w0 >> 16);
        const uint32_t padHdr = pads >> 16;
        const uint32_t padDat = pads & 0xffffu;
        if (padDat > bytes || at + 16u + padHdr + bytes > end) break;
        const uint32_t dataOff = p.offset + at + 16u + padHdr;
        const uint32_t dataSz = bytes - padDat;
        char txt[65];
        size_t o = 0;
        uint32_t nPrint = 0;
        uint32_t scanN = dataSz < 64u ? dataSz : 64u;
        for (uint32_t i = 0; i < scanN && o < 64u; ++i) {
            uint8_t b = gSmemW.va[dataOff + i];
            if (b >= 32u && b < 127u) { txt[o++] = static_cast<char>(b); nPrint++; }
            else if (b == 0u) break;
        }
        txt[o] = 0;
        sm8845_usbcon_printf("[rproc]   uncached item=%u sz=%u%s%s%s\r\n",
                             item, dataSz, nPrint >= 4u ? " '" : "", nPrint >= 4u ? txt : "", nPrint >= 4u ? "'" : "");
        at += 16u + padHdr + bytes;
        n++;
    }
    const uint32_t cl = p.cacheline ? p.cacheline : 8u;
    const uint32_t hdr = (16u + cl - 1u) & ~(cl - 1u);
    const uint32_t last = qcom_smem_read32(&gSmem, p.offset + 16u);
    if (p.size >= hdr) {
        uint32_t e = p.size - hdr;
        unsigned nc = 0;
        while (e > last && nc < 48u) {
            const uint32_t w0 = qcom_smem_read32(&gSmem, p.offset + e);
            const uint32_t bytes = qcom_smem_read32(&gSmem, p.offset + e + 4u);
            const uint32_t pads = qcom_smem_read32(&gSmem, p.offset + e + 8u);
            if ((w0 & 0xffffu) != 0xa5a5u || bytes > e || (pads & 0xffffu) > bytes) break;
            const uint16_t item = static_cast<uint16_t>(w0 >> 16);
            const uint32_t dataOff = p.offset + e - bytes;
            const uint32_t dataSz = bytes - (pads & 0xffffu);
            char txt[65];
            size_t o = 0;
            uint32_t nPrint = 0;
            uint32_t scanN = dataSz < 64u ? dataSz : 64u;
            for (uint32_t i = 0; i < scanN && o < 64u; ++i) {
                uint8_t b = gSmemW.va[dataOff + i];
                if (b >= 32u && b < 127u) { txt[o++] = static_cast<char>(b); nPrint++; }
                else if (b == 0u) break;
            }
            txt[o] = 0;
            sm8845_usbcon_printf("[rproc]   cached   item=%u sz=%u%s%s%s\r\n",
                                 item, dataSz, nPrint >= 4u ? " '" : "", nPrint >= 4u ? txt : "", nPrint >= 4u ? "'" : "");
            if (e < bytes + hdr) break;
            e -= bytes + hdr;
            nc++;
        }
    }
}

// ---- Forward declarations for event pumping ----
void serviceEvents(uint32_t bits);

template <typename F>
bool waitUntil(uint32_t ms, F done) {
    uint64_t deadline = 0;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    while (!done()) {
        const uint64_t now = mach_absolute_time();
        if (now >= deadline) return done();
        uint64_t leftNs = 0;
        absolutetime_to_nanoseconds(deadline - now, &leftNs);
        uint32_t waitMs = static_cast<uint32_t>(leftNs / 1000000ULL) + 1u;
        if (waitMs > 50u) waitMs = 50u;
        serviceEvents(waitEvents(waitMs));
    }
    return true;
}

// ---- RPMh proxy votes on active TCS #1 (TouchProbe owns TCS #2) ----
bool readCmdDbCopy(uint8_t *copy) {
    Window db;
    if (!db.open(kCmdDbPhys, kCmdDbSize)) return false;
    for (uint64_t i = 0; i < kCmdDbSize; i += 4) {
        const uint32_t w = mmioRd32(db.va, i);
        memcpy(copy + i, &w, 4);
    }
    db.close();
    return true;
}

QcomRpmhResource gLcx = {}, gLmx = {}, gCx = {}, gMx = {}, gCe0 = {}, gLp0 = {};
bool gAdspRailsResolved = false;
bool gWpssRailsResolved = false;

int rpmhVoteN(const uint32_t *addrs, const uint32_t *vals, unsigned count, const char *tag) {
    // Route all TCS #1 active votes through gRpmhLock-serialized rpmhDirectTcs1()
    // (never calls serviceEvents() while TCS #1 is active, preventing cross-thread
    // stomp and recursive SMP2P-handover re-entry).
    return rpmhDirectTcs1(addrs, vals, count, tag);
}

int voteBcm(const char *name, uint32_t addr, bool up) {
    if (!addr) {
        sm8845_usbcon_printf("[rproc] RPMh BCM %s not in cmd-db, skipped\r\n", name);
        return -2;
    }
    if (name && strcmp(name, "CE0") == 0) {
        bool sendHw = false;
        if (gRpmhLock) IOLockLock(gRpmhLock);
        if (up) {
            if (gCe0RefCount == 0u) sendHw = true;
            gCe0RefCount++;
        } else if (gCe0RefCount > 0u) {
            gCe0RefCount--;
            if (gCe0RefCount == 0u) sendHw = true;
        }
        if (gRpmhLock) IOLockUnlock(gRpmhLock);
        if (!sendHw) return 0;
    }
    const uint32_t val = up ? (kBcmCommit | kBcmValid | kBcmVoteMax) : kBcmCommit;
    char tag[48];
    snprintf(tag, sizeof(tag), "BCM %s@0x%x=%s(0x%x)", name, addr, up ? "MAX" : "REL", val);
    return rpmhVoteN(&addr, &val, 1u, tag);
}

int voteAdspRails(uint32_t lcxIdx, uint32_t lmxIdx) {
    const uint32_t addrs[2] = { gLcx.address, gLmx.address };
    const uint32_t vals[2]  = { lcxIdx, lmxIdx };
    char tag[64];
    snprintf(tag, sizeof(tag), "lcx=%u(0x%x) lmx=%u(0x%x)", lcxIdx, gLcx.address, lmxIdx, gLmx.address);
    return rpmhVoteN(addrs, vals, 2u, tag);
}

int voteWpssRails(uint32_t cxIdx, uint32_t mxIdx) {
    const uint32_t addrs[2] = { gCx.address, gMx.address };
    const uint32_t vals[2]  = { cxIdx, mxIdx };
    char tag[64];
    snprintf(tag, sizeof(tag), "cx=%u(0x%x) mx=%u(0x%x)", cxIdx, gCx.address, mxIdx, gMx.address);
    return rpmhVoteN(addrs, vals, 2u, tag);
}

// ---- SCM PAS calls ----
struct ScmResult { int64_t x0; uint64_t x1; };
ScmResult callScm(uint32_t command, uint32_t arginfo, uint64_t a, uint64_t b, uint64_t c) {
    ScmResult res = { -1, 0 };
    for (unsigned busy = 0; busy < 20; ++busy) {
        uint64_t fn = qcom_scm_fn(QCOM_SCM_SVC_PIL, command);
        uint64_t session = 0;
        unsigned resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = 0;
            register uint64_t x6 __asm__("x6") = session;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :
                             : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            res = { static_cast<int64_t>(x0), x1 };
            if (static_cast<int64_t>(x0) != QCOM_SCM_INTERRUPTED || ++resumes > 100000u) break;
            fn = QCOM_SCM_INTERRUPTED;
            session = x6;
        }
        if (res.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    return res;
}

void cleanToPoc(const void *start, size_t length) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4u) << ((ctr >> 16) & 15u);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1u);
         a < reinterpret_cast<uintptr_t>(start) + length; a += line) {
        __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" : : : "memory");
}

struct FwImg {
    void *file = nullptr;
    uint64_t size = 0;
    QcomMdtImage mdt = {};
    IOBufferMemoryDescriptor *meta = nullptr;
};
FwImg gDtbImg, gMainImg;

int fwReadCb(void *ctx, uint64_t off, void *to, size_t len) {
    return opd2515_fw_read(ctx, off, to, len);
}

void releaseFwImg(FwImg &img) {
    if (img.file) { opd2515_fw_close(img.file); img.file = nullptr; }
    if (img.meta) { img.meta->release(); img.meta = nullptr; }
    img.size = 0;
}

int openFwImg(FwImg &img, const char *spec) {
    int rc = opd2515_fw_open(spec, &img.file, &img.size);
    if (rc) { img.file = nullptr; return rc; }
    rc = qcom_mdt_parse(&img.mdt, img.size, fwReadCb, img.file);
    return rc ? (1000 - rc) : 0;
}

int authFwHeader(FwImg &img, uint32_t pasId, uint64_t base) {
    const uint64_t bytes = qcom_mdt_metadata_size(&img.mdt);
    img.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        bytes, 0xfffffffffffff000ULL);
    if (!img.meta || img.meta->prepare() != kIOReturnSuccess) return -12;
    uint8_t *va = static_cast<uint8_t *>(img.meta->getBytesNoCopy());
    if (qcom_mdt_metadata(&img.mdt, fwReadCb, img.file, va, bytes)) return -5;
    cleanToPoc(va, bytes);
    const uint64_t phys = img.meta->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    ScmResult r = callScm(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pasId, phys, 0);
    if (r.x0 != 0 || r.x1 != 0) {
        sm8845_usbcon_printf("[rproc] PAS_INIT_IMAGE pas=%u failed x0=%lld x1=0x%llx\r\n",
                             pasId, (long long)r.x0, (unsigned long long)r.x1);
        return -1;
    }
    if (img.mdt.relocatable) {
        const uint64_t span = qcom_mdt_span(&img.mdt);
        r = callScm(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), pasId, base, span);
        if (r.x0 != 0 || r.x1 != 0) {
            sm8845_usbcon_printf("[rproc] PAS_MEM_SETUP pas=%u base=0x%llx span=0x%llx failed x0=%lld x1=0x%llx\r\n",
                                 pasId, (unsigned long long)base, (unsigned long long)span,
                                 (long long)r.x0, (unsigned long long)r.x1);
            return -2;
        }
    }
    return 0;
}

int loadFwSegments(FwImg &img, uint64_t base, uint64_t size) {
    Window region;
    if (!region.open(base, size, kIOMapWriteCombineCache)) return -12;
    constexpr size_t kChunk = 256u * 1024u;
    uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < img.mdt.count; ++i) {
        const QcomMdtSegment &s = img.mdt.segment[i];
        uint64_t at = 0;
        if (!s.load) continue;
        if (qcom_mdt_place(&img.mdt, i, base, size, &at)) { rc = -7; break; }
        uint8_t *to = const_cast<uint8_t *>(region.va) + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = (s.file_size - done < kChunk) ? static_cast<size_t>(s.file_size - done) : kChunk;
            if (opd2515_fw_read(img.file, s.file_offset + done, bounce, n)) { rc = -5; break; }
            memcpy(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size) {
            bzero(to + s.file_size, static_cast<size_t>(s.memory_size - s.file_size));
        }
    }
    __asm__ volatile("dsb sy" : : : "memory");
    if (bounce) IOFreeData(bounce, kChunk);
    region.close();
    return rc;
}

// ---- GLINK client glue ----
void glinkStateCb(void *ctx, QcomGlinkChannel *, int up) {
    OpdGlinkHandle *h = static_cast<OpdGlinkHandle *>(ctx);
    sm8845_usbcon_printf("[rproc] GLINK edge=%s chan='%s' state=%s\r\n",
                         gEdges[h->edge].label, h->name, up ? "UP" : "DOWN");
    if (h->client.state) h->client.state(h->context, up);
}

void glinkRecvCb(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    OpdGlinkHandle *h = static_cast<OpdGlinkHandle *>(ctx);
    if (h->client.receive) h->client.receive(h->context, data, len);
}

void applyEdgeClients(EdgeState &e) {
    if (!e.glinkStarted) return;
    const QcomGlinkClient glue = { glinkStateCb, glinkRecvCb };
    IOLockLock(gClientLock);
    for (unsigned i = 0; i < gClientCount; ++i) {
        OpdGlinkHandle &c = gClients[i];
        if (c.edge == e.id && !c.glink) {
            c.glink = qcom_glink_channel(&e.glink, c.name, c.intent_size, c.intent_count,
                                         c.storage, &glue, &c, c.initiator);
        }
    }
    IOLockUnlock(gClientLock);
}

void pumpEdgeSends(EdgeState &e) {
    if (!e.glinkStarted) return;
    for (unsigned i = 0; i < gClientCount; ++i) {
        OpdGlinkHandle &c = gClients[i];
        if (c.edge != e.id || !c.glink || !c.glink->up) continue;
        for (;;) {
            IOLockLock(gClientLock);
            if (!c.count) { IOLockUnlock(gClientLock); break; }
            Msg *m = &c.queue[c.head];
            IOLockUnlock(gClientLock);
            const int rc = qcom_glink_send(&e.glink, c.glink, m->data, m->length);
            if (rc != QcomGlinkOk) break;
            IOLockLock(gClientLock);
            c.head = (c.head + 1u) % kQueueDepth;
            c.count--;
            IOLockUnlock(gClientLock);
        }
        if (e.id == OPD_EDGE_WPSS && strcmp(c.name, "IPCRTR") == 0) {
            IOLockLock(gClientLock);
            uint32_t bigLen = gWpssBigTxLen;
            uint8_t *bigBuf = gWpssBigTxBuf;
            IOLockUnlock(gClientLock);
            if (bigLen && bigBuf) {
                const int rc = qcom_glink_send(&e.glink, c.glink, bigBuf, bigLen);
                if (rc == QcomGlinkOk) {
                    IOLockLock(gClientLock);
                    gWpssBigTxLen = 0;
                    IOLockUnlock(gClientLock);
                } else if (rc != QcomGlinkAgain) {
                    sm8845_usbcon_printf("[rproc] WPSS big TX failed rc=%d len=%u\r\n", rc, bigLen);
                    IOLockLock(gClientLock);
                    gWpssBigTxLen = 0;
                    IOLockUnlock(gClientLock);
                }
            }
        }
    }
}

void serviceEdgeSmp2p(EdgeState &e) {
    if (!e.partValid) return;
    if (!e.p2p.in) {
        volatile uint8_t *in = findSmemItem(e.part, e.smp2pInId, nullptr);
        if (!in) return;
        e.p2p.in = reinterpret_cast<volatile uint32_t *>(in);
    }
    uint32_t val = 0, changed = 0;
    if (qcom_smp2p_service(&e.p2p, "slave-kernel", &val, &changed)) {
        kickEdgeSmp2p(e);
    }
    if (changed) {
        sm8845_usbcon_printf("[rproc] %s SMP2P slave-kernel=0x%x (chg=0x%x)\r\n", e.label, val, changed);
    }
    e.slaveBits = val;
    if ((changed & val & kSmp2pFatal)) {
        const uint16_t ci = (e.id == OPD_EDGE_ADSP) ? kAdspCrashItem :
                            (e.id == OPD_EDGE_WPSS) ? kWpssCrashItem : kSoccpCrashItem;
        dumpCrashReason(e.label, ci, e.partValid ? &e.part : nullptr);
        if (e.id == OPD_EDGE_WPSS && e.partValid) {
            dumpSmemPartitionScan("wpss-fatal", e.part);
            dumpSmemTextItem("wpss-fatal", 611u, &e.part);
        }
    }
    if (e.id == OPD_EDGE_WPSS && e.p2p.in) {
        const int wIdx = qcom_smp2p_find_in(&e.p2p, "wlan");
        if (wIdx >= 0) {
            const uint32_t wVal = qcom_smp2p_in_value(&e.p2p, wIdx);
            const uint32_t wChg = wVal ^ gWpssInWlanLast;
            if (wChg) {
                gWpssInWlanLast = wVal;
                sm8845_usbcon_printf("[rproc] wpss SMP2P in 'wlan'=0x%x (chg=0x%x)\r\n", wVal, wChg);
            }
        }
        const int swIdx = qcom_smp2p_find_in(&e.p2p, "wlan_soc_wake");
        if (swIdx >= 0) {
            const uint32_t swVal = qcom_smp2p_in_value(&e.p2p, swIdx);
            const uint32_t swChg = swVal ^ gWpssInSocWakeLast;
            if (swChg) {
                gWpssInSocWakeLast = swVal;
                __atomic_fetch_add(&gWpssSocWakeAckSeq, 1u, __ATOMIC_ACQ_REL);
                sm8845_usbcon_printf("[rproc] wpss SMP2P in 'wlan_soc_wake'=0x%x (chg=0x%x)\r\n", swVal, swChg);
            }
        }
    }
    if (e.id == OPD_EDGE_ADSP && (val & kSmp2pHandover) && !e.handedOver) {
        e.handedOver = true;
        voteAdspRails(0, 0);
        voteBcm("LP0", gLp0.address, false);
        voteBcm("CE0", gCe0.address, false);
    }
    if (e.id == OPD_EDGE_WPSS && (val & kSmp2pHandover) && !e.handedOver) {
        e.handedOver = true;
        voteWpssRails(0, 0);
        voteBcm("CE0", gCe0.address, false);
    }
}

void serviceEdgeGlink(EdgeState &e) {
    if (!e.glinkStarted) return;
    if (!e.glink.rx.data) {
        uint32_t sz = 0;
        if (volatile uint8_t *rx = findSmemItem(e.part, kItemGlinkRx, &sz)) {
            qcom_glink_set_rx(&e.glink, rx, sz);
            sm8845_usbcon_printf("[rproc] %s GLINK RX FIFO attached (%u B)\r\n", e.label, sz);
        }
    }
    const uint32_t prevUnknown = e.glink.unknown_opens;
    const uint8_t prevVer = e.glink.version_agreed;
    qcom_glink_poll(&e.glink);
    pumpEdgeSends(e);
    if (!prevVer && e.glink.version_agreed) {
        sm8845_usbcon_printf("[rproc] %s GLINK VERSION AGREED (feat=0x%x)\r\n", e.label, e.glink.features);
    }
    if (e.glink.unknown_opens != prevUnknown) {
        sm8845_usbcon_printf("[rproc] %s GLINK remote opens (%u): %s\r\n",
                             e.label, e.glink.unknown_opens, e.glink.unknown_names);
    }
}

void serviceEvents(uint32_t bits) {
    if (bits & kEvAop) qcom_qmp_step(&gQmp);
    if (bits & (kEvSoccpSmp2p | kEvSoccpGlink)) serviceEdgeSmp2p(gEdges[OPD_EDGE_SOCCP]);
    if (bits & (kEvSoccpGlink | kEvSend)) {
        applyEdgeClients(gEdges[OPD_EDGE_SOCCP]);
        serviceEdgeGlink(gEdges[OPD_EDGE_SOCCP]);
    }
    if (bits & (kEvAdspSmp2p | kEvAdspGlink)) serviceEdgeSmp2p(gEdges[OPD_EDGE_ADSP]);
    if (bits & (kEvAdspGlink | kEvSend)) {
        applyEdgeClients(gEdges[OPD_EDGE_ADSP]);
        serviceEdgeGlink(gEdges[OPD_EDGE_ADSP]);
    }
    if (bits & (kEvWpssSmp2p | kEvWpssGlink)) serviceEdgeSmp2p(gEdges[OPD_EDGE_WPSS]);
    if (bits & (kEvWpssGlink | kEvSend)) {
        applyEdgeClients(gEdges[OPD_EDGE_WPSS]);
        serviceEdgeGlink(gEdges[OPD_EDGE_WPSS]);
    }
}

// ---- 100% READ-ONLY Survey (`rproc` / `rproc survey`) ----
void inspectPartitionReadOnly(const char *label, uint16_t pid, uint16_t smpIn, uint16_t smpOut) {
    QcomSmemPartition p = {};
    int rc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, pid, &p);
    if (rc != QcomSmemOk) {
        sm8845_usbcon_printf("[rproc] %-5s (pid=%2u): NO SMEM partition (rc=%d)\r\n", label, pid, rc);
        return;
    }
    uint32_t szIn = 0, szOut = 0, szDesc = 0, szTx = 0, szRx = 0;
    volatile uint8_t *vIn   = findSmemItem(p, smpIn, &szIn);
    (void)findSmemItem(p, smpOut, &szOut);
    volatile uint8_t *vDesc = findSmemItem(p, kItemGlinkDesc, &szDesc);
    (void)findSmemItem(p, kItemGlinkTx, &szTx);
    (void)findSmemItem(p, kItemGlinkRx, &szRx);

    int32_t slaveVal = -1;
    if (vIn) {
        QcomSmp2p view = {};
        view.in = reinterpret_cast<volatile uint32_t *>(vIn);
        view.local_pid = QCOM_SMEM_HOST_APPS;
        view.remote_pid = pid;
        if (qcom_smp2p_check_in(view.in, 0, pid) == 0) {
            int idx = qcom_smp2p_find_in(&view, "slave-kernel");
            if (idx >= 0) slaveVal = static_cast<int32_t>(qcom_smp2p_in_value(&view, idx));
        }
    }
    sm8845_usbcon_printf("[rproc] %-5s (pid=%2u): part off=0x%x sz=0x%x | smpIn(%u)=%uB smpOut(%u)=%uB slave=0x%x | glink desc=%uB tx=%uB rx=%uB\r\n",
                         label, pid, p.offset, p.size, smpIn, szIn, smpOut, szOut,
                         static_cast<unsigned>(slaveVal), szDesc, szTx, szRx);
    if (vDesc && szDesc >= 16) {
        sm8845_usbcon_printf("[rproc]   %s glink desc: tx(h=%u t=%u) rx(h=%u t=%u)\r\n",
                             label,
                             mmioRd32(vDesc, 0), mmioRd32(vDesc, 4),
                             mmioRd32(vDesc, 8), mmioRd32(vDesc, 12));
    }
}

void runSurveyReadOnly() {
    sm8845_usbcon_printf("\r\n[rproc] === OPD2515 Read-Only Remoteproc / SMEM / AOSS / RSC / Firmware Survey ===\r\n");
    if (!ensureMapped()) return;

    // 1. Complete SMEM $TOC dump (paced every 4 lines so USB-C CDC buffer never drops a line)
    const uint32_t toc = static_cast<uint32_t>(kSmemSize) - 0x1000u;
    const uint32_t magic = mmioRd32(gSmemW.va, toc);
    const uint32_t ver   = mmioRd32(gSmemW.va, toc + 4u);
    const uint32_t cnt   = mmioRd32(gSmemW.va, toc + 8u);
    sm8845_usbcon_printf("[rproc] SMEM $TOC: magic=0x%08x ver=%u entries=%u\r\n", magic, ver, cnt);
    if (magic == 0x434f5424u && cnt <= 64u) {
        for (uint32_t i = 0; i < cnt; ++i) {
            const uint32_t e = toc + 32u + i * 48u;
            const uint32_t off   = mmioRd32(gSmemW.va, e);
            const uint32_t sz    = mmioRd32(gSmemW.va, e + 4u);
            const uint32_t hosts = mmioRd32(gSmemW.va, e + 12u);
            sm8845_usbcon_printf("[rproc]   pt[%02u] hosts=(%u,%u) off=0x%06x sz=0x%06x\r\n",
                                 i, hosts & 0xffffu, hosts >> 16, off, sz);
            if ((i & 3u) == 3u) IOSleep(10);
        }
    }

    // 2. Inspect SOCCP, ADSP, WPSS SMEM partitions & existing SMP2P/GLINK items
    inspectPartitionReadOnly("SOCCP", kPidSoccp, kSoccpSmp2pIn, kSoccpSmp2pOut);
    inspectPartitionReadOnly("ADSP",  kPidAdsp,  kAdspSmp2pIn,  kAdspSmp2pOut);
    inspectPartitionReadOnly("WPSS",  kPidWpss,  kWpssSmp2pIn,  kWpssSmp2pOut);
    dumpCrashReason("ADSP", kAdspCrashItem);
    dumpCrashReason("SOCCP", kSoccpCrashItem);

    // 3. AOSS QMP & apps_rsc DRV2
    const uint32_t aossMagic = mmioRd32(gAossW.va, 0x00u);
    const uint32_t aossVer   = mmioRd32(gAossW.va, 0x04u);
    const uint32_t uLink     = mmioRd32(gAossW.va, 0x0cu);
    const uint32_t uCh       = mmioRd32(gAossW.va, 0x14u);
    const uint32_t mLink     = mmioRd32(gAossW.va, 0x24u);
    const uint32_t mCh       = mmioRd32(gAossW.va, 0x2cu);
    const uint32_t rscId     = mmioRd32(gRscW.va, 0x00u);
    sm8845_usbcon_printf("[rproc] AOSS QMP@0x%llx: magic=0x%08x ver=%u uLink=0x%x uCh=0x%x mLink=0x%x mCh=0x%x\r\n",
                         (unsigned long long)kAossPhys, aossMagic, aossVer, uLink, uCh, mLink, mCh);
    sm8845_usbcon_printf("[rproc] apps_rsc DRV2@0x%llx: DRV_ID=0x%08x (major=%u minor=%u)\r\n",
                         (unsigned long long)kRscDrv2Phys, rscId, (rscId >> 16) & 0xffu, (rscId >> 8) & 0xffu);

    // 4. cmd-db ARC rails & BCM bus clocks check (strictly read-only)
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (db && readCmdDbCopy(db)) {
        static const char *const kRes[] = { "lcx.lvl", "lmx.lvl", "cx.lvl", "mx.lvl", "CE0", "LP0", "SH0", "MC0", "SN0", "CN0" };
        for (const char *rn : kRes) {
            QcomRpmhResource r = {};
            int rc = qcom_cmd_db_find(db, kCmdDbSize, rn, &r);
            if (rc == QcomRpmhOk) {
                sm8845_usbcon_printf("[rproc] cmd-db %-8s: addr=0x%05x levels=%u (max=%u)\r\n",
                                     rn, r.address, r.level_count,
                                     r.level_count ? r.levels[r.level_count - 1] : 0u);
            } else {
                sm8845_usbcon_printf("[rproc] cmd-db %-8s: rc=%d\r\n", rn, rc);
            }
        }
    }
    if (db) IOFreeData(db, kCmdDbSize);
    static const struct { const char *name; uint32_t pas; } kPasList[] = {
        { "adsp", 1u }, { "wpss", 6u }, { "adsp_dtb", 36u }, { "soccp", 51u }
    };
    for (const auto &p : kPasList) {
        ScmResult sr = callScm(QCOM_SCM_PAS_IS_SUPPORTED, qcom_scm_args(1, 0, 0, 0), p.pas, 0, 0);
        sm8845_usbcon_printf("[rproc] PAS_IS_SUPPORTED %-8s(id=%2u): x0=%lld x1=0x%llx\r\n",
                             p.name, p.pas, (long long)sr.x0, (unsigned long long)sr.x1);
    }

    // 5. On-device UFS LUN4 firmware survey (read-only)
    opd2515_fw_survey();
    sm8845_usbcon_printf("[rproc] === Survey Complete ===\r\n");
}

// ---- Start GLINK on an edge ----
bool startEdgeGlink(EdgeState &e) {
    if (e.glinkStarted) return true;
    int rc = allocSmemItem(e.part, kItemGlinkDesc, 32u);
    if (!rc) rc = allocSmemItem(e.part, kItemGlinkTx, kGlinkFifoSize);
    uint32_t txSize = 0;
    volatile uint8_t *desc = findSmemItem(e.part, kItemGlinkDesc, nullptr);
    volatile uint8_t *txf  = findSmemItem(e.part, kItemGlinkTx, &txSize);
    if (rc || !desc || !txf) {
        sm8845_usbcon_printf("[rproc] %s GLINK SMEM alloc failed rc=%d desc=%p tx=%p\r\n",
                             e.label, rc, (const void *)desc, (const void *)txf);
        return false;
    }
    volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
    const QcomGlinkFifo tx = { &d[1], &d[0], txf, txSize };
    const QcomGlinkFifo rx = { &d[3], &d[2], nullptr, 0 };
    qcom_glink_init(&e.glink, tx, rx, kickEdgeGlink, &e);
    e.glinkStarted = true;
    applyEdgeClients(e);
    serviceEdgeGlink(e);
    return true;
}

// ---- SOCCP attach (early_boot=true; PMIC_RTR_SOCCP_APPS for native macOS Battery!) ----
void runSoccpAttach(bool sendWake) {
    sm8845_usbcon_printf("\r\n[rproc] === SOCCP Attach (remote-pid=19, IPCC client=13, PMIC_RTR_SOCCP_APPS) ===\r\n");
    if (!ensureMapped() || !ensureIrqs()) return;
    EdgeState &e = gEdges[OPD_EDGE_SOCCP];
    if (!e.partValid) {
        int rc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, e.remotePid, &e.part);
        if (rc != QcomSmemOk) {
            sm8845_usbcon_printf("[rproc] SOCCP SMEM partition (0,19) missing rc=%d\r\n", rc);
            return;
        }
        e.partValid = true;
    }

    // Initialize SMP2P outbound item (616) if not already initialized
    if (!e.p2p.out) {
        int rc = allocSmemItem(e.part, e.smp2pOutId, QCOM_SMP2P_ITEM_BYTES);
        if (rc != 0) {
            sm8845_usbcon_printf("[rproc] SOCCP SMP2P out alloc failed rc=%d\r\n", rc);
            return;
        }
        volatile uint32_t *out = reinterpret_cast<volatile uint32_t *>(findSmemItem(e.part, e.smp2pOutId, nullptr));
        if (mmioRd32(reinterpret_cast<volatile uint8_t *>(out), 0) != QCOM_SMP2P_MAGIC) {
            qcom_smp2p_init_out(&e.p2p, out, 0, e.remotePid);
            e.stopEntry = qcom_smp2p_add_entry(&e.p2p, "master-kernel");
        } else {
            e.p2p.out = out;
            e.p2p.local_pid = 0;
            e.p2p.remote_pid = e.remotePid;
            e.stopEntry = 0;
        }
        kickEdgeSmp2p(e);
    }

    if (sendWake && e.stopEntry >= 0) {
        // live.dts qcom,smem-state-names = "stop"(0), "wakeup"(10), "sleep"(9), "ping"(8)
        if (qcom_smp2p_update(&e.p2p, e.stopEntry, 1u << 10, 1u << 10)) {
            kickEdgeSmp2p(e);
            sm8845_usbcon_printf("[rproc] SOCCP sent SMP2P wakeup (bit 10)\r\n");
        }
    }

    serviceEdgeSmp2p(e);
    // Start Battery client so it registers PMIC_RTR_SOCCP_APPS before/during GLINK open
    opd2515_battery_start_live();

    if (!startEdgeGlink(e)) return;
    waitUntil(1500, [&] { return e.glink.version_agreed != 0 && e.glink.rx.data != nullptr; });
    serviceEdgeGlink(e);
    sm8845_usbcon_printf("[rproc] SOCCP state: ver=%u broken=%u rxFifo=%uB rxMsg=%u txMsg=%u unknown='%s' irqs(g=%u p=%u)\r\n",
                         e.glink.version_agreed, e.glink.broken, e.glink.rx.length,
                         e.glink.rx_messages, e.glink.tx_messages, e.glink.unknown_names,
                         e.rxIrqs, e.smp2pIrqs);
}

// ---- ADSP PAS Bring-up + GLINK (`adsp_apps` for AudioReach!) ----
bool ensureAossOpen() {
    if (gQmpOpen) return true;
    qcom_qmp_init(&gQmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), 0x400, kickAop, nullptr);
    for (int phase = 0; phase < 4 && qcom_qmp_step(&gQmp) > 0 && gQmp.state != QcomQmpOpen; ++phase) {
        waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen || gQmp.state < 0; });
    }
    if (gQmp.state != QcomQmpOpen) {
        sm8845_usbcon_printf("[rproc] AOSS QMP handshake failed state=%d\r\n", gQmp.state);
        return false;
    }
    gQmpOpen = true;
    return true;
}

void shutdownAdsp(bool dtb, bool mainImg) {
    if (mainImg) callScm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0);
    if (dtb)     callScm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdspDtb, 0, 0);
}

// Forward declarations for GLINK clients pre-registered before edge bring-up
void ensureGprChannelRegistered();
void ensureWpssIpcrtrRegistered();

void runAdspBringup() {
    sm8845_usbcon_printf("\r\n[rproc] === ADSP PAS Bring-Up (PAS 36+1, 0x9f080000/0x9f100000, IPCC client 3) ===\r\n");
    if (!ensureMapped() || !ensureIrqs()) return;
    EdgeState &e = gEdges[OPD_EDGE_ADSP];
    if (e.glinkStarted) {
        sm8845_usbcon_printf("[rproc] ADSP already started (ver=%u rxMsg=%u txMsg=%u unknown='%s')\r\n",
                             e.glink.version_agreed, e.glink.rx_messages, e.glink.tx_messages, e.glink.unknown_names);
        return;
    }
    if (!e.partValid) {
        int rc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, e.remotePid, &e.part);
        if (rc != QcomSmemOk) {
            sm8845_usbcon_printf("[rproc] ADSP SMEM partition (0,2) missing rc=%d\r\n", rc);
            return;
        }
        e.partValid = true;
    }

    // 1. Open adsp_dtb + adsp from active modem_<slot> (read-only!)
    int rc = openFwImg(gDtbImg, "modem:adsp_dtb");
    if (rc) {
        sm8845_usbcon_printf("[rproc] open modem:adsp_dtb failed rc=%d\r\n", rc);
        return;
    }
    rc = openFwImg(gMainImg, "modem:adsp");
    if (rc) {
        sm8845_usbcon_printf("[rproc] open modem:adsp failed rc=%d\r\n", rc);
        releaseFwImg(gDtbImg);
        return;
    }
    sm8845_usbcon_printf("[rproc] firmware opened: adsp_dtb=%llu KiB, adsp=%llu KiB\r\n",
                         (unsigned long long)(gDtbImg.size >> 10), (unsigned long long)(gMainImg.size >> 10));

    // Check if ADSP already running
    serviceEdgeSmp2p(e);
    if (e.slaveBits & kSmp2pReady) {
        sm8845_usbcon_printf("[rproc] ADSP already ready (slave=0x%x), attaching GLINK directly\r\n", e.slaveBits);
        releaseFwImg(gDtbImg);
        releaseFwImg(gMainImg);
        ensureGprChannelRegistered();
        startEdgeGlink(e);
        return;
    }

    // 2. SMP2P outbound item (429)
    rc = allocSmemItem(e.part, e.smp2pOutId, QCOM_SMP2P_ITEM_BYTES);
    if (rc) {
        sm8845_usbcon_printf("[rproc] ADSP SMP2P out alloc failed rc=%d\r\n", rc);
        releaseFwImg(gDtbImg); releaseFwImg(gMainImg);
        return;
    }
    qcom_smp2p_init_out(&e.p2p, reinterpret_cast<volatile uint32_t *>(findSmemItem(e.part, e.smp2pOutId, nullptr)),
                        0, e.remotePid);
    e.stopEntry = qcom_smp2p_add_entry(&e.p2p, "master-kernel");
    kickEdgeSmp2p(e);

    // 3. RPMh BCMs (CE0 crypto + LP0 LPASS->DDR bus) + proxy rails (lcx.lvl + lmx.lvl) BEFORE AOSS/PAS
    //    (SM8845P/SM8850 Alor/Kaanapali requires LP0 + CE0 peak votes or Hexagon Q6 stalls accessing DDR!)
    if (!gAdspRailsResolved) {
        uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
        bool ok = db && readCmdDbCopy(db) &&
                  qcom_cmd_db_find(db, kCmdDbSize, "lcx.lvl", &gLcx) == QcomRpmhOk &&
                  qcom_cmd_db_find(db, kCmdDbSize, "lmx.lvl", &gLmx) == QcomRpmhOk;
        if (db) {
            (void)qcom_cmd_db_find(db, kCmdDbSize, "CE0", &gCe0);
            (void)qcom_cmd_db_find(db, kCmdDbSize, "LP0", &gLp0);
            IOFreeData(db, kCmdDbSize);
        }
        if (!ok) {
            sm8845_usbcon_printf("[rproc] cmd-db lookup lcx.lvl/lmx.lvl failed\r\n");
            releaseFwImg(gDtbImg); releaseFwImg(gMainImg);
            return;
        }
        gAdspRailsResolved = true;
    }
    voteBcm("CE0", gCe0.address, true);
    voteBcm("LP0", gLp0.address, true);
    uint32_t lcxIdx = 0, lmxIdx = 0;
    qcom_rpmh_level_index(&gLcx, 0xffffffffu, &lcxIdx);
    qcom_rpmh_level_index(&gLmx, 0xffffffffu, &lmxIdx);
    voteAdspRails(lcxIdx, lmxIdx);

    // 4. AOSS QMP load_state adsp=on
    if (!ensureAossOpen()) {
        voteAdspRails(0, 0); voteBcm("LP0", gLp0.address, false); voteBcm("CE0", gCe0.address, false);
        releaseFwImg(gDtbImg); releaseFwImg(gMainImg);
        return;
    }
    qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: adsp, val: on}");
    if (!waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; })) {
        qcom_qmp_abandon(&gQmp);
        sm8845_usbcon_printf("[rproc] AOSS QMP load_state adsp timeout\r\n");
        voteAdspRails(0, 0); voteBcm("LP0", gLp0.address, false); voteBcm("CE0", gCe0.address, false);
        releaseFwImg(gDtbImg); releaseFwImg(gMainImg);
        return;
    }
    sm8845_usbcon_printf("[rproc] AOSS load_state adsp=on OK\r\n");

    // 5. Authenticate & load adsp_dtb (PAS 36)
    if ((rc = authFwHeader(gDtbImg, kPasAdspDtb, kAdspDtbBase)) ||
        (rc = loadFwSegments(gDtbImg, kAdspDtbBase, kAdspDtbSize))) {
        sm8845_usbcon_printf("[rproc] adsp_dtb auth/load failed rc=%d\r\n", rc);
        voteAdspRails(0, 0); releaseFwImg(gDtbImg); releaseFwImg(gMainImg);
        return;
    }
    ScmResult r = callScm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdspDtb, 0, 0);
    if (r.x0 != 0 || r.x1 != 0) {
        sm8845_usbcon_printf("[rproc] adsp_dtb AUTH_AND_RESET failed x0=%lld x1=0x%llx\r\n",
                             (long long)r.x0, (unsigned long long)r.x1);
        voteAdspRails(0, 0); releaseFwImg(gDtbImg); releaseFwImg(gMainImg);
        return;
    }
    sm8845_usbcon_printf("[rproc] adsp_dtb PAS 36 authenticated & reset OK\r\n");

    // 6. Authenticate & load adsp (PAS 1)
    if ((rc = authFwHeader(gMainImg, kPasAdsp, kAdspBase)) ||
        (rc = loadFwSegments(gMainImg, kAdspBase, kAdspSize))) {
        sm8845_usbcon_printf("[rproc] adsp auth/load failed rc=%d\r\n", rc);
        shutdownAdsp(true, false); voteAdspRails(0, 0); releaseFwImg(gDtbImg); releaseFwImg(gMainImg);
        return;
    }
    const uint64_t t0 = mach_absolute_time();
    r = callScm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdsp, 0, 0);
    if (r.x0 != 0 || r.x1 != 0) {
        sm8845_usbcon_printf("[rproc] adsp PAS 1 AUTH_AND_RESET failed x0=%lld x1=0x%llx\r\n",
                             (long long)r.x0, (unsigned long long)r.x1);
        shutdownAdsp(true, false); voteAdspRails(0, 0); releaseFwImg(gDtbImg); releaseFwImg(gMainImg);
        return;
    }
    sm8845_usbcon_printf("[rproc] adsp PAS 1 started, waiting for SMP2P ready...\r\n");

    const bool ready = waitUntil(8000, [&] {
        serviceEdgeSmp2p(e);
        return (e.slaveBits & (kSmp2pReady | kSmp2pFatal)) != 0;
    });
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    releaseFwImg(gDtbImg);
    releaseFwImg(gMainImg);
    if (!ready || (e.slaveBits & kSmp2pFatal)) {
        uint32_t inSz = 0;
        volatile uint8_t *vIn = findSmemItem(e.part, e.smp2pInId, &inSz);
        dumpCrashReason("ADSP", kAdspCrashItem);
        sm8845_usbcon_printf("[rproc] ADSP boot FAILED ready=%u slave=0x%x (%llu ms) smpIn=%uB ipccIrqs=%u adspP2p=%u unk=0x%x\r\n",
                             ready ? 1u : 0u, e.slaveBits, (unsigned long long)(ns / 1000000ULL),
                             inSz, gIpccIrqCount, e.smp2pIrqs, gIpccUnknownId);
        if (vIn && inSz >= 20) {
            sm8845_usbcon_printf("[rproc]   smpIn hdr: w0=0x%08x w1=0x%08x w2=0x%08x w3=0x%08x w4=0x%08x\r\n",
                                 mmioRd32(vIn, 0), mmioRd32(vIn, 4), mmioRd32(vIn, 8), mmioRd32(vIn, 12), mmioRd32(vIn, 16));
        }
        // NOTE: Do NOT auto-call QCOM_SCM_PAS_SHUTDOWN(1) on timeout: on SM8845P it can hang TZ!
        sm8845_usbcon_printf("[rproc] skipping auto PAS_SHUTDOWN to avoid TZ hang; run `rproc tzlog`\r\n");
        return;
    }
    sm8845_usbcon_printf("[rproc] ADSP READY in %llu ms! slave=0x%x handover=%u\r\n",
                         (unsigned long long)(ns / 1000000ULL), e.slaveBits, e.handedOver ? 1u : 0u);

    ensureGprChannelRegistered();
    if (!startEdgeGlink(e)) return;
    waitUntil(1500, [&] { return e.glink.version_agreed != 0 && e.glink.rx.data != nullptr; });
    serviceEdgeGlink(e);
    sm8845_usbcon_printf("[rproc] ADSP GLINK: ver=%u rxFifo=%uB rxMsg=%u txMsg=%u opens='%s'\r\n",
                         e.glink.version_agreed, e.glink.rx.length,
                         e.glink.rx_messages, e.glink.tx_messages, e.glink.unknown_names);
}

// ---- WCN7750 WPSS PAS Bring-Up + GLINK (`rproc wpss`, PAS 6, 0x99f00000, IPCC client 17) ----
FwImg gWpssImg;

void runWpssBringup() {
    sm8845_usbcon_printf("\r\n[rproc] === WCN7750 WPSS PAS Bring-Up (PAS 6, 0x99f00000, IPCC client 17) ===\r\n");
    if (!ensureMapped() || !ensureIrqs()) return;
    EdgeState &e = gEdges[OPD_EDGE_WPSS];
    if (e.glinkStarted) {
        sm8845_usbcon_printf("[rproc] WPSS already started (ver=%u rxMsg=%u txMsg=%u opens='%s')\r\n",
                             e.glink.version_agreed, e.glink.rx_messages, e.glink.tx_messages, e.glink.unknown_names);
        return;
    }
    ScmResult sup = callScm(QCOM_SCM_PAS_IS_SUPPORTED, qcom_scm_args(1, 0, 0, 0), kPasWpss, 0, 0);
    sm8845_usbcon_printf("[rproc] PAS_IS_SUPPORTED(wpss=6): x0=%lld x1=0x%llx\r\n",
                         (long long)sup.x0, (unsigned long long)sup.x1);
    if (sup.x0 != 0 || sup.x1 == 0) {
        sm8845_usbcon_printf("[rproc] WPSS PAS 6 not supported by TZ, aborting safely\r\n");
        return;
    }
    if (!e.partValid) {
        int rc = qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_APPS, e.remotePid, &e.part);
        if (rc != QcomSmemOk) {
            sm8845_usbcon_printf("[rproc] WPSS SMEM partition (0,13) missing rc=%d\r\n", rc);
            return;
        }
        e.partValid = true;
    }
    int rc = openFwImg(gWpssImg, "modem:wcn7750/wpss");
    if (rc) {
        sm8845_usbcon_printf("[rproc] open modem:wcn7750/wpss failed rc=%d\r\n", rc);
        return;
    }
    sm8845_usbcon_printf("[rproc] firmware opened: wcn7750/wpss=%llu KiB (reloc=%u min=0x%llx span=0x%llx)\r\n",
                         (unsigned long long)(gWpssImg.size >> 10), gWpssImg.mdt.relocatable,
                         (unsigned long long)gWpssImg.mdt.min_address,
                         (unsigned long long)qcom_mdt_span(&gWpssImg.mdt));

    if (!gWpssForceColdBoot) {
        serviceEdgeSmp2p(e);
        if ((e.slaveBits & kSmp2pReady) && !(e.slaveBits & kSmp2pFatal)) {
            sm8845_usbcon_printf("[rproc] WPSS already ready (slave=0x%x), attaching GLINK\r\n", e.slaveBits);
            // Re-bind outbound SMP2P entry indices so opd2515_wpss_smp2p_soc_wake() still works.
            if (!e.p2p.out && e.partValid) {
                e.p2p.out = reinterpret_cast<volatile uint32_t *>(findSmemItem(e.part, e.smp2pOutId, nullptr));
            }
            if (e.p2p.out && (gWpssWlanEntry < 0 || gWpssSocWakeEntry < 0 || gWpssEpPsEntry < 0)) {
                uint32_t nOut = e.p2p.out[3] >> 16;
                for (uint32_t i = 0; i < nOut && i < QCOM_SMP2P_MAX_ENTRIES; ++i) {
                    char nm[17] = {};
                    for (unsigned w = 0; w < 4u; ++w) {
                        uint32_t v = e.p2p.out[5u + 5u * i + w];
                        nm[w * 4u + 0u] = static_cast<char>(v & 0xffu);
                        nm[w * 4u + 1u] = static_cast<char>((v >> 8) & 0xffu);
                        nm[w * 4u + 2u] = static_cast<char>((v >> 16) & 0xffu);
                        nm[w * 4u + 3u] = static_cast<char>((v >> 24) & 0xffu);
                    }
                    if (strcmp(nm, "wlan") == 0)               gWpssWlanEntry    = static_cast<int>(i);
                    else if (strcmp(nm, "wlan_soc_wake") == 0) gWpssSocWakeEntry = static_cast<int>(i);
                    else if (strcmp(nm, "wlan_ep_power_save") == 0) gWpssEpPsEntry = static_cast<int>(i);
                }
            }
            releaseFwImg(gWpssImg);
            ensureWpssIpcrtrRegistered();
            startEdgeGlink(e);
            return;
        }
    }
    gWpssForceColdBoot = false;

    // 1. WPSS SMP2P outbound item (616)
    rc = allocSmemItem(e.part, e.smp2pOutId, QCOM_SMP2P_ITEM_BYTES);
    if (rc) {
        sm8845_usbcon_printf("[rproc] WPSS SMP2P out alloc failed rc=%d\r\n", rc);
        releaseFwImg(gWpssImg);
        return;
    }
    qcom_smp2p_init_out(&e.p2p, reinterpret_cast<volatile uint32_t *>(findSmemItem(e.part, e.smp2pOutId, nullptr)),
                        0, e.remotePid);
    e.stopEntry = qcom_smp2p_add_entry(&e.p2p, "master-kernel");
    // Exact stock live.dts qcom,smp2p-wpss outbound entries required by WCN7750 WPSS WLAN firmware:
    gWpssWlanEntry    = qcom_smp2p_add_entry(&e.p2p, "wlan");
    gWpssSocWakeEntry = qcom_smp2p_add_entry(&e.p2p, "wlan_soc_wake");
    gWpssEpPsEntry    = qcom_smp2p_add_entry(&e.p2p, "wlan_ep_power_save");
    gWpssSocWakeSeq   = 0u;
    gWpssEpPsSeq      = 0u;
    gWpssInWlanLast   = 0u;
    gWpssInSocWakeLast = 0u;
    kickEdgeSmp2p(e);

    // 2. RPMh CE0 + cx.lvl/mx.lvl (live.dts cx-uV-uA=0x180, mx-uV-uA=0x180)
    if (!gWpssRailsResolved) {
        uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
        bool ok = db && readCmdDbCopy(db) &&
                  qcom_cmd_db_find(db, kCmdDbSize, "cx.lvl", &gCx) == QcomRpmhOk &&
                  qcom_cmd_db_find(db, kCmdDbSize, "mx.lvl", &gMx) == QcomRpmhOk;
        if (db) {
            if (!gCe0.address) (void)qcom_cmd_db_find(db, kCmdDbSize, "CE0", &gCe0);
            IOFreeData(db, kCmdDbSize);
        }
        if (!ok) {
            sm8845_usbcon_printf("[rproc] cmd-db lookup cx.lvl/mx.lvl failed\r\n");
            releaseFwImg(gWpssImg);
            return;
        }
        gWpssRailsResolved = true;
    }
    voteBcm("CE0", gCe0.address, true);
    uint32_t cxIdx = 0, mxIdx = 0;
    qcom_rpmh_level_index(&gCx, 0x180u, &cxIdx);
    qcom_rpmh_level_index(&gMx, 0x180u, &mxIdx);
    voteWpssRails(cxIdx, mxIdx);

    // 3. AOSS QMP load_state wpss=on
    if (!ensureAossOpen()) {
        voteWpssRails(0, 0); voteBcm("CE0", gCe0.address, false);
        releaseFwImg(gWpssImg);
        return;
    }
    qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: wpss, val: on}");
    if (!waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; })) {
        qcom_qmp_abandon(&gQmp);
        sm8845_usbcon_printf("[rproc] AOSS QMP load_state wpss timeout\r\n");
        voteWpssRails(0, 0); voteBcm("CE0", gCe0.address, false);
        releaseFwImg(gWpssImg);
        return;
    }
    sm8845_usbcon_printf("[rproc] AOSS load_state wpss=on OK\r\n");

    // 4. Authenticate & load wpss (PAS 6)
    if ((rc = authFwHeader(gWpssImg, kPasWpss, kWpssBase)) ||
        (rc = loadFwSegments(gWpssImg, kWpssBase, kWpssSize))) {
        sm8845_usbcon_printf("[rproc] wpss auth/load failed rc=%d\r\n", rc);
        voteWpssRails(0, 0); voteBcm("CE0", gCe0.address, false);
        releaseFwImg(gWpssImg);
        return;
    }
    // Snapshot any stale SMEM slave-kernel bits (e.g. 0x107 from crash or 0x10e from warm restart) BEFORE
    // PAS_AUTH_AND_RESET so the boot wait loop only reacts to fresh SMP2P transitions from the newly started WPSS!
    serviceEdgeSmp2p(e);
    const uint32_t preResetSlave = e.slaveBits;
    e.slaveBits = 0;
    e.handedOver = false;
    bool sawResetClear = (preResetSlave & (kSmp2pReady | kSmp2pFatal)) == 0;

    const uint64_t t0 = mach_absolute_time();
    ScmResult r = callScm(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasWpss, 0, 0);
    if (r.x0 != 0 || r.x1 != 0) {
        sm8845_usbcon_printf("[rproc] wpss PAS 6 AUTH_AND_RESET failed x0=%lld x1=0x%llx\r\n",
                             (long long)r.x0, (unsigned long long)r.x1);
        voteWpssRails(0, 0); voteBcm("CE0", gCe0.address, false);
        releaseFwImg(gWpssImg);
        return;
    }
    sm8845_usbcon_printf("[rproc] wpss PAS 6 started, waiting for SMP2P ready...\r\n");
    const bool ready = waitUntil(8000, [&] {
        serviceEdgeSmp2p(e);
        if (!sawResetClear) {
            if ((e.slaveBits & (kSmp2pReady | kSmp2pFatal)) == 0) {
                sawResetClear = true;
            } else {
                return false;
            }
        }
        return (e.slaveBits & (kSmp2pReady | kSmp2pFatal)) != 0;
    });
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    releaseFwImg(gWpssImg);
    if (!ready || (e.slaveBits & kSmp2pFatal)) {
        uint32_t inSz = 0;
        (void)findSmemItem(e.part, e.smp2pInId, &inSz);
        dumpCrashReason("WPSS", kWpssCrashItem);
        sm8845_usbcon_printf("[rproc] WPSS boot FAILED ready=%u slave=0x%x (%llu ms) smpIn=%uB ipccIrqs=%u wpssP2p=%u unk=0x%x\r\n",
                             ready ? 1u : 0u, e.slaveBits, (unsigned long long)(ns / 1000000ULL),
                             inSz, gIpccIrqCount, e.smp2pIrqs, gIpccUnknownId);
        return;
    }
    sm8845_usbcon_printf("[rproc] WPSS READY in %llu ms! slave=0x%x handover=%u\r\n",
                         (unsigned long long)(ns / 1000000ULL), e.slaveBits, e.handedOver ? 1u : 0u);
    ensureWpssIpcrtrRegistered();
    if (!startEdgeGlink(e)) return;
    waitUntil(1500, [&] { return e.glink.version_agreed != 0 && e.glink.rx.data != nullptr; });
    serviceEdgeGlink(e);
    sm8845_usbcon_printf("[rproc] WPSS GLINK: ver=%u rxFifo=%uB rxMsg=%u txMsg=%u opens='%s'\r\n",
                         e.glink.version_agreed, e.glink.rx.length,
                         e.glink.rx_messages, e.glink.tx_messages, e.glink.unknown_names);
}

// ---- AudioReach GPR + LPASS Audio SMMU + MI2S1 Playback Pipeline + Live macOS Audio Sink ----
constexpr uint64_t kSmmuPhys       = 0x15000000ULL;
constexpr uint64_t kSmmuSize       = 0x00100000ULL;
constexpr uint64_t kAudioIova      = 0x20000000ULL; // Above live.dts audio_cnss_resv_region (0..0x18000000), < 4 GiB
constexpr uint64_t kAudioSidTag    = 1ULL;          // live.dts qcom,msm-audio-ion: (0x1001 & 0x0f) = 1
constexpr uint64_t kAudioDspAddr   = kAudioIova | (kAudioSidTag << 32);
constexpr uint32_t kAudioCbar      = (1u << 16) | (0xfu << 12) | (3u << 8); // 0x1f300: Stage-1, WB, NSH
constexpr uint32_t kAudioSlots     = 24u;           // 0..7 Speaker (32 KiB), 8..15 Mic (32 KiB), 16..23 DP Audio (32 KiB)
constexpr uint32_t kAudioPlaySlots = 8u;            // First 32 KiB (0x0000..0x7fff) for speaker; 0x8000..0xffff exclusive to mic capture
constexpr uint32_t kDpAudioSlot0   = 16u;           // 0x10000..0x17fff exclusive to DISPLAY_PORT_RX_0
constexpr uint32_t kDpAudioSlots   = 8u;
constexpr uint32_t kAudioSlotStride = 4096u;
constexpr uint32_t kAudioBufSize   = kAudioSlots * kAudioSlotStride; // 96 KiB
constexpr uint32_t kAudioPeriodFr  = 480u;          // 10 ms @ 48 kHz (= 2 x 240-frame IOAudio2Device period)
constexpr uint32_t kAudioPeriodB   = kAudioPeriodFr * 4u; // 1920 B (stereo 16-bit)
constexpr uint32_t kAudioInFlight  = 4u;            // 40 ms queued at ADSP
constexpr uint32_t kAudioPort      = 0x2002u;
constexpr uint32_t kDpAudioPort    = 0x2004u;
constexpr uint32_t kPcmRingFrames  = 32768u;        // power-of-2 SPSC ring (~682 ms)
constexpr uint32_t kPcmRingMask    = kPcmRingFrames - 1u;

OpdGlinkHandle *gGprChan = nullptr;
GprSpfProbe gSpfProbe = {};
bool gGprUp = false;
volatile uint32_t gArRxSeq = 0;
ArAnswer gArLastAns = {};

struct AudioPipeState {
    // SMMU context bank state
    Window smmu;
    uint32_t smmuPage = 0, smmuNpage = 0, smmuNsmr = 0, smmuNcb = 0;
    uint32_t smr = 0, bank = 0;
    uint64_t cbOff = 0;
    uint32_t foundSmr[2] = {}, foundS2cr[2] = {};
    uint32_t ufsBefore[4] = {};
    bool smmuLive = false;

    IOBufferMemoryDescriptor *ptDesc = nullptr;
    IOBufferMemoryDescriptor *dmaDesc = nullptr;
    uint8_t *ptVa = nullptr;
    uint8_t *dmaVa = nullptr;
    uint64_t ptPa = 0;

    // MI2S1 TLMM pin restore state
    bool pinsActive = false;
    uint32_t savedPinCfg[4] = {};
    uint32_t lastSckHi = 0, lastWsHi = 0;

    // AudioReach graph & stream state
    bool prmClkOn = false;
    bool spkOpen = false, spkStarted = false;
    bool playOpen = false, playStarted = false;
    uint32_t mapHandle = 0;
    uint32_t nextTok = 200u;

    // Continuous playback pump
    volatile uint32_t running = 0;
    uint8_t slotBusy[kAudioSlots] = {};
    uint32_t nextSlot = 0;
    uint32_t inFlight = 0;
    uint64_t writesSent = 0;
    uint64_t writesDone = 0;
    uint64_t writeErrs = 0;
    uint64_t nonZeroPeriods = 0;

    // Beep generator (safe -24 dBFS 440 Hz stereo sine)
    volatile uint32_t beepFramesLeft = 0;
    uint32_t beepTotalFrames = 0;
    uint32_t beepPhase = 0;

    // Lock-free SPSC ring from Opd2515AudioDevice (producer) -> rprocThread (consumer)
    int16_t *pcmRing = nullptr; // kPcmRingFrames * 2 int16_t samples
    volatile uint32_t ringWr = 0;
    volatile uint32_t ringRd = 0;
    volatile uint64_t sinkCalls = 0;
    volatile uint64_t sinkFrames = 0;
    volatile uint64_t sinkOverruns = 0;
};
AudioPipeState gAud;

// A6.2 Independent DisplayPort Audio (DISPLAY_PORT-RX-0) state on ADSP AudioReach
struct DpAudioPipeState {
    volatile uint32_t allowed = 0;   // 1 while DP link audio engine is ON
    volatile uint32_t state = 0;     // 0=closed, 1=opening, 2=playing, 3=closing, 4=failed
    bool beOpen = false, beStarted = false;
    bool feOpen = false, feStarted = false;
    uint8_t slotBusy[kDpAudioSlots] = {};
    uint32_t nextSlot = 0;
    uint32_t inFlight = 0;
    uint64_t writesSent = 0;
    uint64_t writesDone = 0;
    uint64_t writeErrs = 0;
    uint64_t nonZeroPeriods = 0;
    uint64_t idleStartMs = 0;
    volatile uint32_t beepFramesLeft = 0;
    uint32_t beepTotalFrames = 0;
    uint32_t beepPhase = 0;
    int16_t *pcmRing = nullptr;
    volatile uint32_t ringWr = 0;
    volatile uint32_t ringRd = 0;
    volatile uint64_t sinkCalls = 0;
    volatile uint64_t sinkFrames = 0;
    volatile uint64_t sinkOverruns = 0;
    uint8_t pkt[GPR_MAX_PACKET] = {};
};
DpAudioPipeState gDpAud;
volatile uint32_t gDpAudArgMs = 1500u;

static inline uint64_t rprocNowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

// Quarter-wave 440 Hz @ 48 kHz sine table (11 cycles per 1200 samples; period index 0..300)
static const int16_t kQuarterSine[301] = {
    0, 172, 343, 515, 686, 858, 1029, 1201, 1372, 1544, 1715, 1886, 2057, 2229, 2400,
    2571, 2742, 2913, 3084, 3254, 3425, 3596, 3766, 3937, 4107, 4277, 4447, 4617, 4787, 4956,
    5126, 5295, 5465, 5634, 5803, 5971, 6140, 6308, 6477, 6645, 6813, 6980, 7148, 7315, 7482,
    7649, 7816, 7983, 8149, 8315, 8481, 8646, 8812, 8977, 9142, 9306, 9471, 9635, 9799, 9962,
    10126, 10289, 10451, 10614, 10776, 10938, 11099, 11261, 11422, 11582, 11743, 11903, 12062, 12222, 12381,
    12539, 12698, 12856, 13013, 13171, 13328, 13484, 13640, 13796, 13952, 14107, 14261, 14415, 14569, 14723,
    14876, 15029, 15181, 15333, 15484, 15635, 15786, 15936, 16085, 16235, 16384, 16532, 16680, 16827, 16974,
    17121, 17267, 17412, 17557, 17702, 17846, 17990, 18133, 18276, 18418, 18559, 18701, 18841, 18981, 19121,
    19260, 19398, 19537, 19674, 19811, 19947, 20083, 20218, 20353, 20487, 20621, 20754, 20886, 21018, 21150,
    21280, 21411, 21540, 21669, 21798, 21925, 22053, 22179, 22305, 22431, 22555, 22679, 22803, 22926, 23048,
    23170, 23291, 23411, 23531, 23650, 23768, 23886, 24003, 24120, 24235, 24351, 24465, 24579, 24692, 24804,
    24916, 25027, 25138, 25247, 25356, 25465, 25572, 25679, 25785, 25891, 25996, 26100, 26203, 26306, 26408,
    26509, 26610, 26709, 26808, 26907, 27004, 27101, 27197, 27292, 27387, 27481, 27574, 27666, 27758, 27848,
    27938, 28028, 28116, 28204, 28291, 28377, 28462, 28547, 28631, 28714, 28796, 28878, 28958, 29038, 29117,
    29196, 29273, 29350, 29426, 29501, 29575, 29648, 29721, 29793, 29864, 29934, 30004, 30072, 30140, 30207,
    30273, 30338, 30402, 30466, 30529, 30591, 30652, 30712, 30771, 30830, 30888, 30944, 31000, 31056, 31110,
    31163, 31216, 31268, 31318, 31368, 31418, 31466, 31513, 31560, 31606, 31650, 31694, 31738, 31780, 31821,
    31862, 31901, 31940, 31978, 32015, 32051, 32086, 32121, 32154, 32187, 32218, 32249, 32279, 32308, 32336,
    32364, 32390, 32415, 32440, 32464, 32487, 32509, 32530, 32550, 32569, 32587, 32605, 32622, 32637, 32652,
    32666, 32679, 32691, 32702, 32713, 32722, 32731, 32738, 32745, 32751, 32756, 32760, 32763, 32765, 32767,
    32767,
};

static inline int16_t evalSine440(uint32_t sampleIdx, int32_t amp) {
    // 11 cycles per 1200 samples -> phase in [0..1200)
    uint32_t p = (sampleIdx * 11u) % 1200u;
    int32_t q = 0;
    if (p <= 300u)      q =  kQuarterSine[p];
    else if (p <= 600u) q =  kQuarterSine[600u - p];
    else if (p <= 900u) q = -kQuarterSine[p - 600u];
    else                q = -kQuarterSine[1200u - p];
    return static_cast<int16_t>((q * amp) / 32767);
}

static void cleanDcache(const void *va, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + len;
    for (; p < end; p += 64u) {
        __asm__ volatile("dc civac, %0" : : "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

// Lock-free SPSC callback invoked every 5 ms by Opd2515AudioDevice
void opd2515AudioSink(const int16_t *frames, uint32_t count) {
    if (!frames || !count || !gAud.pcmRing) return;
    __atomic_fetch_add(&gAud.sinkCalls, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gAud.sinkFrames, static_cast<uint64_t>(count), __ATOMIC_RELAXED);
    uint32_t wr = __atomic_load_n(&gAud.ringWr, __ATOMIC_RELAXED);
    uint32_t rd = __atomic_load_n(&gAud.ringRd, __ATOMIC_ACQUIRE);
    uint32_t freeFr = kPcmRingFrames - (wr - rd);
    if (count > freeFr) {
        __atomic_fetch_add(&gAud.sinkOverruns, 1ULL, __ATOMIC_RELAXED);
        count = freeFr;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t idx = (wr + i) & kPcmRingMask;
        gAud.pcmRing[idx * 2u + 0u] = frames[i * 2u + 0u];
        gAud.pcmRing[idx * 2u + 1u] = frames[i * 2u + 1u];
    }
    __atomic_store_n(&gAud.ringWr, wr + count, __ATOMIC_RELEASE);
}

// Lock-free SPSC callback invoked every 5 ms by DisplayPort IOAudio2Device
void opd2515DpAudioSink(const int16_t *frames, uint32_t count) {
    if (!frames || !count || !gDpAud.pcmRing) return;
    __atomic_fetch_add(&gDpAud.sinkCalls, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gDpAud.sinkFrames, static_cast<uint64_t>(count), __ATOMIC_RELAXED);
    uint32_t wr = __atomic_load_n(&gDpAud.ringWr, __ATOMIC_RELAXED);
    uint32_t rd = __atomic_load_n(&gDpAud.ringRd, __ATOMIC_ACQUIRE);
    uint32_t freeFr = kPcmRingFrames - (wr - rd);
    if (count > freeFr) {
        __atomic_fetch_add(&gDpAud.sinkOverruns, 1ULL, __ATOMIC_RELAXED);
        count = freeFr;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t idx = (wr + i) & kPcmRingMask;
        gDpAud.pcmRing[idx * 2u + 0u] = frames[i * 2u + 0u];
        gDpAud.pcmRing[idx * 2u + 1u] = frames[i * 2u + 1u];
    }
    __atomic_store_n(&gDpAud.ringWr, wr + count, __ATOMIC_RELEASE);
}

void gprStateCb(void *, int up) {
    gGprUp = (up != 0);
}

typedef void (*ArReadDoneCb)(uint64_t addr, uint32_t bytes, uint32_t status);
ArReadDoneCb volatile gArReadDoneCb = nullptr;

void gprRecvCb(void *, const uint8_t *data, uint32_t len) {
    ArAnswer ans = {};
    int ak = ar_parse(data, len, &ans);
    if (ak == ArWriteDone) {
        uint32_t slot = ans.token & 0xffu;
        if (slot >= kDpAudioSlot0 && slot < kDpAudioSlot0 + kDpAudioSlots) {
            uint32_t di = slot - kDpAudioSlot0;
            if (gDpAud.slotBusy[di]) {
                gDpAud.slotBusy[di] = 0;
                if (gDpAud.inFlight > 0) gDpAud.inFlight--;
            }
            gDpAud.writesDone++;
            if (ans.status != 0u) gDpAud.writeErrs++;
            return;
        }
        if (slot < kAudioSlots && gAud.slotBusy[slot]) {
            gAud.slotBusy[slot] = 0;
            if (gAud.inFlight > 0) gAud.inFlight--;
        }
        gAud.writesDone++;
        if (ans.status != 0u) gAud.writeErrs++;
        return;
    }
    if (ak == ArReadDone) {
        static uint32_t sRdDoneLog = 0;
        if (sRdDoneLog < 3u) {
            sRdDoneLog++;
            sm8845_usbcon_printf("[rproc] AudioReach READ_DONE #%u: addr=0x%llx bytes=%u st=0x%x tok=%u\r\n",
                                 sRdDoneLog, (unsigned long long)ans.address, ans.data_bytes, ans.status, ans.token);
        }
        if (ArReadDoneCb cb = __atomic_load_n(&gArReadDoneCb, __ATOMIC_ACQUIRE)) {
            cb(ans.address, ans.data_bytes, ans.status);
        }
        return;
    }
    if (ak >= 0) {
        gArLastAns = ans;
        __atomic_fetch_add(&gArRxSeq, 1u, __ATOMIC_RELEASE);
    }
    if (gSpfProbe.state == SpfWaiting) {
        int rc = gpr_spf_receive(&gSpfProbe, data, len);
        sm8845_usbcon_printf("[rproc] AudioReach GPR reply: len=%u rc=%d state=%u op=0x%x status=0x%x\r\n",
                             len, rc, gSpfProbe.state, gSpfProbe.last_opcode, gSpfProbe.last_status);
    } else if (ak >= 0) {
        sm8845_usbcon_printf("[rproc] AudioReach AR rx: kind=%d op=0x%x resOp=0x%x st=0x%x tok=%u h=0x%x\r\n",
                             ak, ans.opcode, ans.result_opcode, ans.status, ans.token, ans.handle);
    }
}

void ensureGprChannelRegistered() {
    if (!gGprChan) {
        const OpdGlinkClient cb = { gprStateCb, gprRecvCb };
        gGprChan = opd2515_glink_register(OPD_EDGE_ADSP, "adsp_apps", 512u, 20u, 0, &cb, nullptr);
    }
}

bool sendArSync(const uint8_t *pkt, uint32_t n, const char *label, ArAnswer *outAns = nullptr) {
    if (!pkt || !n || !gGprChan || !gGprUp) return false;
    uint32_t seq0 = __atomic_load_n(&gArRxSeq, __ATOMIC_ACQUIRE);
    opd2515_glink_send(gGprChan, pkt, n);
    pumpEdgeSends(gEdges[OPD_EDGE_ADSP]);
    bool ok = waitUntil(1500, [&] { return __atomic_load_n(&gArRxSeq, __ATOMIC_ACQUIRE) != seq0; });
    if (outAns) *outAns = gArLastAns;
    sm8845_usbcon_printf("[rproc] AR %s: %s (op=0x%x resOp=0x%x st=0x%x h=0x%x)\r\n",
                         label, ok ? "OK" : "TIMEOUT",
                         gArLastAns.opcode, gArLastAns.result_opcode, gArLastAns.status, gArLastAns.handle);
    if (!ok) return false;
    if (gArLastAns.opcode == AR_OP_MEM_MAP_DONE) return gArLastAns.handle != 0u;
    return gArLastAns.status == 0u;
}

// ---- Strictly Read-Only apps-SMMU Census (`rproc smmu`) + Safe LPASS Audio CB Setup/Teardown ----
bool smmuUfsCensus(volatile uint8_t *base, uint32_t pgSz, uint32_t nPage, uint32_t ncb,
                   uint32_t out[4], const char *tag, const uint32_t *compare) {
    uint32_t smr0  = mmioRd32(base, 0x800u);
    uint32_t s2cr0 = mmioRd32(base, 0xc00u);
    uint32_t bank  = s2cr0 & 0xffu;
    bool routed = (((s2cr0 >> 16) & 3u) == 0u) && (bank < ncb) &&
                  (static_cast<uint64_t>(nPage) * pgSz + static_cast<uint64_t>(bank + 1u) * pgSz <= kSmmuSize);
    uint32_t sctlr = routed ? mmioRd32(base, static_cast<uint64_t>(nPage + bank) * pgSz + 0x00u) : 0u;
    uint32_t ttbr0 = routed ? mmioRd32(base, static_cast<uint64_t>(nPage + bank) * pgSz + 0x20u) : 0u;
    out[0] = smr0; out[1] = s2cr0; out[2] = sctlr; out[3] = ttbr0;
    const char *cmp = !compare ? "" : (memcmp(out, compare, 16u) == 0 ? " (UNCHANGED)" : " (CHANGED!)");
    sm8845_usbcon_printf("[rproc] smmu UFS %s: SMR0=0x%08x S2CR0=0x%08x CB%u SCTLR=0x%08x TTBR0=0x%08x%s\r\n",
                         tag, smr0, s2cr0, routed ? bank : 0u, sctlr, ttbr0, cmp);
    return smr0 != 0xffffffffu && s2cr0 != 0xffffffffu;
}

void runSmmuSurveyReadOnly() {
    sm8845_usbcon_printf("\r\n[rproc] === Read-Only apps-smmu@15000000 Census (0 writes) ===\r\n");
    Window w;
    if (!w.open(kSmmuPhys, kSmmuSize)) {
        sm8845_usbcon_printf("[rproc] smmu map failed\r\n");
        return;
    }
    uint32_t id0 = mmioRd32(w.va, 0x20u);
    uint32_t id1 = mmioRd32(w.va, 0x24u);
    uint32_t nsmr = id0 & 0xffu;
    uint32_t ncb  = id1 & 0xffu;
    uint32_t pgSz = (id1 >> 31) ? 0x10000u : 0x1000u;
    uint32_t nPage = 1u << (((id1 >> 28) & 7u) + 1u);
    sm8845_usbcon_printf("[rproc] IDR0=0x%08x IDR1=0x%08x nsmr=%u ncb=%u pgSz=0x%x nPage=%u\r\n",
                         id0, id1, nsmr, ncb, pgSz, nPage);
    uint32_t ufs[4] = {};
    smmuUfsCensus(w.va, pgSz, nPage, ncb, ufs, "survey", nullptr);
    uint32_t validSmrs = 0;
    for (uint32_t i = 0; i < nsmr && i < 128u; ++i) {
        uint32_t smr = mmioRd32(w.va, 0x800u + 4u * i);
        if (smr >> 31) {
            uint32_t s2cr = mmioRd32(w.va, 0xc00u + 4u * i);
            sm8845_usbcon_printf("[rproc]   SMR[%3u]=0x%08x (id=0x%04x mask=0x%04x) -> S2CR=0x%08x (type=%u cb=%u)\r\n",
                                 i, smr, smr & 0x7fffu, (smr >> 16) & 0x7fffu, s2cr, (s2cr >> 16) & 3u, s2cr & 0xffu);
            validSmrs++;
        }
    }
    sm8845_usbcon_printf("[rproc] valid SMRs=%u; active CBs:", validSmrs);
    for (uint32_t b = 0; b < ncb && static_cast<uint64_t>(nPage + b + 1u) * pgSz <= kSmmuSize; ++b) {
        uint64_t cbOff = static_cast<uint64_t>(nPage + b) * pgSz;
        uint32_t sctlr = mmioRd32(w.va, cbOff);
        uint32_t cbar  = mmioRd32(w.va, pgSz + 4u * b);
        if ((sctlr & 1u) || cbar != 0u) {
            sm8845_usbcon_printf(" CB%u(sctlr=%u,cbar=0x%x)", b, sctlr & 1u, cbar);
        }
    }
    sm8845_usbcon_printf("\r\n");
    w.close();
}

bool smmuBankIsFree(volatile uint8_t *base, uint32_t nsmr, uint32_t pgSz, uint32_t nPage, uint32_t bank) {
    if (bank == 0u) return false;
    uint64_t cbOff = static_cast<uint64_t>(nPage + bank) * pgSz;
    if (cbOff + pgSz > kSmmuSize) return false;
    for (uint32_t i = 0; i < nsmr && i < 128u; ++i) {
        uint32_t smr = mmioRd32(base, 0x800u + 4u * i);
        uint32_t s2cr = mmioRd32(base, 0xc00u + 4u * i);
        if ((smr >> 31) && (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 0xffu) == bank)) return false;
    }
    uint32_t sctlr = mmioRd32(base, cbOff);
    uint32_t cbar  = mmioRd32(base, pgSz + 4u * bank);
    uint32_t fsr   = mmioRd32(base, cbOff + 0x58u);
    return ((sctlr & 1u) == 0u) && (cbar == 0u || cbar == kAudioCbar) && ((fsr & 0xc00001feu) == 0u);
}

void audioSmmuTlbSync() {
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x610u, gAud.bank); // CB_S1_TLBIASID
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x7f0u, 0u);        // CB_TLBSYNC
    for (unsigned i = 0; i < 1000u && (mmioRd32(gAud.smmu.va, gAud.cbOff + 0x7f4u) & 1u); ++i) {
        IODelay(10);
    }
}

void audioSmmuDown() {
    if (!gAud.smmuLive || !gAud.smmu.va) return;
    uint32_t fsr = mmioRd32(gAud.smmu.va, gAud.cbOff + 0x58u);
    uint32_t farL = mmioRd32(gAud.smmu.va, gAud.cbOff + 0x60u);
    uint32_t farH = mmioRd32(gAud.smmu.va, gAud.cbOff + 0x64u);
    sm8845_usbcon_printf("[rproc] audio smmu teardown: CB%u FSR=0x%08x FAR=0x%x_%08x\r\n",
                         gAud.bank, fsr, farH, farL);
    // SMR VALID off first, then S2CR, then CB SCTLR=0 + TLB + page regs. NEVER write CBAR back to 0 (Gunyah fault)!
    mmioWr32(gAud.smmu.va, 0x800u + 4u * gAud.smr, gAud.foundSmr[0]);
    mmioWr32(gAud.smmu.va, 0x800u + 4u * (gAud.smr + 1u), gAud.foundSmr[1]);
    mmioWr32(gAud.smmu.va, 0xc00u + 4u * gAud.smr, gAud.foundS2cr[0]);
    mmioWr32(gAud.smmu.va, 0xc00u + 4u * (gAud.smr + 1u), gAud.foundS2cr[1]);
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x00u, 0u);
    audioSmmuTlbSync();
    if (fsr) mmioWr32(gAud.smmu.va, gAud.cbOff + 0x58u, fsr);
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x20u, 0u);
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x24u, 0u);
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x30u, 0u);
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x10u, 0u);
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x38u, 0u);
    gAud.smmuLive = false;
    uint32_t ufsAfter[4] = {};
    smmuUfsCensus(gAud.smmu.va, gAud.smmuPage, gAud.smmuNpage, gAud.smmuNcb, ufsAfter, "after-teardown", gAud.ufsBefore);
}

bool audioSmmuUp() {
    if (gAud.smmuLive) return true;
    if (!gAud.smmu.open(kSmmuPhys, kSmmuSize)) {
        sm8845_usbcon_printf("[rproc] audio smmu: map failed\r\n");
        return false;
    }
    uint32_t id0 = mmioRd32(gAud.smmu.va, 0x20u);
    uint32_t id1 = mmioRd32(gAud.smmu.va, 0x24u);
    gAud.smmuNsmr  = id0 & 0xffu;
    gAud.smmuNcb   = id1 & 0xffu;
    gAud.smmuPage  = (id1 >> 31) ? 0x10000u : 0x1000u;
    gAud.smmuNpage = 1u << (((id1 >> 28) & 7u) + 1u);
    if (!smmuUfsCensus(gAud.smmu.va, gAud.smmuPage, gAud.smmuNpage, gAud.smmuNcb, gAud.ufsBefore, "before", nullptr)) {
        sm8845_usbcon_printf("[rproc] audio smmu: REFUSED (UFS census all-ones)\r\n");
        return false;
    }
    // Pick a free bank >= 1 (prefer >= 7 like Iceland to stay clear of UEFI/DPU low banks)
    uint32_t bank = 0;
    for (uint32_t pass = 0; pass < 2u && !bank; ++pass) {
        uint32_t start = (pass == 0u) ? 7u : 1u;
        for (uint32_t b = start; b < gAud.smmuNcb; ++b) {
            if (smmuBankIsFree(gAud.smmu.va, gAud.smmuNsmr, gAud.smmuPage, gAud.smmuNpage, b)) {
                bank = b; break;
            }
        }
    }
    if (!bank) {
        sm8845_usbcon_printf("[rproc] audio smmu: no free context bank\r\n");
        return false;
    }
    gAud.bank = bank;
    gAud.cbOff = static_cast<uint64_t>(gAud.smmuNpage + bank) * gAud.smmuPage;

    // Allocate 3x4KiB contiguous page tables + 64KiB DMA buffer once (kept resident across restarts)
    if (!gAud.ptDesc) {
        gAud.ptDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            0x4000u, 0x000000ffffffffffULL);
        if (!gAud.ptDesc || gAud.ptDesc->prepare() != kIOReturnSuccess) {
            sm8845_usbcon_printf("[rproc] audio smmu: ptDesc alloc failed\r\n");
            return false;
        }
        gAud.ptVa = static_cast<uint8_t *>(gAud.ptDesc->getBytesNoCopy());
        IOByteCount segLen = 0;
        gAud.ptPa = gAud.ptDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (!gAud.ptVa || !gAud.ptPa || segLen < 0x3000u) {
            sm8845_usbcon_printf("[rproc] audio smmu: ptDesc not contiguous\r\n");
            return false;
        }
    }
    if (!gAud.dmaDesc) {
        gAud.dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut),
            kAudioBufSize, 0x000000ffffffffffULL);
        if (!gAud.dmaDesc || gAud.dmaDesc->prepare() != kIOReturnSuccess) {
            sm8845_usbcon_printf("[rproc] audio smmu: dmaDesc alloc failed\r\n");
            return false;
        }
        gAud.dmaVa = static_cast<uint8_t *>(gAud.dmaDesc->getBytesNoCopy());
    }
    bzero(gAud.ptVa, 0x3000u);
    bzero(gAud.dmaVa, kAudioBufSize);
    uint64_t *l1 = reinterpret_cast<uint64_t *>(gAud.ptVa + 0x0000u);
    uint64_t *l2 = reinterpret_cast<uint64_t *>(gAud.ptVa + 0x1000u);
    uint64_t *l3 = reinterpret_cast<uint64_t *>(gAud.ptVa + 0x2000u);
    uint64_t pa1 = gAud.ptPa, pa2 = gAud.ptPa + 0x1000ULL, pa3 = gAud.ptPa + 0x2000ULL;
    l1[(kAudioIova >> 30) & 0x1ffu] = pa2 | 3ULL;
    l2[(kAudioIova >> 21) & 0x1ffu] = pa3 | 3ULL;
    for (uint32_t i = 0; i < kAudioBufSize / 4096u; ++i) {
        IOByteCount seg = 0;
        uint64_t pa = gAud.dmaDesc->getPhysicalSegment(static_cast<IOByteCount>(i) * 4096u, &seg, kIOMemoryMapperNone);
        // Page | AF | ISH | RW unpriv | AttrIndx 0 (NC 0x44) | nG | UXN+PXN
        l3[((kAudioIova >> 12) & 0x1ffu) + i] =
            (pa & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | (1ULL << 11) | (3ULL << 53);
    }
    cleanDcache(gAud.ptVa, 0x3000u);
    cleanDcache(gAud.dmaVa, kAudioBufSize);

    // Program context bank (Stage-1, VA64, 40-bit PASIZE, 32-bit T0SZ) & verify CBAR readback
    mmioWr32(gAud.smmu.va, gAud.smmuPage + 0x800u + 4u * bank, 1u);
    mmioWr32(gAud.smmu.va, gAud.smmuPage + 4u * bank, kAudioCbar);
    uint32_t gotCbar = mmioRd32(gAud.smmu.va, gAud.smmuPage + 4u * bank);
    if (gotCbar != kAudioCbar) {
        sm8845_usbcon_printf("[rproc] audio smmu: CB%u CBAR readback 0x%08x != 0x%08x (not ours)\r\n",
                             bank, gotCbar, kAudioCbar);
        return false;
    }
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x10u, 2u); // TCR2: PASIZE 40-bit
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x20u, static_cast<uint32_t>(pa1));
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x24u, static_cast<uint32_t>(pa1 >> 32) | (bank << 16));
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x30u, (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u);
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x38u, 0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24));
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x3cu, 0u);
    audioSmmuTlbSync();
    uint32_t staleFsr = mmioRd32(gAud.smmu.va, gAud.cbOff + 0x58u);
    if (staleFsr) mmioWr32(gAud.smmu.va, gAud.cbOff + 0x58u, staleFsr);
    mmioWr32(gAud.smmu.va, gAud.cbOff + 0x00u, (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | 1u);

    // Program two SMRs for live.dts qcom,msm-audio-ion: <0x1001 0x80> and <0x1041 0x20> (verify readback!)
    const uint32_t want[2] = { (1u << 31) | (0x80u << 16) | 0x1001u, (1u << 31) | (0x20u << 16) | 0x1041u };
    uint32_t lim = gAud.smmuNsmr < 128u ? gAud.smmuNsmr : 128u;
    bool paired = false;
    uint32_t tries = 0;
    for (uint32_t at = 1u; at + 1u < lim && tries < 12u; ++at) {
        uint32_t f0 = mmioRd32(gAud.smmu.va, 0x800u + 4u * at);
        uint32_t f1 = mmioRd32(gAud.smmu.va, 0x800u + 4u * (at + 1u));
        if ((f0 >> 31) || (f1 >> 31)) continue;
        tries++;
        uint32_t s0 = mmioRd32(gAud.smmu.va, 0xc00u + 4u * at);
        uint32_t s1 = mmioRd32(gAud.smmu.va, 0xc00u + 4u * (at + 1u));
        mmioWr32(gAud.smmu.va, 0xc00u + 4u * at, bank); // TYPE=0 TRANSLATE, CBNDX=bank
        mmioWr32(gAud.smmu.va, 0xc00u + 4u * (at + 1u), bank);
        mmioWr32(gAud.smmu.va, 0x800u + 4u * at, want[0]);
        mmioWr32(gAud.smmu.va, 0x800u + 4u * (at + 1u), want[1]);
        uint32_t g0 = mmioRd32(gAud.smmu.va, 0x800u + 4u * at);
        uint32_t g1 = mmioRd32(gAud.smmu.va, 0x800u + 4u * (at + 1u));
        if (g0 == want[0] && g1 == want[1]) {
            gAud.smr = at;
            gAud.foundSmr[0] = f0; gAud.foundSmr[1] = f1;
            gAud.foundS2cr[0] = s0; gAud.foundS2cr[1] = s1;
            paired = true;
            break;
        }
        // Put back and try next free pair
        mmioWr32(gAud.smmu.va, 0x800u + 4u * at, f0);
        mmioWr32(gAud.smmu.va, 0x800u + 4u * (at + 1u), f1);
        mmioWr32(gAud.smmu.va, 0xc00u + 4u * at, s0);
        mmioWr32(gAud.smmu.va, 0xc00u + 4u * (at + 1u), s1);
    }
    if (!paired) {
        mmioWr32(gAud.smmu.va, gAud.cbOff + 0x00u, 0u);
        sm8845_usbcon_printf("[rproc] audio smmu: no SMR pair accepted 0x1001/0x1041 (tries=%u)\r\n", tries);
        return false;
    }
    gAud.smmuLive = true;
    sm8845_usbcon_printf("[rproc] audio smmu UP: CB%u SMR[%u/%u]=0x%08x/0x%08x IOVA=0x%llx DSP=0x%llx FSR=0x%x\r\n",
                         bank, gAud.smr, gAud.smr + 1u, want[0], want[1],
                         (unsigned long long)kAudioIova, (unsigned long long)kAudioDspAddr,
                         mmioRd32(gAud.smmu.va, gAud.cbOff + 0x58u));
    return true;
}

// ---- MI2S1 TLMM Pinmux (GPIO 121..124) + Live BCLK/WS Toggle Sensor ----
void audioPinsSet(bool enable) {
    static const uint32_t kI2sGpios[4] = { 121u, 122u, 123u, 124u };
    if (enable && !gAud.pinsActive) {
        uint32_t fn = __atomic_load_n(&gAudI2sFunc, __ATOMIC_ACQUIRE) & 0xfu;
        for (unsigned i = 0; i < 4u; ++i) {
            Window w;
            if (w.open(kTlmmPhys + static_cast<uint64_t>(kI2sGpios[i]) * 0x1000ULL, 0x1000)) {
                uint32_t old = mmioRd32(w.va, 0x00u);
                gAud.savedPinCfg[i] = old;
                uint32_t pull = (i == 3u) ? 1u : 0u; // live.dts: sd1 has pull-down; sck/sd0/ws bias-disable
                uint32_t val = (old & ~0x3ffu) | (fn << 2) | (1u << 6) | pull; // 4mA (drv=1)
                mmioWr32(w.va, 0x00u, val);
                w.close();
            }
        }
        gAud.pinsActive = true;
        sm8845_usbcon_printf("[rproc] MI2S1 pins (GPIO 121..124) muxed to func=%u (4mA)\r\n", fn);
    } else if (!enable && gAud.pinsActive) {
        for (unsigned i = 0; i < 4u; ++i) {
            Window w;
            if (w.open(kTlmmPhys + static_cast<uint64_t>(kI2sGpios[i]) * 0x1000ULL, 0x1000)) {
                mmioWr32(w.va, 0x00u, gAud.savedPinCfg[i]);
                w.close();
            }
        }
        gAud.pinsActive = false;
        sm8845_usbcon_printf("[rproc] MI2S1 pins restored\r\n");
    }
}

void audioSampleI2sClocks() {
    Window wSck, wWs;
    uint32_t sckHi = 0, wsHi = 0;
    if (wSck.open(kTlmmPhys + 121ULL * 0x1000ULL, 0x1000) &&
        wWs.open(kTlmmPhys + 123ULL * 0x1000ULL, 0x1000)) {
        for (unsigned i = 0; i < 200u; ++i) {
            sckHi += mmioRd32(wSck.va, 0x04u) & 1u;
            wsHi  += mmioRd32(wWs.va,  0x04u) & 1u;
            IODelay(3);
        }
    }
    wSck.close(); wWs.close();
    gAud.lastSckHi = sckHi;
    gAud.lastWsHi  = wsHi;
    sm8845_usbcon_printf("[rproc] MI2S1 pin toggle check: sck(GPIO121)=%u/200 ws(GPIO123)=%u/200 (%s)\r\n",
                         sckHi, wsHi,
                         (sckHi > 0u && sckHi < 200u && wsHi > 0u && wsHi < 200u) ? "CLOCKS TOGGLING!" : "static");
}

void audioPumpTick() {
    if (!__atomic_load_n(&gAud.running, __ATOMIC_ACQUIRE) || !gAud.playStarted || !gAud.mapHandle || !gGprChan || !gGprUp) {
        return;
    }
    while (gAud.inFlight < kAudioInFlight) {
        uint32_t slot = gAud.nextSlot;
        if (gAud.slotBusy[slot]) break;
        int16_t *dst = reinterpret_cast<int16_t *>(gAud.dmaVa + slot * kAudioSlotStride);
        bool anyNonZero = false;

        uint32_t beepLeft = __atomic_load_n(&gAud.beepFramesLeft, __ATOMIC_ACQUIRE);
        if (beepLeft > 0u) {
            uint32_t n = beepLeft < kAudioPeriodFr ? beepLeft : kAudioPeriodFr;
            uint32_t doneBefore = gAud.beepTotalFrames - beepLeft;
            for (uint32_t i = 0; i < n; ++i) {
                int32_t amp = 2048; // ~ -24 dBFS (clearly audible, completely safe for tablet speakers)
                uint32_t pos = doneBefore + i;
                uint32_t rem = gAud.beepTotalFrames - 1u - pos;
                if (pos < 480u) amp = (amp * static_cast<int32_t>(pos)) / 480;
                if (rem < 480u) amp = (amp * static_cast<int32_t>(rem)) / 480;
                int16_t s = evalSine440(gAud.beepPhase++, amp);
                dst[i * 2u + 0u] = s;
                dst[i * 2u + 1u] = s;
            }
            if (n < kAudioPeriodFr) {
                bzero(dst + n * 2u, (kAudioPeriodFr - n) * 4u);
            }
            __atomic_store_n(&gAud.beepFramesLeft, beepLeft - n, __ATOMIC_RELEASE);
            anyNonZero = true;
        } else if (gAud.pcmRing) {
            uint32_t wr = __atomic_load_n(&gAud.ringWr, __ATOMIC_ACQUIRE);
            uint32_t rd = __atomic_load_n(&gAud.ringRd, __ATOMIC_RELAXED);
            uint32_t avail = wr - rd;
            uint32_t n = avail < kAudioPeriodFr ? avail : kAudioPeriodFr;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t idx = (rd + i) & kPcmRingMask;
                int16_t l = gAud.pcmRing[idx * 2u + 0u];
                int16_t r = gAud.pcmRing[idx * 2u + 1u];
                dst[i * 2u + 0u] = l;
                dst[i * 2u + 1u] = r;
                if (l | r) anyNonZero = true;
            }
            if (n < kAudioPeriodFr) {
                bzero(dst + n * 2u, (kAudioPeriodFr - n) * 4u);
            }
            __atomic_store_n(&gAud.ringRd, rd + n, __ATOMIC_RELEASE);
        } else {
            bzero(dst, kAudioPeriodB);
        }

        if (anyNonZero) gAud.nonZeroPeriods++;
        cleanDcache(dst, kAudioPeriodB);
        uint8_t pkt[GPR_MAX_PACKET];
        uint32_t pktLen = ar_write(pkt, sizeof(pkt), kAudioPort, slot | (kAudioPeriodB << 16),
                                   kAudioDspAddr + static_cast<uint64_t>(slot) * kAudioSlotStride,
                                   gAud.mapHandle, kAudioPeriodB);
        if (!pktLen || opd2515_glink_send(gGprChan, pkt, pktLen) != 0) break;
        gAud.slotBusy[slot] = 1u;
        gAud.inFlight++;
        gAud.writesSent++;
        gAud.nextSlot = (slot + 1u) % kAudioPlaySlots;
    }
    pumpEdgeSends(gEdges[OPD_EDGE_ADSP]);
}

void runAudioStop() {
    sm8845_usbcon_printf("\r\n[rproc] === AudioReach MI2S1 Playback Stop ===\r\n");
    __atomic_store_n(&gAud.running, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gAud.beepFramesLeft, 0u, __ATOMIC_RELEASE);
    opd2515_audio_set_sink(nullptr);
    IOSleep(30);
    serviceEdgeGlink(gEdges[OPD_EDGE_ADSP]);

    uint8_t pkt[GPR_MAX_PACKET];
    if (gGprChan && gGprUp) {
        if (gAud.playStarted) {
            uint32_t n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, AR_OP_GRAPH_STOP, AR_SG_PLAY);
            (void)sendArSync(pkt, n, "GRAPH_STOP(play)");
            gAud.playStarted = false;
        }
        if (gAud.playOpen) {
            uint32_t n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, AR_OP_GRAPH_CLOSE, AR_SG_PLAY);
            (void)sendArSync(pkt, n, "GRAPH_CLOSE(play)");
            gAud.playOpen = false;
        }
        if (gAud.spkStarted) {
            uint32_t n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
            (void)sendArSync(pkt, n, "GRAPH_STOP(spk)");
            gAud.spkStarted = false;
        }
        if (gAud.spkOpen) {
            uint32_t n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER);
            (void)sendArSync(pkt, n, "GRAPH_CLOSE(spk)");
            gAud.spkOpen = false;
        }
        if (gAud.mapHandle) {
            uint32_t n = ar_unmap(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, gAud.mapHandle);
            (void)sendArSync(pkt, n, "MEM_UNMAP");
            gAud.mapHandle = 0;
        }
        if (gAud.prmClkOn) {
            uint32_t n = ar_prm_clock(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, 0x102u, 0u);
            (void)sendArSync(pkt, n, "PRM_CLK_RELEASE(0x102)");
            gAud.prmClkOn = false;
        }
    }
    audioPinsSet(false);
    audioSmmuDown();
    bzero(gAud.slotBusy, sizeof(gAud.slotBusy));
    gAud.inFlight = 0;
    sm8845_usbcon_printf("[rproc] AudioReach playback STOPPED (sent=%llu done=%llu errs=%llu)\r\n",
                         (unsigned long long)gAud.writesSent, (unsigned long long)gAud.writesDone,
                         (unsigned long long)gAud.writeErrs);
}

bool runAudioStart() {
    if (__atomic_load_n(&gAud.running, __ATOMIC_ACQUIRE)) {
        sm8845_usbcon_printf("[rproc] AudioReach playback already RUNNING\r\n");
        return true;
    }
    sm8845_usbcon_printf("\r\n[rproc] === AudioReach MI2S1 Full Playback Pipeline Start ===\r\n");
    if (!gEdges[OPD_EDGE_ADSP].glinkStarted || !gGprUp) {
        sm8845_usbcon_printf("[rproc] ADSP adsp_apps not UP; run `rproc adsp` first\r\n");
        return false;
    }
    if (!gAud.pcmRing) {
        gAud.pcmRing = static_cast<int16_t *>(IOMallocData(kPcmRingFrames * 4u));
        if (!gAud.pcmRing) {
            sm8845_usbcon_printf("[rproc] pcmRing alloc failed\r\n");
            return false;
        }
        bzero(gAud.pcmRing, kPcmRingFrames * 4u);
    }
    if (!audioSmmuUp()) return false;
    audioPinsSet(true);

    uint8_t pkt[GPR_MAX_PACKET];
    const ArFormat fmt = { 48000u, 16u, 2u };
    const uint16_t sdLine = static_cast<uint16_t>(__atomic_load_n(&gAudSdLine, __ATOMIC_ACQUIRE));

    // 1. PRM Secondary MI2S bit clock 1.536 MHz (48k * 16b * 2ch)
    uint32_t n = ar_prm_clock(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, 0x102u, 1536000u);
    if (!sendArSync(pkt, n, "PRM_CLK_SEC_MI2S_IBIT(1.536MHz)")) goto fail;
    gAud.prmClkOn = true;

    // 2. Map 64 KiB DMA buffer at DSP IOVA (0x1_20000000)
    {
        ArAnswer mapAns = {};
        n = ar_map(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, kAudioDspAddr, kAudioBufSize);
        if (!sendArSync(pkt, n, "MEM_MAP(64KiB@0x1_20000000)", &mapAns) || !mapAns.handle) goto fail;
        gAud.mapHandle = mapAns.handle;
    }

    // 3. Open + Config + Prepare + Start Speaker Backend (MI2S1, configurable sdLine)
    n = ar_open_speaker_device(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok);
    if (!sendArSync(pkt, n, "GRAPH_OPEN(spk)")) goto fail;
    gAud.spkOpen = true;
    n = ar_config_speaker_device_sd(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, &fmt, sdLine);
    if (!sendArSync(pkt, n, "SET_CFG(spk_mi2s1)")) goto fail;
    n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER);
    if (!sendArSync(pkt, n, "GRAPH_PREPARE(spk)")) goto fail;
    n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, AR_OP_GRAPH_START, AR_SG_SPEAKER);
    if (!sendArSync(pkt, n, "GRAPH_START(spk)")) goto fail;
    gAud.spkStarted = true;

    audioSampleI2sClocks();

    // 4. Open + Config + Shmem Media Format + Prepare + Start Playback Frontend (connected to Speaker I2S_SINK 0x6051)
    n = ar_open_playback_stream(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok);
    if (!sendArSync(pkt, n, "GRAPH_OPEN(play->spk)")) goto fail;
    gAud.playOpen = true;
    n = ar_config_playback_stream(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, &fmt);
    if (!sendArSync(pkt, n, "SET_CFG(play_dec_cnv)")) goto fail;
    n = ar_config_playback_shmem(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, &fmt);
    if (!sendArSync(pkt, n, "SET_CFG(play_shmem)")) goto fail;
    n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, AR_OP_GRAPH_PREPARE, AR_SG_PLAY);
    if (!sendArSync(pkt, n, "GRAPH_PREPARE(play)")) goto fail;
    n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++gAud.nextTok, AR_OP_GRAPH_START, AR_SG_PLAY);
    if (!sendArSync(pkt, n, "GRAPH_START(play)")) goto fail;
    gAud.playStarted = true;

    bzero(gAud.slotBusy, sizeof(gAud.slotBusy));
    gAud.nextSlot = 0;
    gAud.inFlight = 0;
    __atomic_store_n(&gAud.ringRd, __atomic_load_n(&gAud.ringWr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    __atomic_store_n(&gAud.running, 1u, __ATOMIC_RELEASE);
    opd2515_audio_set_sink(opd2515AudioSink);
    audioPumpTick();
    sm8845_usbcon_printf("[rproc] AudioReach MI2S1 LIVE! (sd=%u func=%u map=0x%x; connected to IOAudio2Device)\r\n",
                         sdLine, __atomic_load_n(&gAudI2sFunc, __ATOMIC_ACQUIRE), gAud.mapHandle);
    return true;

fail:
    sm8845_usbcon_printf("[rproc] AudioReach playback start FAILED; rolling back cleanly...\r\n");
    runAudioStop();
    return false;
}

void runAudioStatus() {
    uint32_t fsr = (gAud.smmuLive && gAud.smmu.va) ? mmioRd32(gAud.smmu.va, gAud.cbOff + 0x58u) : 0u;
    uint32_t wr = __atomic_load_n(&gAud.ringWr, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&gAud.ringRd, __ATOMIC_ACQUIRE);
    sm8845_usbcon_printf(
        "\r\n[rproc] audio: run=%u sd=%u func=%u smmu=(live=%u cb=%u smr=%u fsr=0x%x) map=0x%x\r\n"
        "[rproc] audio: inFlight=%u sent=%llu done=%llu errs=%llu nonZero=%llu sck=%u/200 ws=%u/200\r\n"
        "[rproc] audio: sinkCalls=%llu sinkFrames=%llu overruns=%llu ringFill=%u beepLeft=%u\r\n",
        __atomic_load_n(&gAud.running, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gAudSdLine, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gAudI2sFunc, __ATOMIC_ACQUIRE),
        gAud.smmuLive ? 1u : 0u, gAud.bank, gAud.smr, fsr, gAud.mapHandle,
        gAud.inFlight, (unsigned long long)gAud.writesSent, (unsigned long long)gAud.writesDone,
        (unsigned long long)gAud.writeErrs, (unsigned long long)gAud.nonZeroPeriods,
        gAud.lastSckHi, gAud.lastWsHi,
        (unsigned long long)__atomic_load_n(&gAud.sinkCalls, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&gAud.sinkFrames, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&gAud.sinkOverruns, __ATOMIC_RELAXED),
        wr - rd, __atomic_load_n(&gAud.beepFramesLeft, __ATOMIC_ACQUIRE));
}

// ---- A6.2 DisplayPort Audio (DISPLAY_PORT-RX-0) Graph Lifecycle on ADSP (no PRM clocks!) ----
__attribute__((noinline))
void dpAudioCloseGraphs(const char *why) {
    if (!gDpAud.feOpen && !gDpAud.feStarted && !gDpAud.beOpen && !gDpAud.beStarted) {
        __atomic_store_n(&gDpAud.state, 0u, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&gDpAud.state, 3u, __ATOMIC_RELEASE);
    __atomic_store_n(&gDpAud.beepFramesLeft, 0u, __ATOMIC_RELEASE);
    if (gGprChan && gGprUp) {
        if (gDpAud.feStarted) {
            uint32_t n = ar_graph_command(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, AR_OP_GRAPH_STOP, AR_SG_DP_FE);
            (void)sendArSync(gDpAud.pkt, n, "DP_GRAPH_STOP(fe)");
            gDpAud.feStarted = false;
        }
        if (gDpAud.feOpen) {
            uint32_t n = ar_graph_command(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, AR_OP_GRAPH_CLOSE, AR_SG_DP_FE);
            (void)sendArSync(gDpAud.pkt, n, "DP_GRAPH_CLOSE(fe)");
            gDpAud.feOpen = false;
        }
        if (gDpAud.beStarted) {
            uint32_t n = ar_graph_command(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, AR_OP_GRAPH_STOP, AR_SG_DP_BE);
            (void)sendArSync(gDpAud.pkt, n, "DP_GRAPH_STOP(be)");
            gDpAud.beStarted = false;
        }
        if (gDpAud.beOpen) {
            uint32_t n = ar_graph_command(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, AR_OP_GRAPH_CLOSE, AR_SG_DP_BE);
            (void)sendArSync(gDpAud.pkt, n, "DP_GRAPH_CLOSE(be)");
            gDpAud.beOpen = false;
        }
    }
    bzero(gDpAud.slotBusy, sizeof(gDpAud.slotBusy));
    gDpAud.inFlight = 0u;
    gDpAud.idleStartMs = 0ULL;
    __atomic_store_n(&gDpAud.state, 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[rproc] DP audio graphs CLOSED (%s): sent=%llu done=%llu errs=%llu nonZero=%llu\r\n",
                         why ? why : "-",
                         (unsigned long long)gDpAud.writesSent, (unsigned long long)gDpAud.writesDone,
                         (unsigned long long)gDpAud.writeErrs, (unsigned long long)gDpAud.nonZeroPeriods);
}

__attribute__((noinline))
bool dpAudioOpenGraphs() {
    if (gDpAud.feStarted && gDpAud.beStarted) return true;
    if (!gEdges[OPD_EDGE_ADSP].glinkStarted || !gGprUp) return false;
    if (!gDpAud.pcmRing) {
        gDpAud.pcmRing = static_cast<int16_t *>(IOMallocData(kPcmRingFrames * 4u));
        if (!gDpAud.pcmRing) return false;
        bzero(gDpAud.pcmRing, kPcmRingFrames * 4u);
    }
    if (!gAud.smmuLive && !audioSmmuUp()) return false;
    if (!gAud.mapHandle) {
        ArAnswer mapAns = {};
        uint32_t mn = ar_map(gDpAud.pkt, sizeof(gDpAud.pkt), kAudioPort, ++gAud.nextTok, kAudioDspAddr, kAudioBufSize);
        if (!sendArSync(gDpAud.pkt, mn, "DP_MEM_MAP(96KiB)", &mapAns) || !mapAns.handle) return false;
        gAud.mapHandle = mapAns.handle;
    }

    __atomic_store_n(&gDpAud.state, 1u, __ATOMIC_RELEASE);
    const ArFormat fmt = { 48000u, 16u, 2u };
    // 1. Back-end SG 0x4010: DISPLAY_PORT_SINK (0x07001069 @ 0x60B1) — NO PRM clock needed!
    uint32_t n = ar_open_dp_device(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok);
    if (!sendArSync(gDpAud.pkt, n, "DP_GRAPH_OPEN(be)")) goto fail;
    gDpAud.beOpen = true;
    n = ar_config_dp_device(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, &fmt, 0u, 0u, 0u);
    if (!sendArSync(gDpAud.pkt, n, "DP_SET_CFG(be_dp_rx0)")) goto fail;
    n = ar_graph_command(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, AR_OP_GRAPH_PREPARE, AR_SG_DP_BE);
    if (!sendArSync(gDpAud.pkt, n, "DP_GRAPH_PREPARE(be)")) goto fail;
    n = ar_graph_command(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, AR_OP_GRAPH_START, AR_SG_DP_BE);
    if (!sendArSync(gDpAud.pkt, n, "DP_GRAPH_START(be)")) goto fail;
    gDpAud.beStarted = true;

    // 2. Front-end SG 0x400B: WR_SHMEM(0x60A0) -> DEC(0x60A1) -> CNV(0x60A2) -> DP_SINK(0x60B1)
    n = ar_open_dp_stream(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok);
    if (!sendArSync(gDpAud.pkt, n, "DP_GRAPH_OPEN(fe->be)")) goto fail;
    gDpAud.feOpen = true;
    n = ar_config_dp_stream(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, &fmt);
    if (!sendArSync(gDpAud.pkt, n, "DP_SET_CFG(fe_dec_cnv)")) goto fail;
    n = ar_config_dp_shmem(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, &fmt);
    if (!sendArSync(gDpAud.pkt, n, "DP_SET_CFG(fe_shmem)")) goto fail;
    n = ar_graph_command(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, AR_OP_GRAPH_PREPARE, AR_SG_DP_FE);
    if (!sendArSync(gDpAud.pkt, n, "DP_GRAPH_PREPARE(fe)")) goto fail;
    n = ar_graph_command(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort, ++gAud.nextTok, AR_OP_GRAPH_START, AR_SG_DP_FE);
    if (!sendArSync(gDpAud.pkt, n, "DP_GRAPH_START(fe)")) goto fail;
    gDpAud.feStarted = true;

    bzero(gDpAud.slotBusy, sizeof(gDpAud.slotBusy));
    gDpAud.nextSlot = 0u;
    gDpAud.inFlight = 0u;
    gDpAud.idleStartMs = 0ULL;
    __atomic_store_n(&gDpAud.ringRd, __atomic_load_n(&gDpAud.ringWr, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    __atomic_store_n(&gDpAud.state, 2u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[rproc] DP audio DISPLAY_PORT-RX-0 LIVE! (map=0x%x slots=%u..%u)\r\n",
                         gAud.mapHandle, kDpAudioSlot0, kDpAudioSlot0 + kDpAudioSlots - 1u);
    return true;

fail:
    sm8845_usbcon_printf("[rproc] DP audio DISPLAY_PORT-RX-0 open FAILED; rolling back\r\n");
    dpAudioCloseGraphs("open-fail");
    __atomic_store_n(&gDpAud.state, 4u, __ATOMIC_RELEASE);
    return false;
}

__attribute__((noinline))
void dpAudioTick() {
    const bool allowed = (__atomic_load_n(&gDpAud.allowed, __ATOMIC_ACQUIRE) != 0u);
    const bool beepOn  = (__atomic_load_n(&gDpAud.beepFramesLeft, __ATOMIC_ACQUIRE) > 0u);
    const bool devRun  = (opd2515_audio_dp_is_running() != 0);

    if (!allowed) {
        if (gDpAud.feOpen || gDpAud.beOpen) {
            dpAudioCloseGraphs("disallowed");
        } else if (__atomic_load_n(&gDpAud.state, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&gDpAud.state, 0u, __ATOMIC_RELEASE);
        }
        return;
    }

    const bool wantPlay = devRun || beepOn;
    if (!wantPlay) {
        if (gDpAud.feStarted || gDpAud.beStarted) {
            const uint64_t now = rprocNowMs();
            if (gDpAud.idleStartMs == 0ULL) gDpAud.idleStartMs = now;
            else if (now - gDpAud.idleStartMs >= 1500ULL) dpAudioCloseGraphs("idle");
        }
        return;
    }
    gDpAud.idleStartMs = 0ULL;
    if (!gDpAud.feStarted) {
        if (__atomic_load_n(&gDpAud.state, __ATOMIC_ACQUIRE) == 4u && !beepOn) return;
        if (!dpAudioOpenGraphs()) return;
    }
    if (!gAud.mapHandle || !gGprChan || !gGprUp || !gAud.dmaVa) return;

    while (gDpAud.inFlight < kAudioInFlight) {
        const uint32_t di = gDpAud.nextSlot;
        if (gDpAud.slotBusy[di]) break;
        const uint32_t slot = kDpAudioSlot0 + di;
        int16_t *dst = reinterpret_cast<int16_t *>(gAud.dmaVa + slot * kAudioSlotStride);
        bool anyNonZero = false;

        uint32_t beepLeft = __atomic_load_n(&gDpAud.beepFramesLeft, __ATOMIC_ACQUIRE);
        if (beepLeft > 0u) {
            uint32_t n = beepLeft < kAudioPeriodFr ? beepLeft : kAudioPeriodFr;
            uint32_t doneBefore = gDpAud.beepTotalFrames - beepLeft;
            for (uint32_t i = 0u; i < n; ++i) {
                int32_t amp = 3277; // -20 dBFS 440 Hz stereo sine
                uint32_t pos = doneBefore + i;
                uint32_t rem = gDpAud.beepTotalFrames - 1u - pos;
                if (pos < 480u) amp = (amp * static_cast<int32_t>(pos)) / 480;
                if (rem < 480u) amp = (amp * static_cast<int32_t>(rem)) / 480;
                int16_t s = evalSine440(gDpAud.beepPhase++, amp);
                dst[i * 2u + 0u] = s;
                dst[i * 2u + 1u] = s;
            }
            if (n < kAudioPeriodFr) bzero(dst + n * 2u, (kAudioPeriodFr - n) * 4u);
            __atomic_store_n(&gDpAud.beepFramesLeft, beepLeft - n, __ATOMIC_RELEASE);
            anyNonZero = true;
        } else if (gDpAud.pcmRing) {
            uint32_t wr = __atomic_load_n(&gDpAud.ringWr, __ATOMIC_ACQUIRE);
            uint32_t rd = __atomic_load_n(&gDpAud.ringRd, __ATOMIC_RELAXED);
            uint32_t avail = wr - rd;
            uint32_t n = avail < kAudioPeriodFr ? avail : kAudioPeriodFr;
            for (uint32_t i = 0u; i < n; ++i) {
                uint32_t idx = (rd + i) & kPcmRingMask;
                int16_t l = gDpAud.pcmRing[idx * 2u + 0u];
                int16_t r = gDpAud.pcmRing[idx * 2u + 1u];
                dst[i * 2u + 0u] = l;
                dst[i * 2u + 1u] = r;
                if (l | r) anyNonZero = true;
            }
            if (n < kAudioPeriodFr) bzero(dst + n * 2u, (kAudioPeriodFr - n) * 4u);
            __atomic_store_n(&gDpAud.ringRd, rd + n, __ATOMIC_RELEASE);
        } else {
            bzero(dst, kAudioPeriodB);
        }

        if (anyNonZero) gDpAud.nonZeroPeriods++;
        cleanDcache(dst, kAudioPeriodB);
        uint32_t pktLen = ar_write_dp(gDpAud.pkt, sizeof(gDpAud.pkt), kDpAudioPort,
                                      slot | (kAudioPeriodB << 16),
                                      kAudioDspAddr + static_cast<uint64_t>(slot) * kAudioSlotStride,
                                      gAud.mapHandle, kAudioPeriodB);
        if (!pktLen || opd2515_glink_send(gGprChan, gDpAud.pkt, pktLen) != 0) break;
        gDpAud.slotBusy[di] = 1u;
        gDpAud.inFlight++;
        gDpAud.writesSent++;
        gDpAud.nextSlot = (di + 1u) % kDpAudioSlots;
    }
    pumpEdgeSends(gEdges[OPD_EDGE_ADSP]);
}

__attribute__((noinline))
void runDpAudioStatus() {
    uint32_t wr = __atomic_load_n(&gDpAud.ringWr, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&gDpAud.ringRd, __ATOMIC_ACQUIRE);
    sm8845_usbcon_printf(
        "\r\n[rproc] dpaudio: allow=%u st=%u fe=%u/%u be=%u/%u inFlight=%u sent=%llu done=%llu errs=%llu nonZero=%llu\r\n"
        "[rproc] dpaudio: sinkCalls=%llu sinkFrames=%llu overruns=%llu ringFill=%u beepLeft=%u devRun=%u\r\n",
        __atomic_load_n(&gDpAud.allowed, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gDpAud.state, __ATOMIC_ACQUIRE),
        gDpAud.feOpen ? 1u : 0u, gDpAud.feStarted ? 1u : 0u,
        gDpAud.beOpen ? 1u : 0u, gDpAud.beStarted ? 1u : 0u,
        gDpAud.inFlight, (unsigned long long)gDpAud.writesSent, (unsigned long long)gDpAud.writesDone,
        (unsigned long long)gDpAud.writeErrs, (unsigned long long)gDpAud.nonZeroPeriods,
        (unsigned long long)__atomic_load_n(&gDpAud.sinkCalls, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&gDpAud.sinkFrames, __ATOMIC_RELAXED),
        (unsigned long long)__atomic_load_n(&gDpAud.sinkOverruns, __ATOMIC_RELAXED),
        wr - rd, __atomic_load_n(&gDpAud.beepFramesLeft, __ATOMIC_ACQUIRE),
        opd2515_audio_dp_is_running());
}

__attribute__((noinline))
void runDpAudioBeepCmd() {
    uint32_t ms = __atomic_load_n(&gDpAudArgMs, __ATOMIC_ACQUIRE);
    if (ms < 100u) ms = 100u;
    if (ms > 5000u) ms = 5000u;
    if (!__atomic_load_n(&gDpAud.allowed, __ATOMIC_ACQUIRE)) {
        sm8845_usbcon_printf("[rproc] dpaudio beep refused: DP audio engine not active\r\n");
        return;
    }
    uint32_t fr = ms * 48u;
    gDpAud.beepTotalFrames = fr;
    gDpAud.beepPhase = 0u;
    __atomic_store_n(&gDpAud.beepFramesLeft, fr, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[rproc] dpaudio beep: 440Hz -20dBFS for %u ms (%u frames) on DISPLAY_PORT-RX-0\r\n", ms, fr);
    dpAudioTick();
}

void runAudioGraphProbe() {
    sm8845_usbcon_printf("\r\n[rproc] === AudioReach MI2S1 Speaker Graph Probe (adsp_apps) ===\r\n");
    if (!gEdges[OPD_EDGE_ADSP].glinkStarted || !gGprUp) {
        sm8845_usbcon_printf("[rproc] ADSP adsp_apps not UP; run `rproc adsp` first\r\n");
        return;
    }
    audioPinsSet(true);
    uint8_t pkt[GPR_MAX_PACKET];
    uint32_t tok = 100u;
    const ArFormat fmt = { 48000u, 16u, 2u };
    const uint16_t sdLine = static_cast<uint16_t>(__atomic_load_n(&gAudSdLine, __ATOMIC_ACQUIRE));
    uint32_t n = ar_prm_clock(pkt, sizeof(pkt), kAudioPort, ++tok, 0x102u, 1536000u);
    (void)sendArSync(pkt, n, "PRM_CLK_SEC_MI2S_IBIT(1.536MHz)");
    n = ar_open_speaker_device(pkt, sizeof(pkt), kAudioPort, ++tok);
    bool opened = sendArSync(pkt, n, "GRAPH_OPEN(speaker_mi2s1)");
    if (opened) {
        n = ar_config_speaker_device_sd(pkt, sizeof(pkt), kAudioPort, ++tok, &fmt, sdLine);
        bool cfg = sendArSync(pkt, n, "SET_CFG(mi2s1_48k_16b_2ch)");
        if (cfg) {
            n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++tok, AR_OP_GRAPH_PREPARE, AR_SG_SPEAKER);
            bool prep = sendArSync(pkt, n, "GRAPH_PREPARE(0x4005)");
            if (prep) {
                n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++tok, AR_OP_GRAPH_START, AR_SG_SPEAKER);
                bool started = sendArSync(pkt, n, "GRAPH_START(0x4005)");
                if (started) {
                    IOSleep(20);
                    audioSampleI2sClocks();
                    IOSleep(100);
                    n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++tok, AR_OP_GRAPH_STOP, AR_SG_SPEAKER);
                    (void)sendArSync(pkt, n, "GRAPH_STOP(0x4005)");
                }
            }
        }
        n = ar_graph_command(pkt, sizeof(pkt), kAudioPort, ++tok, AR_OP_GRAPH_CLOSE, AR_SG_SPEAKER);
        (void)sendArSync(pkt, n, "GRAPH_CLOSE(0x4005)");
    }
    n = ar_prm_clock(pkt, sizeof(pkt), kAudioPort, ++tok, 0x102u, 0u);
    (void)sendArSync(pkt, n, "PRM_CLK_RELEASE(0x102)");
    audioPinsSet(false);
}

// ---- WCN7750 WPSS IPCRTR passive QRTR observer + HELLO handshake + Stage-6 QMI bridge ----
OpdGlinkHandle *gWpssIpcrtrChan = nullptr;
bool gWpssIpcrtrUp = false;
bool gWpssHelloSent = false;
uint32_t gWpssQrtrRx = 0;
uint32_t gWpssQrtrSvcs = 0;
volatile uint32_t gWpssWlfwNode = 0;
volatile uint32_t gWpssWlfwPort = 0;
volatile uint32_t gWpssWlfwInst = 0;
typedef void (*WpssQrtrDataCb)(uint32_t src_node, uint32_t src_port, const uint8_t *data, uint32_t len);
WpssQrtrDataCb volatile gWpssQrtrDataCb = nullptr;

void wpssIpcrtrStateCb(void *, int up) {
    gWpssIpcrtrUp = (up != 0);
}

void wpssIpcrtrRecvCb(void *, const uint8_t *data, uint32_t len) {
    gWpssQrtrRx++;
    if (len < 32u) return;
    uint32_t hdr[8];
    memcpy(hdr, data, sizeof(hdr));
    const uint32_t ver = hdr[0], type = hdr[1], srcNode = hdr[2], srcPort = hdr[3], confirmRx = hdr[4], size = hdr[5], dstPort = hdr[7];
    if (ver == 1u && type == 2u && !gWpssHelloSent && gWpssIpcrtrChan) {
        // Reply once with QRTR_TYPE_HELLO (node=1, port=0xfffffffe) so WPSS advertises its NEW_SERVER list
        gWpssHelloSent = true;
        uint32_t reply[13] = {
            1u, 2u, 1u, 0xfffffffeu, 0u, 20u, srcNode, 0xfffffffeu,
            2u, 0u, 0u, 0u, 0u
        };
        opd2515_glink_send(gWpssIpcrtrChan, reply, sizeof(reply));
        sm8845_usbcon_printf("[rproc] WPSS QRTR HELLO rx from node=%u -> sent HELLO reply (node=1)\r\n", srcNode);
    } else if (ver == 1u && type == 4u && len >= 32u + 20u) {
        uint32_t ctrl[5];
        memcpy(ctrl, data + 32u, sizeof(ctrl));
        gWpssQrtrSvcs++;
        sm8845_usbcon_printf("[rproc] WPSS QRTR NEW_SERVER #%u: svc=0x%x inst=0x%x node=%u port=%u\r\n",
                             gWpssQrtrSvcs, ctrl[1], ctrl[2], ctrl[3], ctrl[4]);
        if (ctrl[1] == 0x45u) { // QMI_WLFW_SERVICE_ID_V01
            __atomic_store_n(&gWpssWlfwNode, ctrl[3], __ATOMIC_RELEASE);
            __atomic_store_n(&gWpssWlfwPort, ctrl[4], __ATOMIC_RELEASE);
            __atomic_store_n(&gWpssWlfwInst, ctrl[2], __ATOMIC_RELEASE);
        }
    } else if (ver == 1u && type == 1u) { // QRTR_TYPE_DATA
        if (confirmRx && gWpssIpcrtrChan) {
            // Qualcomm QRTR flow control: reply QRTR_TYPE_RESUME_TX (7) so WPSS doesn't stall at packet #10
            uint32_t res[13] = {
                1u, 7u, 1u, dstPort, 0u, 20u, srcNode, srcPort,
                7u, 1u, dstPort, 0u, 0u
            };
            (void)opd2515_glink_send(gWpssIpcrtrChan, res, sizeof(res));
        }
        WpssQrtrDataCb cb = __atomic_load_n(&gWpssQrtrDataCb, __ATOMIC_ACQUIRE);
        uint32_t payLen = (32u + size <= len) ? size : (len - 32u);
        if (cb) {
            cb(srcNode, srcPort, data + 32u, payLen);
        } else if (gWpssQrtrRx <= 16u) {
            sm8845_usbcon_printf("[rproc] WPSS QRTR DATA rx#%u: src=%u:%u sz=%u\r\n",
                                 gWpssQrtrRx, srcNode, srcPort, payLen);
        }
    } else if (gWpssQrtrRx <= 16u) {
        sm8845_usbcon_printf("[rproc] WPSS QRTR rx#%u: ver=%u type=%u src=%u:%u sz=%u len=%u\r\n",
                             gWpssQrtrRx, ver, type, srcNode, srcPort, size, len);
    }
}

void runWpssStop() {
    sm8845_usbcon_printf("\r\n[rproc] === Clean WPSS Stop (SMP2P stop -> PAS_SHUTDOWN(6) -> AOSS wpss=off) ===\r\n");
    EdgeState &e = gEdges[OPD_EDGE_WPSS];
    if (e.p2p.out && e.stopEntry >= 0) {
        if (qcom_smp2p_update(&e.p2p, e.stopEntry, 1u, 1u)) { // master-kernel stop bit
            kickEdgeSmp2p(e);
        }
        waitUntil(1000, [&] {
            serviceEdgeSmp2p(e);
            return (e.slaveBits & (1u << 3)) != 0; // stop-ack
        });
        sm8845_usbcon_printf("[rproc] WPSS SMP2P stop-ack slave=0x%x\r\n", e.slaveBits);
    }
    ScmResult sr = callScm(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasWpss, 0, 0);
    sm8845_usbcon_printf("[rproc] PAS_SHUTDOWN(wpss=6): x0=%lld\r\n", (long long)sr.x0);
    qcom_qmp_send(&gQmp, "{class: image, res: load_state, name: wpss, val: off}");
    if (!waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; })) {
        qcom_qmp_abandon(&gQmp);
    }
    e.glinkStarted = false;
    e.handedOver = false;
    e.slaveBits = 0;
    bzero(&e.p2p, sizeof(e.p2p));
    e.stopEntry = -1;
    gWpssWlanEntry = -1;
    gWpssSocWakeEntry = -1;
    gWpssEpPsEntry = -1;
    gWpssSocWakeSeq = 0u;
    gWpssEpPsSeq = 0u;
    gWpssInWlanLast = 0u;
    gWpssInSocWakeLast = 0u;
    bzero(&e.glink, sizeof(e.glink));
    if (gWpssIpcrtrChan) {
        IOLockLock(gClientLock);
        gWpssIpcrtrChan->glink = nullptr;
        gWpssIpcrtrChan->head = 0;
        gWpssIpcrtrChan->count = 0;
        gWpssBigTxLen = 0;
        IOLockUnlock(gClientLock);
    }
    gWpssIpcrtrUp = false;
    gWpssHelloSent = false;
    __atomic_store_n(&gWpssWlfwNode, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWpssWlfwPort, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWpssWlfwInst, 0u, __ATOMIC_RELEASE);
}

void runQmpSendCmd() {
    int32_t rc = -19;
    if (ensureMapped() && ensureIrqs() && ensureAossOpen()) {
        qcom_qmp_send(&gQmp, gQmpArgMsg);
        if (waitUntil(1000, [] { return qcom_qmp_step(&gQmp) == QcomQmpOpen; })) {
            rc = 0;
        } else {
            qcom_qmp_abandon(&gQmp);
            rc = -60;
        }
    }
    sm8845_usbcon_printf("[rproc] AOSS QMP '%s' -> rc=%d\r\n", gQmpArgMsg, rc);
    __atomic_store_n(&gQmpArgRc, rc, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gQmpDoneSeq, 1u, __ATOMIC_ACQ_REL);
}

volatile uint32_t gWpssRestartDoneSeq = 0;

void runWpssRestart() {
    runWpssStop();
    voteWpssRails(0, 0);
    IOSleep(250);
    gWpssForceColdBoot = true;
    runWpssBringup();
    __atomic_fetch_add(&gWpssRestartDoneSeq, 1u, __ATOMIC_ACQ_REL);
}

void runWpssSocWakeCmd() {
    int32_t rc = -19;
    EdgeState &e = gEdges[OPD_EDGE_WPSS];
    const uint32_t wake = __atomic_load_n(&gWpssSocWakeArg, __ATOMIC_ACQUIRE);
    if (e.p2p.out && gWpssSocWakeEntry >= 0) {
        // Exact stock icnss2.ko icnss_send_smp2p (0x5d84..0x5e40):
        //   val = 4 (SOC WAKE REQUEST), val = 5 (SOC WAKE RELEASE)
        //   word = ((seq++) << 16) | val, mask = 0xffffffff, wait up to 500ms for inbound 'wlan_soc_wake' change!
        const uint32_t ackBefore = __atomic_load_n(&gWpssSocWakeAckSeq, __ATOMIC_ACQUIRE);
        const uint32_t irqsBefore = e.smp2pIrqs;
        if (gWpssEpPsEntry >= 0) {
            // Exact stock icnss_prevent_l1(7) / icnss_allow_l1(6) via 'wlan_ep_power_save'
            const uint32_t epWord = (static_cast<uint32_t>(gWpssEpPsSeq++) << 16) | (wake ? 7u : 6u);
            if (qcom_smp2p_update(&e.p2p, gWpssEpPsEntry, 0xffffffffu, epWord)) {
                kickEdgeSmp2p(e);
            }
            sm8845_usbcon_printf("[rproc] WPSS SMP2P 'wlan_ep_power_save' -> 0x%08x (%s)\r\n",
                                 epWord, wake ? "PREVENT_L1" : "ALLOW_L1");
        }
        const uint32_t cmdVal = wake ? 4u : 5u;
        const uint32_t word = (static_cast<uint32_t>(gWpssSocWakeSeq++) << 16) | cmdVal;
        sm8845_usbcon_printf("[rproc] WPSS SMP2P 'wlan_soc_wake' -> 0x%08x (%s, irqs=%u)\r\n",
                             word, wake ? "WAKE" : "SLEEP", irqsBefore);
        if (qcom_smp2p_update(&e.p2p, gWpssSocWakeEntry, 0xffffffffu, word)) {
            kickEdgeSmp2p(e);
        }
        const bool acked = waitUntil(500, [&] {
            serviceEdgeSmp2p(e);
            return __atomic_load_n(&gWpssSocWakeAckSeq, __ATOMIC_ACQUIRE) != ackBefore;
        });
        rc = acked ? 0 : -60;
        sm8845_usbcon_printf("[rproc] WPSS SMP2P 'wlan_soc_wake' (%s) -> %s (in=0x%x slave=0x%x irqs=%u->%u)\r\n",
                             wake ? "WAKE" : "SLEEP", acked ? "ACKED" : "TIMEOUT",
                             gWpssInSocWakeLast, e.slaveBits, irqsBefore, e.smp2pIrqs);
        if (!acked) opd2515_wpss_smp2p_dump();
    }
    __atomic_store_n(&gWpssSocWakeRc, rc, __ATOMIC_RELEASE);
    __atomic_fetch_add(&gWpssSocWakeDoneSeq, 1u, __ATOMIC_ACQ_REL);
}

void ensureWpssIpcrtrRegistered() {
    if (!gWpssIpcrtrChan) {
        const OpdGlinkClient cb = { wpssIpcrtrStateCb, wpssIpcrtrRecvCb };
        gWpssIpcrtrChan = opd2515_glink_register(OPD_EDGE_WPSS, "IPCRTR", 4096u, 4u, 0, &cb, nullptr);
    }
}

void runGprProbe() {
    sm8845_usbcon_printf("\r\n[rproc] === AudioReach GPR SPF Readiness Probe (adsp_apps) ===\r\n");
    if (!gEdges[OPD_EDGE_ADSP].glinkStarted) {
        sm8845_usbcon_printf("[rproc] ADSP not started yet; run `rproc adsp` first\r\n");
        return;
    }
    ensureGprChannelRegistered();
    applyEdgeClients(gEdges[OPD_EDGE_ADSP]);
    serviceEdgeGlink(gEdges[OPD_EDGE_ADSP]);
    if (!gGprUp) {
        waitUntil(1500, [] { return gGprUp; });
    }
    if (gGprUp) {
        gpr_spf_init(&gSpfProbe, 0x2001u, 5u);
        uint8_t pkt[GPR_HEADER_BYTES];
        uint32_t n = gpr_spf_next(&gSpfProbe, pkt);
        if (n) {
            opd2515_glink_send(gGprChan, pkt, n);
            pumpEdgeSends(gEdges[OPD_EDGE_ADSP]);
        }
    }
    waitUntil(1500, [] { return gSpfProbe.answers > 0; });
    sm8845_usbcon_printf("[rproc] AudioReach SPF summary: up=%u state=%u ans=%u err=%u status=0x%x\r\n",
                         gGprUp ? 1u : 0u, gSpfProbe.state, gSpfProbe.answers, gSpfProbe.errors, gSpfProbe.last_status);
}

// ---- Strictly Read-Only TFA98xx / I2C20 / MI2S1 Survey + Safe Interactive I2C20 Tool (`rproc tfa ...`) ----
constexpr uint64_t kGccPhys    = 0x00100000ULL;
constexpr uint64_t kQup3Phys   = 0x019c0000ULL;
constexpr uint64_t kI2c20Phys  = 0x01990000ULL; // QUPv3 wrap3 SE4 (live.dts i2c@1990000)

bool checkWrap3Clocks(Window &gccVote, Window &gcc23, Window &gccA8, bool enableVote, uint32_t *outS4Cbcr) {
    uint32_t v18 = mmioRd32(gccVote.va, 0x018u);
    uint32_t cMahb = mmioRd32(gcc23.va, 0x3f0u);
    uint32_t cSahb = mmioRd32(gcc23.va, 0x3f4u);
    uint32_t cCore = mmioRd32(gcc23.va, 0x3f8u);
    uint32_t cC2x  = mmioRd32(gcc23.va, 0x40cu);
    uint32_t cS4a  = mmioRd32(gccA8.va, 0x4ecu); // S4 branch candidate A (stride 0x144 before S5@0xa8630)
    uint32_t cS4b  = mmioRd32(gccA8.va, 0x500u); // S4 branch candidate B
    uint32_t cS5   = mmioRd32(gccA8.va, 0x630u); // S5 branch (verified from kaanapali/bt)
    sm8845_usbcon_printf("[rproc] GCC wrap3 vote(0x52018)=0x%08x (mahb=%u sahb=%u core=%u c2x=%u s4=%u s5=%u)\r\n",
                         v18, (v18 >> 8) & 1u, (v18 >> 9) & 1u, (v18 >> 10) & 1u, (v18 >> 11) & 1u,
                         (v18 >> 16) & 1u, (v18 >> 17) & 1u);
    sm8845_usbcon_printf("[rproc] GCC wrap3 CBCRs: mahb=0x%08x sahb=0x%08x core=0x%08x c2x=0x%08x s4a(4ec)=0x%08x s4b(500)=0x%08x s5(630)=0x%08x\r\n",
                         cMahb, cSahb, cCore, cC2x, cS4a, cS4b, cS5);
    if (enableVote) {
        const uint32_t want = (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 16);
        if ((v18 & want) != want) {
            mmioWr32(gccVote.va, 0x018u, v18 | want);
            for (unsigned i = 0; i < 100u; ++i) {
                cCore = mmioRd32(gcc23.va, 0x3f8u);
                cC2x  = mmioRd32(gcc23.va, 0x40cu);
                cS4a  = mmioRd32(gccA8.va, 0x4ecu);
                cS4b  = mmioRd32(gccA8.va, 0x500u);
                if (((cCore | cC2x) & (1u << 31)) == 0 && (((cS4a & (1u << 31)) == 0) || ((cS4b & (1u << 31)) == 0))) break;
                IODelay(10);
            }
            v18 = mmioRd32(gccVote.va, 0x018u);
            cMahb = mmioRd32(gcc23.va, 0x3f0u);
            cSahb = mmioRd32(gcc23.va, 0x3f4u);
            sm8845_usbcon_printf("[rproc] GCC wrap3 after vote: v18=0x%08x mahb=0x%08x sahb=0x%08x core=0x%08x c2x=0x%08x s4a=0x%08x s4b=0x%08x\r\n",
                                 v18, cMahb, cSahb, cCore, cC2x, cS4a, cS4b);
        }
    }
    if (outS4Cbcr) *outS4Cbcr = ((cS4a & (1u << 31)) == 0) ? cS4a : cS4b;
    const bool votesOn = ((v18 >> 8) & 0xfu) == 0xfu;
    const bool coreOn  = ((cCore & (1u << 31)) == 0) && ((cC2x & (1u << 31)) == 0);
    return votesOn && coreOn;
}

void runTfaSurveyReadOnly() {
    sm8845_usbcon_printf("\r\n[rproc] === Read-Only Speaker PA (TFA98xx@34/35) + I2C20 + MI2S1 Survey ===\r\n");
    static const struct { const char *name; uint32_t gpio; } kPins[] = {
        { "tfa34_rst", 129u }, { "tfa35_rst", 164u },
        { "i2c20_sda",  52u }, { "i2c20_scl",  53u },
        { "i2s1_sck",  121u }, { "i2s1_sd0",  122u }, { "i2s1_ws", 123u }, { "i2s1_sd1", 124u },
    };
    for (const auto &p : kPins) {
        Window w;
        if (w.open(kTlmmPhys + static_cast<uint64_t>(p.gpio) * 0x1000ULL, 0x1000)) {
            uint32_t cfg = mmioRd32(w.va, 0x00u);
            uint32_t io  = mmioRd32(w.va, 0x04u);
            sm8845_usbcon_printf("[rproc]   %-9s (GPIO %3u): CFG=0x%08x (func=%u oe=%u drv=%u pull=%u) IO=0x%08x (in=%u out=%u)\r\n",
                                 p.name, p.gpio, cfg, (cfg >> 2) & 0xfu, (cfg >> 9) & 1u,
                                 (cfg >> 6) & 7u, cfg & 3u, io, io & 1u, (io >> 1) & 1u);
            w.close();
        }
    }
    Window gccVote, gcc23, gccA8;
    if (gccVote.open(kGccPhys + 0x52000ULL, 0x1000) &&
        gcc23.open(kGccPhys + 0x23000ULL, 0x1000) &&
        gccA8.open(kGccPhys + 0xa8000ULL, 0x1000)) {
        if (checkWrap3Clocks(gccVote, gcc23, gccA8, false, nullptr)) {
            Window q3, se;
            if (q3.open(kQup3Phys, 0x1000) && se.open(kI2c20Phys, 0x4000)) {
                sm8845_usbcon_printf("[rproc] QUP3 hwver=0x%08x | SE4(i2c@1990000) fw=0x%08x clk=0x%08x scl=0x%08x irq=0x%08x\r\n",
                                     mmioRd32(q3.va, 0x04u), mmioRd32(se.va, GENI_FW_REVISION),
                                     mmioRd32(se.va, GENI_CLK_CFG), mmioRd32(se.va, GENI_SCL_COUNTERS),
                                     mmioRd32(se.va, GENI_M_IRQ_STATUS));
            }
            q3.close(); se.close();
        } else {
            sm8845_usbcon_printf("[rproc] QUP3 wrap3 clocks OFF at idle (SE4 registers NOT read; run `rproc tfa id` to vote+read IDs)\r\n");
        }
    }
    gccVote.close(); gcc23.close(); gccA8.close();
}

// ---- Open-Drain TLMM GPIO 52(SDA) / GPIO 53(SCL) 100 kHz Bit-Bang I2C20 ----
// Proven on SM8850 (UniXNU-iceland): QUPv3 SE4 uses GPI DMA in Android so FIFO mode is disabled
// (GENI_IF_DISABLE=1). Driving GPIO 52/53 open-drain directly works with zero QUP clock risk and
// restores both pins' CFG registers cleanly after every session.
struct BbI2c {
    Window wSda, wScl;
    uint32_t savedSda = 0, savedScl = 0;
    uint32_t halfTicks = 0, msTicks = 0;
    bool open = false;

    static constexpr uint32_t kOeBit      = 1u << 9;
    static constexpr uint32_t kEgpioPres  = 1u << 11;
    static constexpr uint32_t kEgpioEn    = 1u << 12;

    void waitHalf() const {
        uint64_t end = mach_absolute_time() + halfTicks;
        while (mach_absolute_time() < end) {}
    }
    void pinInit(volatile uint8_t *va) const {
        uint32_t v = mmioRd32(va, 0x00u) & ~0x3ffu;
        mmioWr32(va, 0x04u, 0u); // output latch = 0 (pull LOW when OE=1)
        v |= 3u;                 // pull-up = 3, func = 0 (GPIO), drv = 0 (2mA), OE = 0 (released)
        if (v & kEgpioPres) v |= kEgpioEn;
        mmioWr32(va, 0x00u, v);
    }
    void low(volatile uint8_t *va) const { mmioWr32(va, 0x00u, mmioRd32(va, 0x00u) | kOeBit); }
    void rel(volatile uint8_t *va) const { mmioWr32(va, 0x00u, mmioRd32(va, 0x00u) & ~kOeBit); }
    uint32_t lvl(volatile uint8_t *va) const { return mmioRd32(va, 0x04u) & 1u; }

    bool sclHigh() const {
        rel(wScl.va);
        uint64_t end = mach_absolute_time() + msTicks;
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
        bool ack = (lvl(wSda.va) == 0u);
        low(wScl.va); waitHalf();
        return ack;
    }
    uint8_t inByte(bool sendAck) const {
        uint8_t b = 0;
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

    bool begin() {
        uint64_t t = 0;
        nanoseconds_to_absolutetime(5000ULL, &t); // 5 us half-period (~100 kHz)
        halfTicks = t ? static_cast<uint32_t>(t) : 1u;
        nanoseconds_to_absolutetime(1000000ULL, &t); // 1 ms clock-stretch limit
        msTicks = t ? static_cast<uint32_t>(t) : 1000u;
        if (!wSda.open(kTlmmPhys + 52ULL * 0x1000ULL, 0x1000) ||
            !wScl.open(kTlmmPhys + 53ULL * 0x1000ULL, 0x1000)) {
            wSda.close(); wScl.close();
            return false;
        }
        savedSda = mmioRd32(wSda.va, 0x00u);
        savedScl = mmioRd32(wScl.va, 0x00u);
        pinInit(wSda.va);
        pinInit(wScl.va);
        waitHalf(); waitHalf();
        open = true;
        if (!lvl(wSda.va) || !lvl(wScl.va)) {
            busClear();
        }
        return lvl(wSda.va) && lvl(wScl.va);
    }
    void end() {
        if (!open) return;
        mmioWr32(wSda.va, 0x00u, savedSda);
        mmioWr32(wScl.va, 0x00u, savedScl);
        wSda.close(); wScl.close();
        open = false;
    }
    bool probeAddr(uint8_t addr) const {
        start();
        bool ack = outByte(static_cast<uint8_t>((static_cast<uint32_t>(addr) << 1) | 1u));
        if (ack) (void)inByte(false);
        stop();
        return ack;
    }
    int32_t read16(uint8_t addr, uint8_t reg) const {
        for (int tries = 0; tries < 3; ++tries) {
            start();
            if (!outByte(static_cast<uint8_t>(static_cast<uint32_t>(addr) << 1)) || !outByte(reg)) {
                stop(); busClear(); continue;
            }
            start();
            if (!outByte(static_cast<uint8_t>((static_cast<uint32_t>(addr) << 1) | 1u))) {
                stop(); busClear(); continue;
            }
            uint8_t hi = inByte(true);
            uint8_t lo = inByte(false);
            stop();
            return (static_cast<int32_t>(hi) << 8) | lo;
        }
        return -1;
    }
    bool write16(uint8_t addr, uint8_t reg, uint16_t val) const {
        for (int tries = 0; tries < 3; ++tries) {
            start();
            bool ok = outByte(static_cast<uint8_t>(addr << 1)) && outByte(reg) &&
                      outByte(static_cast<uint8_t>(val >> 8)) && outByte(static_cast<uint8_t>(val & 0xffu));
            stop();
            if (ok) return true;
            busClear();
        }
        return false;
    }
    bool update16(uint8_t addr, uint8_t reg, uint16_t mask, uint16_t bits) const {
        int32_t v = read16(addr, reg);
        if (v < 0) return false;
        uint16_t nv = static_cast<uint16_t>((static_cast<uint16_t>(v) & ~mask) | (bits & mask));
        return write16(addr, reg, nv);
    }
};

uint16_t gTfaRev[2] = { 0, 0 }; // cached rev IDs for 0x34 and 0x35

void runTfaScanReadOnly() {
    sm8845_usbcon_printf("\r\n[rproc] === Read-Only I2C20 (GPIO 52/53 bit-bang) Address Scan 0x30..0x48 ===\r\n");
    BbI2c bus;
    if (!bus.begin()) {
        sm8845_usbcon_printf("[rproc] i2c20 bit-bang: bus NOT idle (SDA=%u SCL=%u)\r\n",
                             bus.open ? bus.lvl(bus.wSda.va) : 9u, bus.open ? bus.lvl(bus.wScl.va) : 9u);
        bus.end();
        return;
    }
    sm8845_usbcon_printf("[rproc] i2c20 idle (SDA=1 SCL=1); ACKs:");
    uint32_t found = 0;
    for (uint8_t a = 0x30u; a <= 0x48u; ++a) {
        if (bus.probeAddr(a)) {
            sm8845_usbcon_printf(" 0x%02x", a);
            found++;
        }
    }
    sm8845_usbcon_printf(" (total=%u)\r\n", found);
    bus.end();
}

void runTfaIdReadOnly() {
    sm8845_usbcon_printf("\r\n[rproc] === Read-Only TFA98xx@34/35 Probe (GPIO 52/53 Bit-Bang I2C20) ===\r\n");
    BbI2c bus;
    if (!bus.begin()) {
        sm8845_usbcon_printf("[rproc] i2c20 bit-bang: bus NOT idle\r\n");
        bus.end();
        return;
    }
    static const uint8_t kAddrs[2] = { 0x34u, 0x35u };
    for (unsigned idx = 0; idx < 2u; ++idx) {
        uint8_t addr = kAddrs[idx];
        int32_t r03 = bus.read16(addr, 0x03u);
        if (r03 < 0) {
            sm8845_usbcon_printf("[rproc]   tfa98xx@0x%02x: NO ANSWER\r\n", addr);
            continue;
        }
        gTfaRev[idx] = static_cast<uint16_t>(r03);
        int32_t r00 = bus.read16(addr, 0x00u);
        int32_t r01 = bus.read16(addr, 0x01u);
        int32_t r02 = bus.read16(addr, 0x02u);
        int32_t r10 = bus.read16(addr, 0x10u);
        int32_t r11 = bus.read16(addr, 0x11u);
        int32_t r12 = bus.read16(addr, 0x12u);
        int32_t r20 = bus.read16(addr, 0x20u);
        int32_t r21 = bus.read16(addr, 0x21u);
        int32_t r22 = bus.read16(addr, 0x22u);
        sm8845_usbcon_printf(
            "[rproc]   tfa98xx@0x%02x: REV(03)=0x%04x CTL0(00)=0x%04x(pwdn=%d amp=%d) CTL1(01)=0x%04x AUD(02)=0x%04x\r\n"
            "[rproc]                  STS(10..12)=0x%04x/0x%04x/0x%04x(st=%d) TDM(20..22)=0x%04x/0x%04x/0x%04x\r\n",
            addr, r03 & 0xffff, r00 & 0xffff, r00 >= 0 ? (r00 & 1) : -1, r00 >= 0 ? ((r00 >> 3) & 1) : -1,
            r01 & 0xffff, r02 & 0xffff, r10 & 0xffff, r11 & 0xffff, r12 & 0xffff, r12 >= 0 ? (r12 & 0xf) : -1,
            r20 & 0xffff, r21 & 0xffff, r22 & 0xffff);
    }
    bus.end();
}

void runTfaDumpReadOnly() {
    uint8_t addr = static_cast<uint8_t>(__atomic_load_n(&gTfaArgAddr, __ATOMIC_ACQUIRE));
    if (addr != 0x34u && addr != 0x35u) {
        sm8845_usbcon_printf("[rproc] tfa dump: only 0x34/0x35 allowed\r\n");
        return;
    }
    sm8845_usbcon_printf("\r\n[rproc] === Read-Only TFA98xx@0x%02x Register Dump ===\r\n", addr);
    BbI2c bus;
    if (!bus.begin()) { bus.end(); return; }
    static const uint8_t kRegs[] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x08,
        0x10, 0x11, 0x12, 0x13, 0x14, 0x20, 0x21, 0x22,
        0x23, 0x24, 0x26, 0x50, 0x51, 0x52, 0x58, 0x5a,
        0x5b, 0x5c, 0x5f, 0x61, 0x62, 0x63, 0x70, 0x74,
        0x75, 0x76, 0x78, 0x7c, 0xf0, 0xf3, 0xf4, 0xfb
    };
    for (unsigned i = 0; i < sizeof(kRegs); ++i) {
        int32_t v = bus.read16(addr, kRegs[i]);
        if ((i & 7u) == 0u) sm8845_usbcon_printf("[rproc]  ");
        if (v >= 0) sm8845_usbcon_printf(" %02x=%04x", kRegs[i], v & 0xffff);
        else        sm8845_usbcon_printf(" %02x=ERR ", kRegs[i]);
        if ((i & 7u) == 7u || i + 1u == sizeof(kRegs)) sm8845_usbcon_printf("\r\n");
    }
    bus.end();
}

void runTfaSingleOp(bool isWrite) {
    uint8_t addr = static_cast<uint8_t>(__atomic_load_n(&gTfaArgAddr, __ATOMIC_ACQUIRE));
    uint8_t reg  = static_cast<uint8_t>(__atomic_load_n(&gTfaArgReg, __ATOMIC_ACQUIRE));
    uint16_t val = static_cast<uint16_t>(__atomic_load_n(&gTfaArgVal, __ATOMIC_ACQUIRE));
    if (addr != 0x34u && addr != 0x35u) {
        sm8845_usbcon_printf("[rproc] tfa: REFUSED addr=0x%02x (only 0x34/0x35 allowed)\r\n", addr);
        return;
    }
    BbI2c bus;
    if (!bus.begin()) {
        sm8845_usbcon_printf("[rproc] tfa: I2C20 bus not idle\r\n");
        bus.end();
        return;
    }
    if (isWrite) {
        bool ok = bus.write16(addr, reg, val);
        int32_t rb = ok ? bus.read16(addr, reg) : -1;
        sm8845_usbcon_printf("[rproc] tfa WR 0x%02x[0x%02x] <= 0x%04x %s (rb=0x%04x)\r\n",
                             addr, reg, val, ok ? "OK" : "ERR", rb >= 0 ? (rb & 0xffff) : 0);
    } else {
        int32_t rd = bus.read16(addr, reg);
        sm8845_usbcon_printf("[rproc] tfa RD 0x%02x[0x%02x] => %s (0x%04x)\r\n",
                             addr, reg, rd >= 0 ? "OK" : "ERR", rd >= 0 ? (rd & 0xffff) : 0);
    }
    bus.end();
}

void runTfaInit() {
    sm8845_usbcon_printf("\r\n[rproc] === TFA98xx@34/35 Safe Auto-Detect Init (left PWDN + MUTED) ===\r\n");
    BbI2c bus;
    if (!bus.begin()) { sm8845_usbcon_printf("[rproc] tfa init: bus not idle\r\n"); bus.end(); return; }
    static const uint8_t kAddrs[2] = { 0x34u, 0x35u };
    for (unsigned idx = 0; idx < 2u; ++idx) {
        uint8_t a = kAddrs[idx];
        int32_t rev = bus.read16(a, 0x03u);
        if (rev < 0) {
            sm8845_usbcon_printf("[rproc]   0x%02x: NO ANSWER\r\n", a);
            continue;
        }
        gTfaRev[idx] = static_cast<uint16_t>(rev);
        if (rev == 0x9866) {
            // Pure TFA9866 (0xf3==0x0000, verified on OPD2515 Boot #60):
            // Soft-reset preserves factory TFA9866 OTP (AUD 0x02=0x0008 48kHz, 0x5f=0x00c0, 0x76=0xf000).
            // Configure 32fs (1.536 MHz) 2-slot 16-bit I2S: 0x20=0x0f21 (no CLKOOR), 0x21=0x0107 (no TDMERR).
            bus.write16(a, 0x00u, 0x0002u); // soft reset (restores 0xf261 PWDN=1 + factory OTP)
            IODelay(2000);
            bus.write16(a, 0x20u, 0x0f21u); // 32fs (1.536 MHz), 16-bit slots, 2 slots, TDMEN=1
            bus.write16(a, 0x21u, 0x0107u); // TX slots 0/1, 2-slot mode (clears TDMERR)
            bus.write16(a, 0x22u, 0x0210u); // RX audio slot mapping
            bus.write16(a, 0x10u, 0xffffu); // clear latched status flags
            bus.write16(a, 0x44u, 0xffffu); // clear latched interrupts
            sm8845_usbcon_printf("[rproc]   0x%02x: TFA9866 (REV=0x%04x) initialized (32fs 16b I2S, PWDN)\r\n",
                                 a, rev & 0xffff);
        } else if ((rev & 0xff) == 0x74 || (rev & 0xff) == 0x78 || (rev & 0xff) == 0x72 || (rev & 0xff) == 0x94) {
            // TFA9874 / TFA9878 / TFA9872 / TFA9894 TFA2-v6 family: safe minimal I2S 48kHz 16-bit stereo init
            bus.write16(a, 0x00u, 0x0002u); // soft reset (I2CR)
            IODelay(2000);
            bus.write16(a, 0x02u, 0x0008u); // AUDFS=8 (48 kHz)
            // Keep default 2-slot 16-bit I2S timing from reset, select L/R channel via TDM_SRC_SPKS (0x22)
            int32_t t20 = bus.read16(a, 0x20u);
            int32_t t21 = bus.read16(a, 0x21u);
            int32_t t22 = bus.read16(a, 0x22u);
            bus.write16(a, 0x44u, 0xffffu); // clear interrupts
            bus.write16(a, 0x00u, 0x0001u); // PWDN=1, AMPE=0
            sm8845_usbcon_printf("[rproc]   0x%02x: TFA98xx-v6 (REV=0x%04x) reset+48kHz init (TDM=0x%04x/0x%04x/0x%04x, PWDN)\r\n",
                                 a, rev & 0xffff, t20 & 0xffff, t21 & 0xffff, t22 & 0xffff);
        } else {
            sm8845_usbcon_printf("[rproc]   0x%02x: UNKNOWN REV=0x%04x (not written; use `rproc tfa dump/w`)\r\n",
                                 a, rev & 0xffff);
        }
    }
    bus.end();
}

void runTfaPower(bool up) {
    sm8845_usbcon_printf("\r\n[rproc] === TFA98xx@34/35 Power %s ===\r\n", up ? "UP (UNMUTE)" : "DOWN (MUTE)");
    BbI2c bus;
    if (!bus.begin()) { sm8845_usbcon_printf("[rproc] tfa power: bus not idle\r\n"); bus.end(); return; }
    static const uint8_t kAddrs[2] = { 0x34u, 0x35u };
    for (unsigned idx = 0; idx < 2u; ++idx) {
        uint8_t a = kAddrs[idx];
        int32_t rev = bus.read16(a, 0x03u);
        if (rev < 0) { sm8845_usbcon_printf("[rproc]   0x%02x: NO ANSWER\r\n", a); continue; }
        gTfaRev[idx] = static_cast<uint16_t>(rev);
        if (up) {
            bus.write16(a, 0x10u, 0xffffu);           // clear latched status
            bus.write16(a, 0x44u, 0xffffu);           // clear latched IRQs
            bus.update16(a, 0x01u, 0x0004u, 0x0004u); // MANSCONF=1
            if (rev == 0x9866) {
                bus.write16(a, 0x00u, 0xf268u);       // PWDN=0, AMPE=1 (Boot #60 verified)
                bus.update16(a, 0x58u, 0x0002u, 0x0000u); // H_MUTE=0
            } else {
                bus.update16(a, 0x00u, 0x0001u, 0x0000u); // PWDN=0
                IODelay(2000);
                bus.update16(a, 0x00u, 0x0048u, 0x0048u); // AMPE=1, AMPC=1
            }
            IODelay(4000);
        } else {
            if (rev == 0x9866) bus.update16(a, 0x58u, 0x0002u, 0x0002u); // H_MUTE=1
            bus.update16(a, 0x00u, 0x0008u, 0x0000u); // AMPE=0
            bus.update16(a, 0x01u, 0x0004u, 0x0000u); // MANSCONF=0
            bus.update16(a, 0x00u, 0x0001u, 0x0001u); // PWDN=1
        }
        int32_t r00 = bus.read16(a, 0x00u);
        int32_t r10 = bus.read16(a, 0x10u);
        int32_t r11 = bus.read16(a, 0x11u);
        int32_t r12 = bus.read16(a, 0x12u);
        sm8845_usbcon_printf("[rproc]   0x%02x (REV=0x%04x): CTL0=0x%04x STS10=0x%04x STS11=0x%04x STS12=0x%04x(st=%d)\r\n",
                             a, rev & 0xffff, r00 & 0xffff, r10 & 0xffff, r11 & 0xffff, r12 & 0xffff,
                             r12 >= 0 ? (r12 & 0xf) : -1);
    }
    bus.end();
}

void runTfaResetOp() {
    uint32_t lvl = __atomic_load_n(&gTfaArgVal, __ATOMIC_ACQUIRE) ? 1u : 0u;
    static const uint32_t kGpios[2] = { 129u, 164u };
    for (uint32_t gpio : kGpios) {
        Window w;
        if (w.open(kTlmmPhys + static_cast<uint64_t>(gpio) * 0x1000ULL, 0x1000)) {
            uint32_t cfg = mmioRd32(w.va, 0x00u);
            mmioWr32(w.va, 0x04u, lvl ? 2u : 0u);
            mmioWr32(w.va, 0x00u, (cfg & ~(0xfu << 2)) | (1u << 9)); // func=0 GPIO, oe=1
            sm8845_usbcon_printf("[rproc] tfa reset GPIO %u -> %u (CFG=0x%08x IO=0x%08x)\r\n",
                                 gpio, lvl, mmioRd32(w.va, 0x00u), mmioRd32(w.va, 0x04u));
            w.close();
        }
    }
}

// ---- Strictly Read-Only TZ/Hyp Log Pointer Check (`rproc tzlog`, live.dts tz-log@14680720) ----
// NOTE: Only reads the public IMEM pointer table @ 0x14680720. Do NOT dereference tz_diag
// (0x1469a000) or hyp_log_addr (0x80282000) directly from EL1 — both are XPU/Stage-2 protected!
void runTzLogReadOnly() {
    sm8845_usbcon_printf("\r\n[rproc] === Read-Only TZ/Hyp Log Pointer Check (0x14680720) ===\r\n");
    Window w;
    if (!w.open(kTzLogPhys & ~0xfffULL, 0x1000)) {
        sm8845_usbcon_printf("[rproc] tz-log map failed\r\n");
        return;
    }
    const uint64_t baseOff = kTzLogPhys & 0xfffULL;
    const uint32_t tzDiagAddr = mmioRd32(w.va, baseOff);
    const uint32_t hypAddr    = mmioRd32(w.va, baseOff + 0x410u);
    const uint32_t hypSize    = mmioRd32(w.va, baseOff + 0x414u);
    sm8845_usbcon_printf("[rproc] IMEM tz_diag=0x%08x hyp_log_addr=0x%08x hyp_log_size=0x%x (target buffers XPU-protected)\r\n",
                         tzDiagAddr, hypAddr, hypSize);
    w.close();
}

void rprocThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "opd2515-rproc");
    unsigned bootMode = 0;
    PE_parse_boot_argn("rproc", &bootMode, sizeof(bootMode));
    if (bootMode == 1) {
        IOSleep(2000);
        runSurveyReadOnly();
    } else if (bootMode >= 2) {
        IOSleep(1500);
        runSoccpAttach(false);
        if (bootMode >= 3) {
            // Wait for UFS firmware store readiness, then auto-bring-up ADSP + MI2S1 + dual TFA9866 speakers
            for (unsigned w = 0; w < 30u; ++w) {
                void *h = nullptr; uint64_t sz = 0;
                if (opd2515_fw_open("modem:adsp", &h, &sz) == 0 && h) {
                    opd2515_fw_close(h);
                    break;
                }
                IOSleep(1000);
            }
            runAdspBringup();
            waitUntil(4000, [] { return gGprUp; });
            if (gGprUp) {
                // Allow ADSP PRM / AudioReach services ~1.2s to finish binding after adsp_apps opens
                IOSleep(1200);
                if (runAudioStart()) {
                    runTfaInit();
                    runTfaPower(true);
                    opd2515_stage6_autostart_mic();
                }
            }
            opd2515_wifi_autostart();
        }
    }

    for (;;) {
        uint32_t cmd = kCmdNone;
        if (!dequeueCmd(&cmd)) cmd = kCmdNone;
        switch (cmd) {
        case kCmdSurvey:      runSurveyReadOnly(); break;
        case kCmdSoccp:       runSoccpAttach(false); break;
        case kCmdSoccpWake:   runSoccpAttach(true); break;
        case kCmdAdsp:        runAdspBringup(); break;
        case kCmdWpss:        runWpssBringup(); break;
        case kCmdWpssStop:    runWpssStop(); break;
        case kCmdQmpSend:     runQmpSendCmd(); break;
        case kCmdWpssRestart: runWpssRestart(); break;
        case kCmdWpssSocWake: runWpssSocWakeCmd(); break;
        case kCmdGpr:         runGprProbe(); break;
        case kCmdBatDump:     opd2515_battery_dump(); break;
        case kCmdBatScan:     opd2515_battery_scan(); break;
        case kCmdSmmu:        runSmmuSurveyReadOnly(); break;
        case kCmdTfa:         runTfaSurveyReadOnly(); break;
        case kCmdTfaScan:     runTfaScanReadOnly(); break;
        case kCmdTfaId:       runTfaIdReadOnly(); break;
        case kCmdTfaDump:     runTfaDumpReadOnly(); break;
        case kCmdTfaRead:     runTfaSingleOp(false); break;
        case kCmdTfaWrite:    runTfaSingleOp(true); break;
        case kCmdTfaInit:     runTfaInit(); break;
        case kCmdTfaUp:       runTfaPower(true); break;
        case kCmdTfaDown:     runTfaPower(false); break;
        case kCmdTfaRst:      runTfaResetOp(); break;
        case kCmdAudioProbe:  runAudioGraphProbe(); break;
        case kCmdAudioStart:  (void)runAudioStart(); break;
        case kCmdAudioStop:   runAudioStop(); break;
        case kCmdAudioStatus: runAudioStatus(); break;
        case kCmdSpeakerUp:
            if (!gEdges[OPD_EDGE_ADSP].glinkStarted) runAdspBringup();
            waitUntil(4000, [] { return gGprUp; });
            if (gGprUp && runAudioStart()) {
                runTfaInit();
                runTfaPower(true);
            }
            break;
        case kCmdAudioBeep: {
            uint32_t ms = __atomic_load_n(&gAudArgMs, __ATOMIC_ACQUIRE);
            if (ms < 100u) ms = 100u;
            if (ms > 5000u) ms = 5000u;
            if (!__atomic_load_n(&gAud.running, __ATOMIC_ACQUIRE)) {
                if (!runAudioStart()) break;
            }
            uint32_t fr = ms * 48u;
            gAud.beepTotalFrames = fr;
            gAud.beepPhase = 0;
            __atomic_store_n(&gAud.beepFramesLeft, fr, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("[rproc] audio beep: injecting 440Hz -24dBFS tone for %u ms (%u frames)\r\n", ms, fr);
            audioPumpTick();
            break;
        }
        case kCmdTzLog:       runTzLogReadOnly(); break;
        case kCmdDpAudioStatus: runDpAudioStatus(); break;
        case kCmdDpAudioStop:   dpAudioCloseGraphs("cmd-stop"); break;
        case kCmdDpAudioBeep:   runDpAudioBeepCmd(); break;
        default: break;
        }

        if (__atomic_load_n(&gAud.running, __ATOMIC_ACQUIRE)) {
            audioPumpTick();
        }
        dpAudioTick();

        bool hasQueuedCmd = false;
        if (gCmdLock) {
            IOSimpleLockLock(gCmdLock);
            hasQueuedCmd = (gCmdCount > 0u);
            IOSimpleLockUnlock(gCmdLock);
        }
        bool pending = false;
        for (unsigned i = 0; i < gClientCount; ++i) pending |= (gClients[i].count != 0);
        const bool dpFast = (__atomic_load_n(&gDpAud.state, __ATOMIC_ACQUIRE) == 2u) ||
                            (__atomic_load_n(&gDpAud.allowed, __ATOMIC_ACQUIRE) && opd2515_audio_dp_is_running());
        uint32_t waitMs = hasQueuedCmd ? 0u
                        : ((__atomic_load_n(&gAud.running, __ATOMIC_ACQUIRE) || dpFast) ? 5u
                        : (pending ? 200u : 5000u));
        uint32_t bits = waitEvents(waitMs);
        if (pending) bits |= kEvSend;
        if (bits) serviceEvents(bits);
        if (__atomic_load_n(&gAud.running, __ATOMIC_ACQUIRE)) {
            audioPumpTick();
        }
        dpAudioTick();
    }
}

static bool parseHexTok(const char **pp, uint32_t *out) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint32_t v = 0;
    bool any = false;
    while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
        uint32_t d = (*p <= '9') ? static_cast<uint32_t>(*p - '0')
                   : ((*p <= 'F') ? static_cast<uint32_t>(*p - 'A' + 10) : static_cast<uint32_t>(*p - 'a' + 10));
        v = (v << 4) | d;
        p++; any = true;
    }
    *pp = p;
    if (any) *out = v;
    return any;
}

static bool parseDecTok(const char **pp, uint32_t *out) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    uint32_t v = 0;
    bool any = false;
    while (*p >= '0' && *p <= '9') {
        v = v * 10u + static_cast<uint32_t>(*p - '0');
        p++; any = true;
    }
    *pp = p;
    if (any) *out = v;
    return any;
}

int cmdRproc(const char *line) {
    if (!line || strncmp(line, "rproc", 5) != 0 || (line[5] != '\0' && line[5] != ' ' && line[5] != '\t')) {
        return 0;
    }
    const char *arg = line + 5;
    while (*arg == ' ' || *arg == '\t') arg++;
    uint32_t cmd = kCmdSurvey;
    if (!arg[0] || strcmp(arg, "survey") == 0) {
        cmd = kCmdSurvey;
    } else if (strcmp(arg, "soccp") == 0) {
        cmd = kCmdSoccp;
    } else if (strcmp(arg, "soccp wake") == 0) {
        cmd = kCmdSoccpWake;
    } else if (strcmp(arg, "adsp") == 0) {
        cmd = kCmdAdsp;
    } else if (strcmp(arg, "wpss") == 0) {
        cmd = kCmdWpss;
    } else if (strcmp(arg, "wpss stop") == 0) {
        cmd = kCmdWpssStop;
    } else if (strcmp(arg, "wpss restart") == 0) {
        cmd = kCmdWpssRestart;
    } else if (strcmp(arg, "gpr") == 0) {
        cmd = kCmdGpr;
    } else if (strcmp(arg, "smmu") == 0) {
        cmd = kCmdSmmu;
    } else if (strcmp(arg, "speaker") == 0) {
        cmd = kCmdSpeakerUp;
    } else if (strcmp(arg, "audio") == 0 || strcmp(arg, "audio status") == 0) {
        cmd = kCmdAudioStatus;
    } else if (strcmp(arg, "audio probe") == 0) {
        cmd = kCmdAudioProbe;
    } else if (strcmp(arg, "audio start") == 0) {
        cmd = kCmdAudioStart;
    } else if (strcmp(arg, "audio stop") == 0) {
        cmd = kCmdAudioStop;
    } else if (strcmp(arg, "audio beep") == 0 || strncmp(arg, "audio beep ", 11) == 0) {
        uint32_t ms = 1500u;
        if (arg[10] == ' ') {
            const char *p = arg + 11;
            (void)parseDecTok(&p, &ms);
        }
        __atomic_store_n(&gAudArgMs, ms, __ATOMIC_RELEASE);
        cmd = kCmdAudioBeep;
    } else if (strncmp(arg, "audio sd ", 9) == 0) {
        uint32_t sd = 1u;
        const char *p = arg + 9;
        if (parseDecTok(&p, &sd) && sd >= 1u && sd <= 3u) {
            __atomic_store_n(&gAudSdLine, sd, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[rproc] audio sdLine=%u (1=SD0, 2=SD1, 3=SD0|SD1)\r\n", sd);
        }
        return 1;
    } else if (strncmp(arg, "audio func ", 11) == 0) {
        uint32_t fn = 1u;
        const char *p = arg + 11;
        if (parseDecTok(&p, &fn) && fn >= 1u && fn <= 6u) {
            __atomic_store_n(&gAudI2sFunc, fn, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[rproc] audio i2s1 func=%u\r\n", fn);
        }
        return 1;
    } else if (strcmp(arg, "bat") == 0) {
        cmd = kCmdBatDump;
    } else if (strcmp(arg, "bat scan") == 0) {
        cmd = kCmdBatScan;
    } else if (strcmp(arg, "tfa") == 0) {
        cmd = kCmdTfa;
    } else if (strcmp(arg, "tfa scan") == 0) {
        cmd = kCmdTfaScan;
    } else if (strcmp(arg, "tfa id") == 0) {
        cmd = kCmdTfaId;
    } else if (strncmp(arg, "tfa dump ", 9) == 0) {
        const char *p = arg + 9;
        uint32_t a = 0x34u;
        if (parseHexTok(&p, &a)) __atomic_store_n(&gTfaArgAddr, a, __ATOMIC_RELEASE);
        cmd = kCmdTfaDump;
    } else if (strcmp(arg, "tfa init") == 0) {
        cmd = kCmdTfaInit;
    } else if (strcmp(arg, "tfa up") == 0) {
        cmd = kCmdTfaUp;
    } else if (strcmp(arg, "tfa down") == 0) {
        cmd = kCmdTfaDown;
    } else if (strncmp(arg, "tfa r ", 6) == 0) {
        const char *p = arg + 6;
        uint32_t a = 0, r = 0;
        if (!parseHexTok(&p, &a) || !parseHexTok(&p, &r)) {
            sm8845_usbcon_printf("\r\n[rproc] usage: rproc tfa r <addr_hex> <reg_hex>\r\n");
            return 1;
        }
        __atomic_store_n(&gTfaArgAddr, a, __ATOMIC_RELEASE);
        __atomic_store_n(&gTfaArgReg, r, __ATOMIC_RELEASE);
        cmd = kCmdTfaRead;
    } else if (strncmp(arg, "tfa w ", 6) == 0) {
        const char *p = arg + 6;
        uint32_t a = 0, r = 0, v = 0;
        if (!parseHexTok(&p, &a) || !parseHexTok(&p, &r) || !parseHexTok(&p, &v)) {
            sm8845_usbcon_printf("\r\n[rproc] usage: rproc tfa w <addr_hex> <reg_hex> <val16_hex>\r\n");
            return 1;
        }
        __atomic_store_n(&gTfaArgAddr, a, __ATOMIC_RELEASE);
        __atomic_store_n(&gTfaArgReg, r, __ATOMIC_RELEASE);
        __atomic_store_n(&gTfaArgVal, v, __ATOMIC_RELEASE);
        cmd = kCmdTfaWrite;
    } else if (strncmp(arg, "tfa rst ", 8) == 0) {
        __atomic_store_n(&gTfaArgVal, (arg[8] == '1') ? 1u : 0u, __ATOMIC_RELEASE);
        cmd = kCmdTfaRst;
    } else if (strcmp(arg, "dpaudio") == 0 || strcmp(arg, "dpaudio status") == 0) {
        cmd = kCmdDpAudioStatus;
    } else if (strcmp(arg, "dpaudio stop") == 0) {
        cmd = kCmdDpAudioStop;
    } else if (strcmp(arg, "dpaudio beep") == 0 || strncmp(arg, "dpaudio beep ", 13) == 0) {
        uint32_t ms = 1500u;
        if (arg[12] == ' ') {
            const char *p = arg + 13;
            (void)parseDecTok(&p, &ms);
        }
        __atomic_store_n(&gDpAudArgMs, ms, __ATOMIC_RELEASE);
        cmd = kCmdDpAudioBeep;
    } else if (strcmp(arg, "tzlog") == 0) {
        cmd = kCmdTzLog;
    } else {
        sm8845_usbcon_printf(
            "\r\n[rproc] usage: rproc [survey|soccp|adsp|wpss|gpr|smmu|bat|tzlog]\r\n"
            "  audio [status|probe|start|stop|beep [ms]|sd <1..3>|func <1..6>]\r\n"
            "  tfa   [scan|id|dump <addr>|init|up|down|r <a> <r>|w <a> <r> <v>|rst <0|1>]\r\n");
        return 1;
    }
    if (enqueueCmd(cmd)) wakeWorker(kEvCmd);
    return 1;
}

} // namespace

extern "C" OpdGlinkHandle *opd2515_glink_register(OpdGlinkEdgeId edge, const char *name,
                                                  uint32_t intent_size, uint32_t intent_count,
                                                  int initiator, const OpdGlinkClient *client, void *context) {
    if (!gClientLock || !name || !client || !intent_size || !intent_count ||
        intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS ||
        (edge != OPD_EDGE_SOCCP && edge != OPD_EDGE_ADSP && edge != OPD_EDGE_WPSS)) {
        return nullptr;
    }
    uint8_t *storage = static_cast<uint8_t *>(IOMallocData(static_cast<vm_size_t>(intent_size) * intent_count));
    Msg *queue = static_cast<Msg *>(IOMallocData(sizeof(Msg) * kQueueDepth));
    IOLockLock(gClientLock);
    OpdGlinkHandle *h = (gClientCount < kMaxClients && storage && queue) ? &gClients[gClientCount] : nullptr;
    if (h) {
        bzero(h, sizeof(*h));
        h->edge = edge;
        strlcpy(h->name, name, sizeof(h->name));
        h->intent_size = intent_size;
        h->intent_count = intent_count;
        h->initiator = initiator;
        h->client = *client;
        h->context = context;
        h->storage = storage;
        h->queue = queue;
        __atomic_store_n(&gClientCount, gClientCount + 1u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gClientLock);
    if (!h) {
        if (storage) IOFreeData(storage, static_cast<vm_size_t>(intent_size) * intent_count);
        if (queue) IOFreeData(queue, sizeof(Msg) * kQueueDepth);
        return nullptr;
    }
    wakeWorker(kEvSend);
    return h;
}

extern "C" int opd2515_glink_send(OpdGlinkHandle *h, const void *data, uint32_t length) {
    if (!h || !data || !length) return -2;
    if (length > OPD2515_GLINK_MAX_MSG) return -1;
    IOLockLock(gClientLock);
    if (h->count == kQueueDepth) {
        IOLockUnlock(gClientLock);
        return -1;
    }
    Msg &m = h->queue[(h->head + h->count) % kQueueDepth];
    memcpy(m.data, data, length);
    m.length = length;
    h->count++;
    IOLockUnlock(gClientLock);
    wakeWorker(kEvSend);
    return 0;
}

extern "C" int opd2515_cmddb_lookup(const char *name, uint32_t *out_addr) {
    if (!name || !out_addr) return -22;
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return -12;
    int rc = -5;
    if (readCmdDbCopy(db)) {
        QcomRpmhResource r = {};
        rc = qcom_cmd_db_find(db, kCmdDbSize, name, &r);
        if (rc == QcomRpmhOk) *out_addr = r.address;
    }
    IOFreeData(db, kCmdDbSize);
    return rc;
}

static int rpmhDirectTcs1Locked(const uint32_t *addrs, const uint32_t *vals, unsigned count, const char *tag) {
    if (!ensureMapped() || !count || count > 4u) return -22;
    constexpr unsigned kTcs = 1u;
    const uint32_t bit = 1u << kTcs;
    __atomic_fetch_and(&gRscDone, ~bit, __ATOMIC_ACQ_REL);
    mmioWr32(gRscW.va, kRscTcsOff + 0u, mmioRd32(gRscW.va, kRscTcsOff + 0u) | bit);
    QcomRpmhWrite writes[24];
    const unsigned n = qcom_rpmh_active_request(&gRscLayout, kTcs, addrs, vals, count, writes, 24);
    if (!n) return -22;
    for (unsigned i = 0; i < n; ++i) mmioWr32(gRscW.va, kRscTcsOff + writes[i].offset, writes[i].value);
    bool done = false;
    for (unsigned i = 0; i < 100u; ++i) {
        if ((__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & bit) ||
            (mmioRd32(gRscW.va, kRscTcsOff + gRscLayout.irq_status) & bit)) {
            done = true;
            break;
        }
        IOSleep(1);
    }
    const unsigned m = qcom_rpmh_finish(&gRscLayout, kTcs, writes, 24);
    for (unsigned i = 0; i < m; ++i) mmioWr32(gRscW.va, kRscTcsOff + writes[i].offset, writes[i].value);
    __atomic_fetch_and(&gRscDone, ~bit, __ATOMIC_ACQ_REL);
    if (!done) __atomic_fetch_add(&gRpmhDone0Cnt, 1u, __ATOMIC_RELAXED);
    sm8845_usbcon_printf("[rproc] RPMh %s (n=%u) done=%u\r\n", tag, count, done ? 1u : 0u);
    return done ? 0 : -60;
}

static int rpmhDirectTcs1(const uint32_t *addrs, const uint32_t *vals, unsigned count, const char *tag) {
    if (!gRpmhLock || !count || count > 4u) return -22;
    IOLockLock(gRpmhLock);
    int rc = rpmhDirectTcs1Locked(addrs, vals, count, tag);
    IOLockUnlock(gRpmhLock);
    return rc;
}

extern "C" uint32_t opd2515_rpmh_get_done0_count(void) {
    return __atomic_load_n(&gRpmhDone0Cnt, __ATOMIC_RELAXED);
}

static OpdVrmAggregator gVrmAgg = {};

extern "C" int opd2515_rpmh_vrm_vote_client(const char *name, uint32_t client_id, uint32_t mv, uint32_t mode, int enable) {
    uint32_t base = 0;
    if (opd2515_cmddb_lookup(name, &base) != 0 || !base) return -2;
    if (!gRpmhLock) return -22;
    if (client_id >= OPD_VRM_AGG_MAX_CLIENTS) client_id = OPD_VRM_CLIENT_MISC;

    IOLockLock(gRpmhLock);
    OpdVrmRailSlot *slot = opd_vrm_agg_find_or_add(&gVrmAgg, base);
    OpdVrmClientVote prev = {};
    uint32_t effMv = mv, effMode = mode;
    uint8_t effEn = enable ? 1u : 0u;
    bool needHw = true;
    if (slot) {
        needHw = opd_vrm_agg_stage(slot, client_id, mv, mode, enable, &prev, &effMv, &effMode, &effEn);
    }
    if (!needHw) {
        IOLockUnlock(gRpmhLock);
        return 0;
    }

    uint32_t addrs[3], vals[3];
    unsigned cnt = 0;
    if (effMv > 0u)   { addrs[cnt] = base + 0x0u; vals[cnt] = effMv; cnt++; }
    if (effMode > 0u) { addrs[cnt] = base + 0x8u; vals[cnt] = effMode; cnt++; }
    addrs[cnt] = base + 0x4u; vals[cnt] = effEn ? 1u : 0u; cnt++;
    char tag[48];
    snprintf(tag, sizeof(tag), "VRM %s@0x%x %umV m=%u en=%u", name, base, effMv, effMode, effEn);
    int rc = rpmhDirectTcs1Locked(addrs, vals, cnt, tag);
    if (slot) {
        if (rc == 0) opd_vrm_agg_commit(slot, effMv, effMode, effEn);
        else         opd_vrm_agg_rollback(slot, client_id, &prev);
    }
    IOLockUnlock(gRpmhLock);
    return rc;
}

extern "C" int opd2515_rpmh_vrm_vote(const char *name, uint32_t mv, uint32_t mode, int enable) {
    return opd2515_rpmh_vrm_vote_client(name, OPD_VRM_CLIENT_MISC, mv, mode, enable);
}

struct RpmhClkVoteSlot {
    uint32_t base;
    uint32_t mask;
};
static RpmhClkVoteSlot gClkVotes[8];
static uint32_t gClkVoteCount = 0;

extern "C" int opd2515_rpmh_clk_vote_client(const char *name, uint32_t client_bit, int enable) {
    uint32_t base = 0;
    if (opd2515_cmddb_lookup(name, &base) != 0 || !base) return -2;
    if (!gRpmhLock) return -22;
    if (!client_bit) client_bit = OPD_CLK_CLIENT_MISC;

    IOLockLock(gRpmhLock);
    uint32_t prevMask = 0, newMask = 0;
    RpmhClkVoteSlot *slot = nullptr;
    for (uint32_t i = 0; i < gClkVoteCount; ++i) {
        if (gClkVotes[i].base == base) { slot = &gClkVotes[i]; break; }
    }
    if (!slot && gClkVoteCount < 8u) {
        slot = &gClkVotes[gClkVoteCount++];
        slot->base = base;
        slot->mask = 0u;
    }
    if (slot) {
        prevMask = slot->mask;
        if (enable) slot->mask |= client_bit;
        else        slot->mask &= ~client_bit;
        newMask = slot->mask;
    } else {
        newMask = enable ? client_bit : 0u;
    }

    if (!enable && newMask != 0u) {
        IOLockUnlock(gRpmhLock);
        sm8845_usbcon_printf("[rproc] RPMh CLK %s@0x%x en=0 skipped (active clients=0x%x)\r\n",
                             name, base, newMask);
        return 0;
    }
    if (enable && prevMask != 0u) {
        IOLockUnlock(gRpmhLock);
        return 0;
    }

    uint32_t addr = base + 0x4u, val = newMask ? 1u : 0u;
    char tag[48];
    snprintf(tag, sizeof(tag), "CLK %s@0x%x en=%u m=0x%x", name, base, val, newMask);
    int rc = rpmhDirectTcs1Locked(&addr, &val, 1u, tag);
    if (rc != 0 && slot) {
        slot->mask = (slot->mask & ~client_bit) | (prevMask & client_bit);
    }
    IOLockUnlock(gRpmhLock);
    return rc;
}

extern "C" int opd2515_rpmh_clk_vote(const char *name, int enable) {
    return opd2515_rpmh_clk_vote_client(name, OPD_CLK_CLIENT_MISC, enable);
}

struct RpmhBcmCacheEntry {
    char     name[8];
    uint32_t addr;
    uint32_t unit;
    uint32_t width;
};
static constexpr uint32_t kBcmCacheCap = 12u;
static RpmhBcmCacheEntry gBcmCache[kBcmCacheCap] = {};
static uint32_t gBcmCacheCount = 0u;

extern "C" int opd2515_rpmh_bcm_info(const char *name, uint32_t *out_addr, uint32_t *out_unit, uint32_t *out_width) {
    if (!name) return -22;
    if (gRpmhLock) IOLockLock(gRpmhLock);
    for (uint32_t i = 0; i < gBcmCacheCount; ++i) {
        if (strncmp(gBcmCache[i].name, name, 8u) == 0) {
            if (out_addr)  *out_addr  = gBcmCache[i].addr;
            if (out_unit)  *out_unit  = gBcmCache[i].unit;
            if (out_width) *out_width = gBcmCache[i].width;
            if (gRpmhLock) IOLockUnlock(gRpmhLock);
            return 0;
        }
    }
    if (gRpmhLock) IOLockUnlock(gRpmhLock);
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return -12;
    int rc = -5;
    if (readCmdDbCopy(db)) {
        QcomRpmhResource r = {};
        rc = qcom_cmd_db_find(db, kCmdDbSize, name, &r);
        if (rc == QcomRpmhOk && r.address != 0u) {
            const uint32_t unit  = static_cast<uint32_t>(r.levels[0]) | (static_cast<uint32_t>(r.levels[1]) << 16);
            const uint32_t width = static_cast<uint32_t>(r.levels[2]);
            if (gRpmhLock) IOLockLock(gRpmhLock);
            bool dup = false;
            for (uint32_t i = 0; i < gBcmCacheCount; ++i) {
                if (strncmp(gBcmCache[i].name, name, 8u) == 0) { dup = true; break; }
            }
            if (!dup && gBcmCacheCount < kBcmCacheCap) {
                RpmhBcmCacheEntry &e = gBcmCache[gBcmCacheCount];
                memset(e.name, 0, sizeof(e.name));
                strlcpy(e.name, name, sizeof(e.name));
                e.addr  = r.address;
                e.unit  = unit;
                e.width = width;
                gBcmCacheCount++;
            }
            if (gRpmhLock) IOLockUnlock(gRpmhLock);
            if (out_addr)  *out_addr  = r.address;
            if (out_unit)  *out_unit  = unit;
            if (out_width) *out_width = width;
        }
    }
    IOFreeData(db, kCmdDbSize);
    return rc;
}

extern "C" int opd2515_rpmh_bcm_vote(const char *name, uint32_t cmd, int quiet) {
    uint32_t addr = 0u;
    if (opd2515_rpmh_bcm_info(name, &addr, nullptr, nullptr) != 0 || !addr) return -2;
    if (!gRpmhLock || !ensureMapped()) return -22;
    IOLockLock(gRpmhLock);
    constexpr unsigned kTcs = 1u;
    const uint32_t bit = 1u << kTcs;
    __atomic_fetch_and(&gRscDone, ~bit, __ATOMIC_ACQ_REL);
    mmioWr32(gRscW.va, kRscTcsOff + 0u, mmioRd32(gRscW.va, kRscTcsOff + 0u) | bit);
    QcomRpmhWrite writes[24];
    const unsigned n = qcom_rpmh_active_request(&gRscLayout, kTcs, &addr, &cmd, 1u, writes, 24);
    if (!n) { IOLockUnlock(gRpmhLock); return -22; }
    for (unsigned i = 0; i < n; ++i) mmioWr32(gRscW.va, kRscTcsOff + writes[i].offset, writes[i].value);
    bool done = false;
    for (unsigned i = 0; i < 100u; ++i) {
        if ((__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & bit) ||
            (mmioRd32(gRscW.va, kRscTcsOff + gRscLayout.irq_status) & bit)) {
            done = true;
            break;
        }
        IODelay(200);
    }
    const unsigned m = qcom_rpmh_finish(&gRscLayout, kTcs, writes, 24);
    for (unsigned i = 0; i < m; ++i) mmioWr32(gRscW.va, kRscTcsOff + writes[i].offset, writes[i].value);
    __atomic_fetch_and(&gRscDone, ~bit, __ATOMIC_ACQ_REL);
    IOLockUnlock(gRpmhLock);
    if (!quiet) {
        sm8845_usbcon_printf("[rproc] RPMh BCM %s@0x%x cmd=0x%08x done=%u\r\n", name, addr, cmd, done ? 1u : 0u);
    }
    return done ? 0 : -60;
}

extern "C" int opd2515_rpmh_arc_vote(const char *name, uint32_t corner_hlvl, uint32_t *out_addr, uint32_t *out_idx) {
    if (!name || !gRpmhLock || !ensureMapped()) return -22;
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    if (!db) return -12;
    uint32_t addr = 0u, idx = 0u;
    int rc = -5;
    if (readCmdDbCopy(db)) {
        QcomRpmhResource r = {};
        if (qcom_cmd_db_find(db, kCmdDbSize, name, &r) == QcomRpmhOk && r.address != 0u) {
            if (qcom_rpmh_level_index(&r, corner_hlvl, &idx) == QcomRpmhOk) {
                addr = r.address;
                rc = 0;
            }
        }
    }
    IOFreeData(db, kCmdDbSize);
    if (rc != 0 || !addr) return -2;
    if (out_addr) *out_addr = addr;
    if (out_idx)  *out_idx  = idx;

    IOLockLock(gRpmhLock);
    constexpr unsigned kTcs = 1u;
    const uint32_t bit = 1u << kTcs;
    __atomic_fetch_and(&gRscDone, ~bit, __ATOMIC_ACQ_REL);
    mmioWr32(gRscW.va, kRscTcsOff + 0u, mmioRd32(gRscW.va, kRscTcsOff + 0u) | bit);
    QcomRpmhWrite writes[24];
    const unsigned n = qcom_rpmh_active_request(&gRscLayout, kTcs, &addr, &idx, 1u, writes, 24);
    if (!n) { IOLockUnlock(gRpmhLock); return -22; }
    for (unsigned i = 0; i < n; ++i) mmioWr32(gRscW.va, kRscTcsOff + writes[i].offset, writes[i].value);
    bool done = false;
    for (unsigned i = 0; i < 100u; ++i) {
        if ((__atomic_load_n(&gRscDone, __ATOMIC_ACQUIRE) & bit) ||
            (mmioRd32(gRscW.va, kRscTcsOff + gRscLayout.irq_status) & bit)) {
            done = true;
            break;
        }
        IODelay(200);
    }
    const unsigned m = qcom_rpmh_finish(&gRscLayout, kTcs, writes, 24);
    for (unsigned i = 0; i < m; ++i) mmioWr32(gRscW.va, kRscTcsOff + writes[i].offset, writes[i].value);
    __atomic_fetch_and(&gRscDone, ~bit, __ATOMIC_ACQ_REL);
    IOLockUnlock(gRpmhLock);
    return done ? 0 : -60;
}

extern "C" int opd2515_wpss_get_wlfw(uint32_t *node, uint32_t *port, uint32_t *inst) {
    uint32_t n = __atomic_load_n(&gWpssWlfwNode, __ATOMIC_ACQUIRE);
    uint32_t p = __atomic_load_n(&gWpssWlfwPort, __ATOMIC_ACQUIRE);
    uint32_t i = __atomic_load_n(&gWpssWlfwInst, __ATOMIC_ACQUIRE);
    if (node) *node = n;
    if (port) *port = p;
    if (inst) *inst = i;
    return (n && p) ? 0 : -2;
}

extern "C" void opd2515_wpss_qrtr_set_cb(void (*cb)(uint32_t, uint32_t, const uint8_t *, uint32_t)) {
    __atomic_store_n(&gWpssQrtrDataCb, cb, __ATOMIC_RELEASE);
}

extern "C" int opd2515_wpss_qrtr_send(uint32_t dst_node, uint32_t dst_port, uint32_t src_port,
                                      const void *payload, uint32_t len) {
    if (!gWpssIpcrtrChan || !gWpssIpcrtrUp || !payload || len == 0) return -22;
    uint32_t aligned = (len + 3u) & ~3u;
    uint32_t total = 32u + aligned;
    if (total > OPD2515_WPSS_QRTR_MAX_MSG) return -22;
    uint32_t hdr[8] = { 1u, 1u, 1u, src_port, 0u, len, dst_node, dst_port };
    if (total <= OPD2515_GLINK_MAX_MSG) {
        uint8_t buf[OPD2515_GLINK_MAX_MSG];
        bzero(buf, total);
        memcpy(buf, hdr, 32u);
        memcpy(buf + 32u, payload, len);
        return opd2515_glink_send(gWpssIpcrtrChan, buf, total);
    }
    for (unsigned tries = 0; tries < 200u; ++tries) {
        IOLockLock(gClientLock);
        if (!gWpssBigTxBuf) {
            gWpssBigTxBuf = static_cast<uint8_t *>(IOMallocData(OPD2515_WPSS_QRTR_MAX_MSG));
        }
        if (!gWpssBigTxBuf) {
            IOLockUnlock(gClientLock);
            return -12;
        }
        if (gWpssBigTxLen == 0u) {
            bzero(gWpssBigTxBuf, total);
            memcpy(gWpssBigTxBuf, hdr, 32u);
            memcpy(gWpssBigTxBuf + 32u, payload, len);
            gWpssBigTxLen = total;
            IOLockUnlock(gClientLock);
            wakeWorker(kEvSend);
            return 0;
        }
        IOLockUnlock(gClientLock);
        IOSleep(5);
    }
    return -35;
}

extern "C" int opd2515_wpss_trigger_boot(void) {
    if (!gWpssIpcrtrUp || __atomic_load_n(&gWpssWlfwPort, __ATOMIC_ACQUIRE) == 0u) {
        if (!enqueueCmd(kCmdWpss)) return -35;
        wakeWorker(kEvCmd);
        for (unsigned i = 0; i < 100u; ++i) {
            if (gWpssIpcrtrUp && __atomic_load_n(&gWpssWlfwPort, __ATOMIC_ACQUIRE) != 0u) return 0;
            IOSleep(100);
        }
        return gWpssIpcrtrUp ? 0 : -60;
    }
    return 0;
}

extern "C" int opd2515_wpss_trigger_stop(void) {
    if (!enqueueCmd(kCmdWpssStop)) return -35;
    wakeWorker(kEvCmd);
    for (unsigned i = 0; i < 30u; ++i) {
        if (!gEdges[OPD_EDGE_WPSS].glinkStarted) return 0;
        IOSleep(100);
    }
    return 0;
}

extern "C" int opd2515_wpss_restart(void) {
    uint32_t seq0 = __atomic_load_n(&gWpssRestartDoneSeq, __ATOMIC_ACQUIRE);
    if (!enqueueCmd(kCmdWpssRestart)) return -35;
    wakeWorker(kEvCmd);
    for (unsigned i = 0; i < 120u; ++i) {
        if (__atomic_load_n(&gWpssRestartDoneSeq, __ATOMIC_ACQUIRE) != seq0 &&
            gWpssIpcrtrUp && __atomic_load_n(&gWpssWlfwPort, __ATOMIC_ACQUIRE) != 0u) {
            return 0;
        }
        IOSleep(100);
    }
    return (gWpssIpcrtrUp && __atomic_load_n(&gWpssWlfwPort, __ATOMIC_ACQUIRE) != 0u) ? 0 : -60;
}

extern "C" void opd2515_wpss_dump_crash_reason(void) {
    if (!gSmemW.va) {
        sm8845_usbcon_printf("[rproc] wpss smem not initialized\r\n");
        return;
    }
    const EdgeState &wpss = gEdges[OPD_EDGE_WPSS];
    dumpCrashReason("wpss(626/edge)", kWpssCrashItem, wpss.partValid ? &wpss.part : nullptr);
    dumpCrashReason("wpss(626/global)", kWpssCrashItem, nullptr);
    dumpCrashReason("wpss(422/edge)", 422u, wpss.partValid ? &wpss.part : nullptr);
    if (wpss.partValid) {
        dumpSmemPartitionScan("wpss", wpss.part);
        dumpSmemTextItem("wpss", 611u, &wpss.part);
    }
}

extern "C" int opd2515_wpss_is_fatal(void) {
    return (gEdges[OPD_EDGE_WPSS].slaveBits & kSmp2pFatal) ? 1 : 0;
}

extern "C" int opd2515_wpss_smp2p_soc_wake(int wake) {
    if (gCmdApiLock) IOLockLock(gCmdApiLock);
    uint32_t seq0 = __atomic_load_n(&gWpssSocWakeDoneSeq, __ATOMIC_ACQUIRE);
    __atomic_store_n(&gWpssSocWakeArg, wake ? 1u : 0u, __ATOMIC_RELEASE);
    int rc = -60;
    if (enqueueCmd(kCmdWpssSocWake)) {
        wakeWorker(kEvCmd);
        for (unsigned i = 0; i < 100u; ++i) {
            if (__atomic_load_n(&gWpssSocWakeDoneSeq, __ATOMIC_ACQUIRE) != seq0) {
                rc = __atomic_load_n(&gWpssSocWakeRc, __ATOMIC_ACQUIRE);
                break;
            }
            IOSleep(10);
        }
    } else {
        rc = -35;
    }
    if (gCmdApiLock) IOLockUnlock(gCmdApiLock);
    return rc;
}

extern "C" void opd2515_wpss_smp2p_dump(void) {
    const EdgeState &e = gEdges[OPD_EDGE_WPSS];
    sm8845_usbcon_printf("[rproc] WPSS SMP2P: slave=0x%x neg=%u out=%p(v=0x%x f=0x%x) in=%p(v=0x%x f=0x%x) entries(stop=%d wlan=%d wake=%d epps=%d)\r\n",
                         e.slaveBits, e.p2p.negotiated,
                         e.p2p.out, e.p2p.out ? e.p2p.out[1] : 0u, e.p2p.out ? e.p2p.out[4] : 0u,
                         e.p2p.in,  e.p2p.in  ? e.p2p.in[1]  : 0u, e.p2p.in  ? e.p2p.in[4]  : 0u,
                         e.stopEntry, gWpssWlanEntry, gWpssSocWakeEntry, gWpssEpPsEntry);
    if (e.p2p.out) {
        uint32_t nOut = e.p2p.out[3] >> 16;
        for (uint32_t i = 0; i < nOut && i < QCOM_SMP2P_MAX_ENTRIES; ++i) {
            char nm[17] = {};
            for (unsigned w = 0; w < 4u; ++w) {
                uint32_t v = e.p2p.out[5u + 5u * i + w];
                nm[w * 4u + 0u] = static_cast<char>(v & 0xffu);
                nm[w * 4u + 1u] = static_cast<char>((v >> 8) & 0xffu);
                nm[w * 4u + 2u] = static_cast<char>((v >> 16) & 0xffu);
                nm[w * 4u + 3u] = static_cast<char>((v >> 24) & 0xffu);
            }
            sm8845_usbcon_printf("[rproc]   OUT[%u] '%s' = 0x%08x\r\n", i, nm, e.p2p.out[5u + 5u * i + 4u]);
        }
    }
    if (e.p2p.in) {
        uint32_t nIn = e.p2p.in[3] >> 16;
        for (uint32_t i = 0; i < nIn && i < QCOM_SMP2P_MAX_ENTRIES; ++i) {
            char nm[17] = {};
            for (unsigned w = 0; w < 4u; ++w) {
                uint32_t v = e.p2p.in[5u + 5u * i + w];
                nm[w * 4u + 0u] = static_cast<char>(v & 0xffu);
                nm[w * 4u + 1u] = static_cast<char>((v >> 8) & 0xffu);
                nm[w * 4u + 2u] = static_cast<char>((v >> 16) & 0xffu);
                nm[w * 4u + 3u] = static_cast<char>((v >> 24) & 0xffu);
            }
            sm8845_usbcon_printf("[rproc]   IN [%u] '%s' = 0x%08x\r\n", i, nm, e.p2p.in[5u + 5u * i + 4u]);
        }
    }
}

extern "C" int opd2515_qmp_send(const char *msg) {
    if (!msg || !msg[0]) return -22;
    if (gCmdApiLock) IOLockLock(gCmdApiLock);
    size_t len = strlen(msg);
    if (len >= sizeof(gQmpArgMsg)) len = sizeof(gQmpArgMsg) - 1u;
    memcpy(gQmpArgMsg, msg, len);
    gQmpArgMsg[len] = '\0';
    uint32_t seq0 = __atomic_load_n(&gQmpDoneSeq, __ATOMIC_ACQUIRE);
    int rc = -60;
    if (enqueueCmd(kCmdQmpSend)) {
        wakeWorker(kEvCmd);
        for (unsigned i = 0; i < 150u; ++i) {
            if (__atomic_load_n(&gQmpDoneSeq, __ATOMIC_ACQUIRE) != seq0) {
                rc = __atomic_load_n(&gQmpArgRc, __ATOMIC_ACQUIRE);
                break;
            }
            IOSleep(10);
        }
    } else {
        rc = -35;
    }
    if (gCmdApiLock) IOLockUnlock(gCmdApiLock);
    return rc;
}

extern "C" int opd2515_adsp_trigger_boot(void) {
    if (!gGprUp) {
        if (!enqueueCmd(kCmdAdsp)) return -35;
        wakeWorker(kEvCmd);
        for (unsigned i = 0; i < 100u; ++i) {
            if (gGprUp) return 0;
            IOSleep(100);
        }
        return -60;
    }
    return 0;
}

extern "C" int opd2515_adsp_send_gpr_sync(const uint8_t *pkt, uint32_t len, const char *label,
                                          uint32_t *out_status, uint32_t *out_op) {
    if (!gGprChan || !gGprUp || !pkt || !len) return -19;
    uint32_t seq0 = __atomic_load_n(&gArRxSeq, __ATOMIC_ACQUIRE);
    int rc = opd2515_glink_send(gGprChan, pkt, len);
    if (rc != 0) return rc;
    for (unsigned i = 0; i < 150u; ++i) {
        if (__atomic_load_n(&gArRxSeq, __ATOMIC_ACQUIRE) != seq0) {
            if (out_status) *out_status = gArLastAns.status;
            if (out_op) *out_op = gArLastAns.opcode;
            sm8845_usbcon_printf("[s6] ADSP %s: op=0x%x resOp=0x%x st=0x%x\r\n",
                                 label ? label : "gpr", gArLastAns.opcode, gArLastAns.result_opcode, gArLastAns.status);
            return (gArLastAns.status == 0u) ? 0 : -5;
        }
        IOSleep(10);
    }
    sm8845_usbcon_printf("[s6] ADSP %s: TIMEOUT\r\n", label ? label : "gpr");
    return -60;
}

extern "C" int opd2515_adsp_send_gpr_raw(const uint8_t *pkt, uint32_t len) {
    if (!gGprChan || !gGprUp || !pkt || !len) return -19;
    return opd2515_glink_send(gGprChan, pkt, len);
}

extern "C" int opd2515_adsp_get_audio_dma(uint8_t **out_dma_va, uint64_t *out_dsp_addr, uint32_t *out_map_handle) {
    if (!gAud.dmaVa || !gAud.mapHandle) return -19;
    if (out_dma_va)     *out_dma_va = gAud.dmaVa;
    if (out_dsp_addr)   *out_dsp_addr = kAudioDspAddr;
    if (out_map_handle) *out_map_handle = gAud.mapHandle;
    return 0;
}

extern "C" void opd2515_adsp_set_read_done_cb(void (*cb)(uint64_t addr, uint32_t bytes, uint32_t status)) {
    __atomic_store_n(&gArReadDoneCb, cb, __ATOMIC_RELEASE);
}

extern "C" uint32_t opd2515_adsp_get_cb7_fsr(void) {
    if (!gAud.smmuLive || !gAud.smmu.va) return 0xffffffffu;
    return mmioRd32(gAud.smmu.va, gAud.cbOff + 0x58u);
}

extern "C" void opd2515_rproc_dp_audio_allow(int allow) {
    if (allow) {
        if (!gDpAud.pcmRing) {
            gDpAud.pcmRing = static_cast<int16_t *>(IOMallocData(kPcmRingFrames * 4u));
            if (gDpAud.pcmRing) bzero(gDpAud.pcmRing, kPcmRingFrames * 4u);
        }
        opd2515_audio_set_dp_sink(opd2515DpAudioSink);
        __atomic_store_n(&gDpAud.state, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gDpAud.allowed, 1u, __ATOMIC_RELEASE);
        wakeWorker(kEvCmd);
    } else {
        __atomic_store_n(&gDpAud.allowed, 0u, __ATOMIC_RELEASE);
        opd2515_audio_set_dp_sink(nullptr);
        wakeWorker(kEvCmd);
        // Wait synchronously up to 2.5s so ADSP DP graphs close cleanly BEFORE DP audio engine turns off
        for (uint32_t ms = 0u; ms < 2500u; ms += 10u) {
            const uint32_t st = __atomic_load_n(&gDpAud.state, __ATOMIC_ACQUIRE);
            if (st == 0u || st == 4u) break;
            IOSleep(10);
        }
    }
}

extern "C" void opd2515_rproc_dp_audio_get_stats(uint32_t *out_state, uint64_t *out_sent,
                                                 uint64_t *out_done, uint64_t *out_errs) {
    if (out_state) *out_state = __atomic_load_n(&gDpAud.state, __ATOMIC_ACQUIRE);
    if (out_sent)  *out_sent  = gDpAud.writesSent;
    if (out_done)  *out_done  = gDpAud.writesDone;
    if (out_errs)  *out_errs  = gDpAud.writeErrs;
}

extern "C" void opd2515_rproc_init(void) {
    static bool sStarted = false;
    if (sStarted) return;
    sStarted = true;
    gClientLock = IOLockAlloc();
    gRpmhLock = IOLockAlloc();
    gCmdLock = IOSimpleLockAlloc();
    gCmdApiLock = IOLockAlloc();
    if (!gClientLock || !gRpmhLock || !gCmdLock || !gCmdApiLock) return;
    sm8845_usbcon_register_cmd(cmdRproc);
    opd2515_battery_init();
    opd2515_stage6_init();
    opd2515_bt_init();
    opd2515_thermal_power_init();
    opd2515_video_init();
    opd2515_sensors_init();
    opd2515_hwmon_init();
    opd2515_usb_init();
    opd2515_dp_init();
    opd2515_lpm_init();
    opd2515_boot_guard_init();
    thread_t th = nullptr;
    if (kernel_thread_start(rprocThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
