// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P / Alor): Unified Stage-6 Parallel Hardware Bring-Up Module.
//
// Combines strictly Read-Only First surveys + safe reversible Stage-1 probes for:
//   1. WCN7750 Wi-Fi (Integrated SNOC / icnss2 via WPSS QRTR QMI_WLFW svc=0x45 — NOT PCIe)
//   2. WCN7750 Bluetooth "Orne" (QUP2 SE6 GENI UART @ 0x00898000 FIFO mode + SPMI Bus0 PPID 0x38a bt_en)
//   3. Built-in Microphone (WCD9378 AMIC -> SoundWire swr2 @ 0x07630000 -> va-macro/tx-macro -> AudioReach)
//
// Engineering discipline (AGENTS.md):
//   - Zero boot-time MMIO writes: only registers the `s6` USB-C serial command.
//   - Gunyah EL2 ISV=1 compliant: explicit noinline ldr/str single-instruction MMIO primitives.
//   - Never reads WCN7750 radio BAR outside mission mode; never touches UFS CB0 / DPU CB3 / Touch CB79.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <string.h>

extern "C" {
#include "Opd2515Rproc.h"
#include "Opd2515Sensors.h"
#include "Opd2515FastChg.h"
#include "Opd2515PenChg.h"
#include "Opd2515Flash.h"
#include "Opd2515Camera.h"
#include "Opd2515Wifi.h"
#include "Opd2515WifiDiagProto.h"
#include "qcom/ShengGpr.h"
#include "qcom/ShengAudioReach.h"

void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
int  opd2515_stage7_handle_s6_cmd(const char *arg);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void opd2515_fw_list_slot_part(const char *part_base, const char *dir_path, const char *filter);
int  opd2515_fw_read_slot_file(const char *part_base, const char *path,
                               uint8_t **out_buf, uint32_t *out_size,
                               char *out_part_used, size_t out_part_cap);
void opd2515_fw_free_buf(uint8_t *buf, uint32_t size);
void opd2515_audio_push_mic(const int16_t *samples, uint32_t count);
uint64_t kvtophys(vm_offset_t addr);

// Weak hidden empty defaults overridden by SHA-pinned Opd2515WifiBdf.o when inputs/wifi-bdf/ is present.
// visibility("hidden") ensures zero chained-fixup imports in arm64e.kernel prelink.
__attribute__((weak, visibility("hidden"))) extern const uint8_t opd2515_wifi_bdwlan_image[1] = {0};
__attribute__((weak, visibility("hidden"))) extern const uint64_t opd2515_wifi_bdwlan_size = 0;
__attribute__((weak, visibility("hidden"))) extern const uint8_t opd2515_wifi_regdb_image[1] = {0};
__attribute__((weak, visibility("hidden"))) extern const uint64_t opd2515_wifi_regdb_size = 0;
}

namespace {

// ---- Gunyah EL2 ISV=1 Safe MMIO & Window Helper ----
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

constexpr uint64_t kTlmmPhys       = 0x0f100000ULL;
constexpr uint64_t kGccPhys        = 0x00100000ULL;
constexpr uint64_t kSmmuPhys       = 0x15000000ULL;
constexpr uint64_t kSmmuSize       = 0x00100000ULL;

// SPMI v8 Bus 0 (verified in Opd2515Buttons.cpp & live.dts)
constexpr uint64_t kSpmiCorePhys   = 0x0c400000ULL;
constexpr uint64_t kSpmiMapPhys    = 0x0c403000ULL;
constexpr uint64_t kSpmiOwn0Phys   = 0x0c42a000ULL;
constexpr uint64_t kSpmiObsPhys    = 0x0c4c0000ULL;
constexpr uint64_t kSpmiChnPhys    = 0x0c900000ULL;

// BT QUP2 SE6 GENI UART (live.dts hsuart0 / qupv3_se14_4uart)
constexpr uint64_t kQup2Phys       = 0x008c0000ULL;
constexpr uint64_t kBtUartPhys     = 0x00898000ULL;
constexpr uint32_t kBtEnPpid       = 0x38au; // pm8550ve@3 GPIO3 (bt_en, power-source=2)
constexpr uint32_t kBtFmdPpid      = 0x38du; // pm8550ve@3 GPIO6 (bt_fmd_clk)

// Mic LPASS blocks (live.dts)
constexpr uint64_t kTxMacroPhys    = 0x06ae0000ULL;
constexpr uint64_t kVaMacroPhys    = 0x07660000ULL;
constexpr uint64_t kSwr2Phys       = 0x07630000ULL;
constexpr uint64_t kLpiTlmmPhys    = 0x07760000ULL;

void dumpTlmmPin(const char *name, uint32_t gpio) {
    Window w;
    if (w.open(kTlmmPhys + static_cast<uint64_t>(gpio) * 0x1000ULL, 0x1000, true)) {
        uint32_t cfg = mmioRd32(w.va, 0x00u);
        uint32_t io  = mmioRd32(w.va, 0x04u);
        sm8845_usbcon_printf("[s6]   %-11s (GPIO %3u): CFG=0x%08x (fn=%u oe=%u drv=%u pull=%u egp=%u/%u) IO=0x%08x (in=%u out=%u)\r\n",
                             name, gpio, cfg, (cfg >> 2) & 0xfu, (cfg >> 9) & 1u, (cfg >> 6) & 7u,
                             cfg & 3u, (cfg >> 11) & 1u, (cfg >> 12) & 1u, io, io & 1u, (io >> 1) & 1u);
        w.close();
    }
}

void dumpCmdDbList(const char *tag, const char *const *names, unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        uint32_t addr = 0;
        int rc = opd2515_cmddb_lookup(names[i], &addr);
        sm8845_usbcon_printf("[s6]   cmd-db %-8s (%s): %s addr=0x%05x\r\n",
                             names[i], tag, rc == 0 ? "OK " : "ERR", addr);
    }
}

// ============================================================================
// PART 1: WCN7750 WI-FI (Integrated SNOC / icnss2 via WPSS QRTR QMI_WLFW 0x45)
// ============================================================================
constexpr uint32_t kWifiClientPort = 0x100u;

constexpr uint32_t kQmiRingCap = 32u;
struct QmiRxSlot {
    uint32_t srcNode, srcPort, len;
    uint8_t  data[512];
};
IOSimpleLock *gQmiLock = nullptr;
IOLock       *gWifiMissionLock = nullptr;
QmiRxSlot gQmiRing[kQmiRingCap];
uint32_t gQmiHead = 0, gQmiCount = 0;
volatile uint32_t gQmiRxSeq = 0;
volatile uint32_t gQmiDropCnt = 0;
volatile uint32_t gQmiTruncCnt = 0;
volatile uint32_t gQmiStaleTxnCnt = 0;

void wifiClearQmiRing() {
    if (!gQmiLock) return;
    IOSimpleLockLock(gQmiLock);
    gQmiHead = 0u;
    gQmiCount = 0u;
    IOSimpleLockUnlock(gQmiLock);
}

extern volatile bool gWifiFwMemReady;
extern volatile bool gWifiFwInitDone;
extern volatile bool gWifiFwReadyInd;
extern volatile bool gWifiCalDoneInd;

void wifiQrtrRxCb(uint32_t srcNode, uint32_t srcPort, const uint8_t *data, uint32_t len) {
    if (!gQmiLock || !data || len < 7u) return;
    // Latch critical WLFW indications immediately so even a ring burst cannot lose them.
    if (data[0] == 0x04u) {
        uint16_t mid = static_cast<uint16_t>(data[3] | (static_cast<uint16_t>(data[4]) << 8));
        if (mid == 0x0037u) __atomic_store_n(reinterpret_cast<volatile uint8_t *>(&gWifiFwMemReady), 1u, __ATOMIC_RELEASE);
        if (mid == 0x0038u) __atomic_store_n(reinterpret_cast<volatile uint8_t *>(&gWifiFwInitDone), 1u, __ATOMIC_RELEASE);
        if (mid == 0x003eu) __atomic_store_n(reinterpret_cast<volatile uint8_t *>(&gWifiCalDoneInd), 1u, __ATOMIC_RELEASE);
        if (mid == 0x0021u) __atomic_store_n(reinterpret_cast<volatile uint8_t *>(&gWifiFwReadyInd), 1u, __ATOMIC_RELEASE);
    }
    IOSimpleLockLock(gQmiLock);
    if (gQmiCount < kQmiRingCap) {
        QmiRxSlot &s = gQmiRing[(gQmiHead + gQmiCount) & (kQmiRingCap - 1u)];
        s.srcNode = srcNode; s.srcPort = srcPort;
        if (len > sizeof(s.data)) {
            s.len = static_cast<uint32_t>(sizeof(s.data));
            __atomic_fetch_add(&gQmiTruncCnt, 1u, __ATOMIC_RELAXED);
        } else {
            s.len = len;
        }
        memcpy(s.data, data, s.len);
        gQmiCount++;
    } else {
        __atomic_fetch_add(&gQmiDropCnt, 1u, __ATOMIC_RELAXED);
    }
    IOSimpleLockUnlock(gQmiLock);
    __atomic_fetch_add(&gQmiRxSeq, 1u, __ATOMIC_RELEASE);
}

static inline uint16_t rdLe16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8)); }
static inline uint32_t rdLe32(const uint8_t *p) { return static_cast<uint32_t>(rdLe16(p)) | (static_cast<uint32_t>(rdLe16(p + 2)) << 16); }
static inline uint64_t rdLe64(const uint8_t *p) { return static_cast<uint64_t>(rdLe32(p)) | (static_cast<uint64_t>(rdLe32(p + 4)) << 32); }

static uint8_t *putTlvU8(uint8_t *p, uint8_t type, uint8_t val) {
    p[0] = type; p[1] = 1; p[2] = 0; p[3] = val; return p + 4;
}
static uint8_t *putTlvU32(uint8_t *p, uint8_t type, uint32_t val) {
    p[0] = type; p[1] = 4; p[2] = 0;
    p[3] = static_cast<uint8_t>(val); p[4] = static_cast<uint8_t>(val >> 8);
    p[5] = static_cast<uint8_t>(val >> 16); p[6] = static_cast<uint8_t>(val >> 24);
    return p + 7;
}
static uint8_t *putTlvU64(uint8_t *p, uint8_t type, uint64_t val) {
    p[0] = type; p[1] = 8; p[2] = 0;
    for (unsigned i = 0; i < 8u; ++i) p[3 + i] = static_cast<uint8_t>(val >> (8u * i));
    return p + 11;
}
static uint8_t *putLe32(uint8_t *p, uint32_t val) {
    p[0] = static_cast<uint8_t>(val); p[1] = static_cast<uint8_t>(val >> 8);
    p[2] = static_cast<uint8_t>(val >> 16); p[3] = static_cast<uint8_t>(val >> 24);
    return p + 4;
}

uint32_t gWifiBoardId = 0xffu;
uint32_t gWifiVoltageMv = 958u;
uint64_t gWifiBarAddr = 0;
uint32_t gWifiBarSize = 0;
uint16_t gWifiStepTxn = 100u;
volatile bool gWifiFwMemReady = false;
volatile bool gWifiFwInitDone = false;
volatile bool gWifiFwReadyInd = false;
volatile bool gWifiCalDoneInd = false;
volatile bool gWifiInMission  = false;
OpdStage6WifiDiag gWifiS6Diag = {};
volatile uint32_t gWifiMissionMode = 0; // 0=full stock (elf+qmp+cal+ini+cfg+mission), 1=bin, 2=skip-cal
volatile uint32_t gWifiManualMode = 0;
char     gWifiStepArg[128] = {};

void dumpQmiTlvs(const char *tag, uint16_t msgId, const uint8_t *msg, uint32_t len, uint16_t *outRes = nullptr, uint16_t *outErr = nullptr) {
    if (len < 7u) return;
    uint8_t ctrl = msg[0];
    uint16_t txn = rdLe16(msg + 1);
    uint16_t mid = rdLe16(msg + 3);
    uint16_t tlvLen = rdLe16(msg + 5);
    if (ctrl == 0x04u) {
        if (mid == 0x0037u) gWifiFwMemReady = true;
        if (mid == 0x0038u) gWifiFwInitDone = true;
        if (mid == 0x003eu) gWifiCalDoneInd = true;
        if (mid == 0x0021u) gWifiFwReadyInd = true;
    }
    if (tag) {
        sm8845_usbcon_printf("[s6] QMI %s rx: ctrl=0x%02x txn=%u msg=0x%04x len=%u (raw=%u)\r\n",
                             tag, ctrl, txn, mid, tlvLen, len);
    }
    uint32_t off = 7u, end = (7u + tlvLen <= len) ? (7u + tlvLen) : len;
    while (off + 3u <= end) {
        uint8_t t = msg[off];
        uint16_t l = rdLe16(msg + off + 1u);
        off += 3u;
        if (off + l > end) break;
        const uint8_t *v = msg + off;
        if (t == 0x02u && l >= 4u) {
            uint16_t r = rdLe16(v), e = rdLe16(v + 2);
            if (outRes) *outRes = r;
            if (outErr) *outErr = e;
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x02 (RESULT): res=%u err=%u\r\n", r, e);
        } else if (msgId == 0x0024u && t == 0x10u && l >= 8u) {
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x10 (CHIP_INFO): chip_id=0x%x chip_family=0x%x\r\n", rdLe32(v), rdLe32(v + 4));
        } else if (msgId == 0x0024u && t == 0x11u && l >= 4u) {
            gWifiBoardId = rdLe32(v);
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x11 (BOARD_INFO): board_id=0x%x\r\n", gWifiBoardId);
        } else if (msgId == 0x0024u && t == 0x12u && l >= 4u) {
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x12 (SOC_INFO): soc_id=0x%x\r\n", rdLe32(v));
        } else if (msgId == 0x0024u && t == 0x13u && l >= 4u) {
            char ts[48];
            uint32_t sn = (l > 4u) ? (l - 4u) : 0u;
            if (sn >= sizeof(ts)) sn = sizeof(ts) - 1u;
            for (uint32_t i = 0; i < sn; ++i) ts[i] = (v[4 + i] >= 32 && v[4 + i] < 127) ? static_cast<char>(v[4 + i]) : '.';
            ts[sn] = 0;
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x13 (FW_VER): ver=0x%08x ts='%s'\r\n", rdLe32(v), ts);
        } else if (msgId == 0x0024u && (t == 0x14u || t == 0x1bu) && l > 0u) {
            char bid[64];
            uint32_t sn = l < sizeof(bid) - 1u ? l : sizeof(bid) - 1u;
            for (uint32_t i = 0; i < sn; ++i) bid[i] = (v[i] >= 32 && v[i] < 127) ? static_cast<char>(v[i]) : '.';
            bid[sn] = 0;
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x%02x (FW_BUILD_ID): '%s'\r\n", t, bid);
        } else if (msgId == 0x0024u && t == 0x16u && l >= 4u) {
            gWifiVoltageMv = rdLe32(v);
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x16 (VOLTAGE_MV): %u mV\r\n", gWifiVoltageMv);
        } else if (msgId == 0x004cu && t == 0x10u && l >= 8u) {
            gWifiBarAddr = rdLe64(v);
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x10 (BAR_ADDR): 0x%llx\r\n", (unsigned long long)gWifiBarAddr);
        } else if (msgId == 0x004cu && t == 0x11u && l >= 4u) {
            gWifiBarSize = rdLe32(v);
            if (tag) sm8845_usbcon_printf("[s6]   TLV 0x11 (BAR_SIZE): 0x%x\r\n", gWifiBarSize);
        } else if (tag) {
            sm8845_usbcon_printf("[s6]   TLV 0x%02x (len=%u):", t, l);
            uint32_t show = l < 16u ? l : 16u;
            for (uint32_t i = 0; i < show; ++i) sm8845_usbcon_printf(" %02x", v[i]);
            sm8845_usbcon_printf("%s\r\n", l > show ? " ..." : "");
        }
        off += l;
    }
}

bool sendQmiWlfwSync(uint32_t node, uint32_t port, uint16_t txn, uint16_t msgId,
                     const uint8_t *tlvs, uint16_t tlvLen, const char *label,
                     uint16_t *outRes = nullptr, uint16_t *outErr = nullptr) {
    uint32_t total = 7u + tlvLen;
    if (total + 36u > OPD2515_WPSS_QRTR_MAX_MSG) return false;
    uint8_t *pkt = static_cast<uint8_t *>(IOMallocData(total));
    if (!pkt) return false;
    pkt[0] = 0x00u; // QMI_REQUEST
    pkt[1] = static_cast<uint8_t>(txn); pkt[2] = static_cast<uint8_t>(txn >> 8);
    pkt[3] = static_cast<uint8_t>(msgId); pkt[4] = static_cast<uint8_t>(msgId >> 8);
    pkt[5] = static_cast<uint8_t>(tlvLen); pkt[6] = static_cast<uint8_t>(tlvLen >> 8);
    if (tlvLen && tlvs) memcpy(pkt + 7u, tlvs, tlvLen);

    int rc = opd2515_wpss_qrtr_send(node, port, kWifiClientPort, pkt, total);
    IOFreeData(pkt, total);
    if (rc != 0) {
        if (label) sm8845_usbcon_printf("[s6] QMI %s send failed rc=%d\r\n", label, rc);
        return false;
    }
    bool gotResp = false;
    uint16_t res = 0xffffu, err = 0xffffu;
    for (unsigned idle = 0; idle < 350u; ) {
        QmiRxSlot slot = {};
        bool has = false;
        IOSimpleLockLock(gQmiLock);
        if (gQmiCount > 0u) {
            slot = gQmiRing[gQmiHead];
            gQmiHead = (gQmiHead + 1u) & (kQmiRingCap - 1u);
            gQmiCount--;
            has = true;
        }
        IOSimpleLockUnlock(gQmiLock);
        if (has) {
            uint8_t ctrl = slot.data[0];
            uint16_t rxTxn = rdLe16(slot.data + 1u);
            uint16_t rxMid = rdLe16(slot.data + 3u);
            const bool isMatch = (ctrl == 0x02u && rxMid == msgId && rxTxn == txn);
            dumpQmiTlvs(ctrl == 0x04u ? "IND" : label, rxMid, slot.data, slot.len,
                        isMatch ? &res : nullptr,
                        isMatch ? &err : nullptr);
            if (isMatch) {
                gotResp = true;
                break;
            }
            if (ctrl == 0x02u && rxMid == msgId && rxTxn != txn) {
                __atomic_fetch_add(&gQmiStaleTxnCnt, 1u, __ATOMIC_RELAXED);
                sm8845_usbcon_printf("[s6] QMI %s ignoring stale txn=%u (want=%u)\r\n",
                                     label ? label : "?", rxTxn, txn);
            }
        } else {
            IOSleep(10);
            idle++;
        }
    }
    if (outRes) *outRes = res;
    if (outErr) *outErr = err;
    if (!gotResp && label) sm8845_usbcon_printf("[s6] QMI %s (0x%04x): TIMEOUT\r\n", label, msgId);
    return gotResp && res == 0u;
}

void runWifiSurveyReadOnly() {
    sm8845_usbcon_printf("\r\n[s6] === Read-Only WCN7750 Wi-Fi (SNOC/WPSS) Survey (0 writes) ===\r\n");
    dumpTlmmPin("wlan_en",  16u);
    dumpTlmmPin("dev_sol",  17u);
    dumpTlmmPin("sw_ctrl",  18u);
    dumpTlmmPin("host_sol", 95u);
    static const char *const kWcnRails[] = { "S2D_E0", "S4D_E0", "L2D_E0", "L3D_E0", "S4F_E0" };
    dumpCmdDbList("wifi", kWcnRails, 5u);

    // Check apps-smmu for any pre-programmed SID 0x1400/0x1401 or 0x100f
    Window smmu;
    if (smmu.open(kSmmuPhys, kSmmuSize, true)) {
        uint32_t nsmr = mmioRd32(smmu.va, 0x20u) & 0xffu;
        uint32_t hits = 0;
        for (uint32_t i = 0; i < nsmr && i < 128u; ++i) {
            uint32_t smr = mmioRd32(smmu.va, 0x800u + 4u * i);
            uint32_t id = smr & 0x7fffu;
            if ((smr >> 31) && ((id & 0x1c00u) == 0x1400u || id == 0x100fu)) {
                sm8845_usbcon_printf("[s6]   apps-smmu SMR[%u]=0x%08x S2CR=0x%08x\r\n",
                                     i, smr, mmioRd32(smmu.va, 0xc00u + 4u * i));
                hits++;
            }
        }
        if (!hits) sm8845_usbcon_printf("[s6]   apps-smmu: no pre-programmed SMR for WCN7750 SID 0x1400/0x100f (expected)\r\n");
        smmu.close();
    }
    opd2515_fw_list_slot_part("modem", "image/wcn7750", nullptr);
    opd2515_fw_list_slot_part("modem", "image", "wlan");
    opd2515_fw_list_slot_part("modem", "image", "regdb");
}

void runWifiQmiProbe() {
    sm8845_usbcon_printf("\r\n[s6] === Stage-1 WCN7750 QMI WLFW Handshake Probe (icnss2 power + exact ath12k QMI order, 0 radio MMIO) ===\r\n");
    // 1. Power the 5 WCN7750 RPMh rails (exact stock PMIC5 modes & voltages from live.dts + regulator_summary.txt)
    //    + rfclka1 + assert wlan_en (GPIO 16) BEFORE WPSS QMI!
    (void)opd2515_rpmh_vrm_vote("S2D_E0",  864u, 0u, 1); // no qcom,supported-modes -> omit VRM mode
    (void)opd2515_rpmh_vrm_vote("S4D_E0", 1840u, 0u, 1); // no qcom,supported-modes -> omit VRM mode
    (void)opd2515_rpmh_vrm_vote("L2D_E0", 1800u, 7u, 1); // PMIC5 HPM (7)
    (void)opd2515_rpmh_vrm_vote("L3D_E0", 1200u, 7u, 1); // PMIC5 HPM (7)
    (void)opd2515_rpmh_vrm_vote("S4F_E0", 1256u, 7u, 1); // PMIC5 HPM (7), vdd-1.3-rfa (shared w/ UFS)
    (void)opd2515_rpmh_clk_vote("rfclka1", 1);

    Window wlanEnW;
    if (wlanEnW.open(kTlmmPhys + 16ULL * 0x1000ULL, 0x1000)) {
        uint32_t ctl = (mmioRd32(wlanEnW.va, 0x00u) & ~0x3ffu) | (1u << 6) | (1u << 9); // func=0, 4mA, bias=none, OE=1
        if (ctl & (1u << 11)) ctl |= (1u << 12);
        mmioWr32(wlanEnW.va, 0x04u, 2u); // HIGH
        mmioWr32(wlanEnW.va, 0x00u, ctl);
        IOSleep(10);
        sm8845_usbcon_printf("[s6] wlan_en(GPIO16) asserted HIGH: CFG=0x%08x IO=0x%08x\r\n",
                             mmioRd32(wlanEnW.va, 0x00u), mmioRd32(wlanEnW.va, 0x04u));
        wlanEnW.close();
    }

    opd2515_wpss_qrtr_set_cb(wifiQrtrRxCb);
    if (opd2515_wpss_trigger_boot() != 0) {
        sm8845_usbcon_printf("[s6] WPSS boot failed or QMI_WLFW not ready\r\n");
        return;
    }
    uint32_t node = 0, port = 0, inst = 0;
    if (opd2515_wpss_get_wlfw(&node, &port, &inst) != 0) {
        sm8845_usbcon_printf("[s6] QMI_WLFW (svc=0x45) endpoint not discovered yet\r\n");
        return;
    }
    sm8845_usbcon_printf("[s6] QMI_WLFW target: node=%u port=%u inst=0x%x\r\n", node, port, inst);

    uint16_t txn = 1u;
    uint8_t tlvs[64];
    uint8_t *p = tlvs;

    // 2. IND_REGISTER_REQ (0x0020) FIRST with exact ath12k/icnss2 TLV IDs!
    p = putTlvU8(p,  0x10u, 1u);          // fw_ready_enable
    p = putTlvU8(p,  0x13u, 1u);          // msa_ready_enable
    p = putTlvU32(p, 0x15u, 0x4b4e454cu); // client_id ('KNEL')
    p = putTlvU8(p,  0x16u, 1u);          // request_mem_enable
    p = putTlvU8(p,  0x17u, 1u);          // fw_mem_ready_enable
    p = putTlvU8(p,  0x18u, 1u);          // fw_init_done_enable
    p = putTlvU8(p,  0x1bu, 1u);          // cal_done_enable
    bool ok = sendQmiWlfwSync(node, port, txn++, 0x0020u, tlvs, static_cast<uint16_t>(p - tlvs), "IND_REGISTER(0x20)");
    if (!ok) return;

    // 3. HOST_CAP_REQ (0x0034) with exact ath12k TLV IDs!
    p = tlvs;
    p = putTlvU32(p, 0x10u, 1u); // num_clients
    p = putTlvU8(p,  0x13u, 0u); // nm_modem
    p = putTlvU8(p,  0x14u, 1u); // bdf_support
    p = putTlvU8(p,  0x15u, 0u); // bdf_cache_support
    p = putTlvU8(p,  0x16u, 1u); // m3_support
    p = putTlvU8(p,  0x1au, 0u); // cal_done
    p = putTlvU8(p,  0x1cu, 0u); // mem_cfg_mode
    (void)sendQmiWlfwSync(node, port, txn++, 0x0034u, tlvs, static_cast<uint16_t>(p - tlvs), "HOST_CAP(0x34)");

    // 4. Drain any immediate firmware indications (REQUEST_MEM 0x35 / FW_READY 0x21|0x38 / MSA_READY)
    IOSleep(400);
    for (;;) {
        QmiRxSlot slot = {};
        bool has = false;
        IOSimpleLockLock(gQmiLock);
        if (gQmiCount > 0u) {
            slot = gQmiRing[gQmiHead]; gQmiHead = (gQmiHead + 1u) & 7u; gQmiCount--; has = true;
        }
        IOSimpleLockUnlock(gQmiLock);
        if (!has) break;
        dumpQmiTlvs("IND", rdLe16(slot.data + 3u), slot.data, slot.len);
    }

    // 5. CAP_REQ (0x0024) + DEVICE_INFO_REQ (0x004C) (0 radio MMIO!)
    (void)sendQmiWlfwSync(node, port, txn++, 0x0024u, nullptr, 0u, "CAP_REQ(0x24)");
    (void)sendQmiWlfwSync(node, port, txn++, 0x004cu, nullptr, 0u, "DEVICE_INFO(0x4c)");
}

// ---- Stage-6b WCN7750 Wi-Fi: BDF/regdb download + WLAN_CFG + WLAN_MODE(MISSION) + 7 safe RO BAR reads ----
bool wifiDownloadBdfBuf(uint32_t node, uint32_t port, uint16_t &txn, const char *label,
                        const uint8_t *buf, uint32_t sz, uint32_t fileId, uint8_t bdfType) {
    if (!buf || !sz) return false;
    if (sz >= 4u) {
        sm8845_usbcon_printf("[s6] Wi-Fi BDF %s (%u B) magic=%02x %02x %02x %02x type=%u\r\n",
                             label, sz, buf[0], buf[1], buf[2], buf[3], bdfType);
        if (bdfType == 0u && buf[0] == 0x7fu && buf[1] == 'E' && buf[2] == 'L' && buf[3] == 'F') {
            bdfType = 1u; // auto-select ELF
        }
    }
    constexpr uint32_t kChunkMax = 3584u; // fits inside standard 4096B WPSS IPCRTR intents + QRTR/QMI headers
    uint8_t *tlvs = static_cast<uint8_t *>(IOMallocData(kChunkMax + 64u));
    if (!tlvs) return false;

    bool ok = true;
    uint32_t left = sz, off = 0, seg = 0;
    while (left > 0u) {
        uint32_t n = left < kChunkMax ? left : kChunkMax;
        uint8_t isEnd = (left <= kChunkMax) ? 1u : 0u;
        uint8_t *p = tlvs;
        p = putTlvU8(p,  0x01u, 1u);       // valid (mandatory)
        p = putTlvU32(p, 0x10u, fileId);   // file_id (0xff)
        p = putTlvU32(p, 0x11u, sz);       // total_size = constant fw->size on EVERY seg (icnss_wlfw_bdf_dnld_send_sync @ 0x158b8)
        p = putTlvU32(p, 0x12u, seg);      // seg_id
        // TLV 0x13: data = le16(chunk_len) + chunk bytes
        uint16_t dtlvLen = static_cast<uint16_t>(2u + n);
        p[0] = 0x13u; p[1] = static_cast<uint8_t>(dtlvLen); p[2] = static_cast<uint8_t>(dtlvLen >> 8);
        p[3] = static_cast<uint8_t>(n); p[4] = static_cast<uint8_t>(n >> 8);
        memcpy(p + 5u, buf + off, n);
        p += 5u + n;
        p = putTlvU8(p, 0x14u, isEnd);     // end
        p = putTlvU8(p, 0x15u, bdfType);   // bdf_type (0=BIN, 1=ELF, 4=REGDB)

        uint16_t qRes = 0, qErr = 0;
        if (!sendQmiWlfwSync(node, port, txn++, 0x0025u, tlvs, static_cast<uint16_t>(p - tlvs),
                             isEnd ? "BDF_DNLD(end)" : nullptr, &qRes, &qErr)) {
            sm8845_usbcon_printf("[s6] Wi-Fi BDF %s failed at seg=%u off=%u/%u res=%u err=%u\r\n",
                                 label, seg, off, sz, qRes, qErr);
            ok = false;
            break;
        }
        off += n; left -= n; seg++;
    }
    IOFreeData(tlvs, kChunkMax + 64u);
    if (ok) sm8845_usbcon_printf("[s6] Wi-Fi BDF %s (type=%u) downloaded OK (%u B, %u segs)\r\n", label, bdfType, sz, seg);
    return ok;
}

bool wifiDownloadBdfFile(uint32_t node, uint32_t port, uint16_t &txn, const char *path, uint32_t fileId, uint8_t bdfType) {
    uint8_t *buf = nullptr;
    uint32_t sz = 0;
    char partUsed[32];
    int rc = opd2515_fw_read_slot_file("modem", path, &buf, &sz, partUsed, sizeof(partUsed));
    if (rc != 0 || !buf || !sz) {
        sm8845_usbcon_printf("[s6] Wi-Fi BDF open %s:%s failed rc=%d\r\n",
                             partUsed[0] ? partUsed : "modem", path, rc);
        return false;
    }
    bool ok = wifiDownloadBdfBuf(node, port, txn, path, buf, sz, fileId, bdfType);
    opd2515_fw_free_buf(buf, sz);
    return ok;
}

void drainWifiInds(unsigned loops, volatile bool *stopFlag = nullptr) {
    for (unsigned idle = 0; idle < loops; ) {
        if (stopFlag && __atomic_load_n(stopFlag, __ATOMIC_ACQUIRE)) break;
        QmiRxSlot slot = {};
        bool has = false;
        IOSimpleLockLock(gQmiLock);
        if (gQmiCount > 0u) {
            slot = gQmiRing[gQmiHead]; gQmiHead = (gQmiHead + 1u) & (kQmiRingCap - 1u); gQmiCount--; has = true;
        }
        IOSimpleLockUnlock(gQmiLock);
        if (has) dumpQmiTlvs("IND", rdLe16(slot.data + 3u), slot.data, slot.len);
        else     { IOSleep(10); idle++; }
    }
}

void runWifiM3Only() {
    uint32_t node = 0, port = 0, inst = 0;
    if (opd2515_wpss_get_wlfw(&node, &port, &inst) != 0) {
        sm8845_usbcon_printf("[s6] Wi-Fi M3: WPSS/QMI_WLFW not active\r\n");
        return;
    }
    static uint16_t sTxn = 500u;
    uint8_t tlvs[32];
    uint8_t *p = tlvs;
    p = putTlvU64(p, 0x01u, 0ULL); // addr = 0 (WPSS remoteproc manages M3)
    p = putTlvU32(p, 0x02u, 0u);   // size = 0
    (void)sendQmiWlfwSync(node, port, sTxn++, 0x003cu, tlvs, static_cast<uint16_t>(p - tlvs), "M3_INFO(0x3c)");
    drainWifiInds(200u, &gWifiFwInitDone);
    sm8845_usbcon_printf("[s6] Wi-Fi post-M3: fwInitDone=%u fwReadyInd=%u calDone=%u\r\n",
                         gWifiFwInitDone ? 1u : 0u, gWifiFwReadyInd ? 1u : 0u, gWifiCalDoneInd ? 1u : 0u);
}

void runWifiModeOnly() {
    uint32_t node = 0, port = 0, inst = 0;
    if (opd2515_wpss_get_wlfw(&node, &port, &inst) != 0) {
        sm8845_usbcon_printf("[s6] Wi-Fi MODE: WPSS/QMI_WLFW not active\r\n");
        return;
    }
    static uint16_t sTxn = 600u;
    uint32_t m = __atomic_load_n(&gWifiManualMode, __ATOMIC_ACQUIRE);
    uint8_t tlvs[32];
    uint8_t *p = tlvs;
    p = putTlvU32(p, 0x01u, m);
    p = putTlvU8(p,  0x10u, 0u);
    (void)sendQmiWlfwSync(node, port, sTxn++, 0x0022u, tlvs, static_cast<uint16_t>(p - tlvs), "WLAN_MODE");
    drainWifiInds(200u, nullptr);
}

// ---- WCN7750 apps-smmu@15000000 Stage-1 Context Bank (SID 0x1400/0x01 + 0x100f, IOVA 0xb0000000..0xb05fffff) ----
// Exact stock Android icnss2 IOVAs (capture/stage6-groundtruth/wifi/ipc-logging-initial.txt):
//   MSI doorbell @ 0xb0000040 -> PA 0x17010040
//   phy_ucode.elf @ 0xb0080000 (0x4528c B), aux_ucode.elf @ 0xb00d0000 (0xd1a8 B)
//   CE SRNG rings/buffers @ 0xb0120000..0xb03fffff, WMI host_mem_chunks @ 0xb0400000..0xb05fffff
constexpr uint64_t kWifiIovaBase   = 0xb0000000ULL;
constexpr uint64_t kWifiIovaWindow = 0x10010000ULL; // live.dts qcom,iommu-geometry (256 MiB + 64 KiB IPA)
constexpr uint32_t kWifiDmaSize    = 0x00800000u;   // 8 MiB (2048 pages, 4 x L3 page tables)
constexpr uint32_t kWifiPtPages    = 6u;            // L1 + L2 + 4 x L3 = 24 KiB
constexpr uint32_t kWifiPhyOff     = 0x00080000u;   // IOVA 0xb0080000 (max 320 KiB -> 0xb00cffff)
constexpr uint32_t kWifiAuxOff     = 0x000d0000u;   // IOVA 0xb00d0000 (max 320 KiB -> 0xb011ffff)
constexpr uint32_t kWifiCbar       = 0x00010000u;   // Stage-1, S1_BPSHCFG=0

void cleanDcacheRange(const void *p, uint32_t len) {
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~63ULL;
    uintptr_t e = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < e; a += 64u) __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    __asm__ volatile("dsb sy" : : : "memory");
}

struct WifiSmmuState {
    Window smmu;
    IOBufferMemoryDescriptor *ptDesc = nullptr;
    IOBufferMemoryDescriptor *dmaDesc = nullptr;
    uint8_t *ptVa = nullptr, *dmaVa = nullptr;
    uint64_t ptPa = 0, cbOff = 0;
    uint32_t bank = 0, smrIdx = 0, dlSmrIdx = 0, page = 0, npage = 0, nsmr = 0, ncb = 0;
    bool live = false;
};
WifiSmmuState gWifiSmmu;

bool wifiSmmuBankFree(volatile uint8_t *base, uint32_t nsmr, uint32_t page, uint32_t npage, uint32_t b) {
    if (b == 0u || b == 3u || b == 7u || b == 79u) return false; // never touch UFS(0)/DPU(3)/Audio(7)/Touch(79)
    for (uint32_t i = 0; i < nsmr && i < 128u; ++i) {
        uint32_t smr = mmioRd32(base, 0x800u + 4u * i);
        if (!(smr >> 31)) continue;
        uint32_t s2cr = mmioRd32(base, 0xc00u + 4u * i);
        if (((s2cr >> 16) & 3u) == 0u && (s2cr & 0xffu) == b) return false;
    }
    uint64_t cbOff = static_cast<uint64_t>(npage + b) * page;
    if (mmioRd32(base, cbOff + 0x00u) & 1u) return false;
    return true;
}

bool ensureWifiSmmu() {
    if (gWifiSmmu.live) return true;
    if (!gWifiSmmu.smmu.open(kSmmuPhys, kSmmuSize)) {
        sm8845_usbcon_printf("[s6] wifi smmu: map 0x15000000 failed\r\n");
        return false;
    }
    uint32_t id0 = mmioRd32(gWifiSmmu.smmu.va, 0x20u);
    uint32_t id1 = mmioRd32(gWifiSmmu.smmu.va, 0x24u);
    if (id0 == 0xffffffffu || id1 == 0xffffffffu) {
        sm8845_usbcon_printf("[s6] wifi smmu: REFUSED (all-ones IDR)\r\n");
        return false;
    }
    gWifiSmmu.nsmr  = id0 & 0xffu;
    gWifiSmmu.ncb   = id1 & 0xffu;
    gWifiSmmu.page  = (id1 >> 31) ? 0x10000u : 0x1000u;
    gWifiSmmu.npage = 1u << (((id1 >> 28) & 7u) + 1u);

    uint32_t bank = 0;
    for (int b = static_cast<int>(gWifiSmmu.ncb) - 2; b >= 8; --b) {
        if (wifiSmmuBankFree(gWifiSmmu.smmu.va, gWifiSmmu.nsmr, gWifiSmmu.page, gWifiSmmu.npage, static_cast<uint32_t>(b))) {
            bank = static_cast<uint32_t>(b);
            break;
        }
    }
    if (!bank) {
        sm8845_usbcon_printf("[s6] wifi smmu: no free CB\r\n");
        return false;
    }
    gWifiSmmu.bank = bank;
    gWifiSmmu.cbOff = static_cast<uint64_t>(gWifiSmmu.npage + bank) * gWifiSmmu.page;

    if (!gWifiSmmu.ptDesc) {
        gWifiSmmu.ptDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            kWifiPtPages * 0x1000u, 0x000000ffffffffffULL);
        if (!gWifiSmmu.ptDesc || gWifiSmmu.ptDesc->prepare() != kIOReturnSuccess) return false;
        gWifiSmmu.ptVa = static_cast<uint8_t *>(gWifiSmmu.ptDesc->getBytesNoCopy());
        IOByteCount segLen = 0;
        gWifiSmmu.ptPa = gWifiSmmu.ptDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (!gWifiSmmu.ptVa || !gWifiSmmu.ptPa || segLen < kWifiPtPages * 0x1000u) return false;
    }
    if (!gWifiSmmu.dmaDesc) {
        gWifiSmmu.dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut),
            kWifiDmaSize, 0x000000ffffffffffULL);
        if (!gWifiSmmu.dmaDesc || gWifiSmmu.dmaDesc->prepare() != kIOReturnSuccess) return false;
        gWifiSmmu.dmaVa = static_cast<uint8_t *>(gWifiSmmu.dmaDesc->getBytesNoCopy());
    }
    bzero(gWifiSmmu.ptVa, kWifiPtPages * 0x1000u);
    bzero(gWifiSmmu.dmaVa, kWifiDmaSize);
    uint64_t *l1 = reinterpret_cast<uint64_t *>(gWifiSmmu.ptVa + 0x0000u);
    uint64_t *l2 = reinterpret_cast<uint64_t *>(gWifiSmmu.ptVa + 0x1000u);
    uint64_t pa1 = gWifiSmmu.ptPa, pa2 = gWifiSmmu.ptPa + 0x1000ULL;
    l1[(kWifiIovaBase >> 30) & 0x1ffu] = pa2 | 3ULL;
    const uint32_t l2BaseIdx = static_cast<uint32_t>((kWifiIovaBase >> 21) & 0x1ffu);
    const uint32_t nL3 = kWifiDmaSize / 0x200000u; // 3 x 2 MiB = 6 MiB
    for (uint32_t t = 0; t < nL3; ++t) {
        l2[l2BaseIdx + t] = (gWifiSmmu.ptPa + (2ULL + t) * 0x1000ULL) | 3ULL;
    }
    // Page 0: map IOVA 0xb0000000 -> PA 0x17010000 (Device-nGnRE, AttrIndx=2) so MSI doorbell IOVA 0xb0000040 -> PA 0x17010040
    // matches live.dts qcom,wcn7750 reg = <0x17010040> ("msi_addr") & stock icnss2 ipc-logging-initial.txt:179.
    uint64_t *l3All = reinterpret_cast<uint64_t *>(gWifiSmmu.ptVa + 0x2000u);
    l3All[0] =
        (0x17010000ULL & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (1ULL << 6) | (2ULL << 2) | (1ULL << 11) | (3ULL << 53);
    for (uint32_t i = 1u; i < kWifiDmaSize / 4096u; ++i) {
        IOByteCount seg = 0;
        uint64_t pa = gWifiSmmu.dmaDesc->getPhysicalSegment(static_cast<IOByteCount>(i) * 4096u, &seg, kIOMemoryMapperNone);
        // Page | AF | ISH | RW unpriv | AttrIndx=1 (WB 0xff, dma-coherent) | nG | UXN+PXN
        l3All[i] =
            (pa & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | (1ULL << 2) | (1ULL << 11) | (3ULL << 53);
    }
    cleanDcacheRange(gWifiSmmu.ptVa, kWifiPtPages * 0x1000u);
    cleanDcacheRange(gWifiSmmu.dmaVa, kWifiDmaSize);

    // Program CB (Stage-1, VA64, 40-bit PASIZE, 32-bit T0SZ) & verify CBAR readback
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.page + 0x800u + 4u * bank, 1u);
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.page + 4u * bank, kWifiCbar);
    uint32_t gotCbar = mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.page + 4u * bank);
    if (gotCbar != kWifiCbar) {
        sm8845_usbcon_printf("[s6] wifi smmu: CB%u CBAR readback 0x%08x != 0x%08x\r\n", bank, gotCbar, kWifiCbar);
        return false;
    }
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x10u, 2u | (7u << 15)); // TCR2: PASIZE 40-bit + SEP=7 (UPSTREAM, required for IOVA >= 0x80000000!)
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x20u, static_cast<uint32_t>(pa1));
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x24u, static_cast<uint32_t>(pa1 >> 32) | (bank << 16));
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x30u, (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u);
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x38u, 0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24));
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x3cu, 0u);
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x610u, bank); // TLBIASID
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x7f0u, 0u);   // TLBSYNC
    for (unsigned t = 0; t < 200u && (mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x7f4u) & 1u); ++t) IODelay(1);
    uint32_t staleFsr = mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x58u);
    if (staleFsr) mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x58u, staleFsr);
    mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x00u, (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | 1u);

    // Program 2 free SMRs (>=1, never SMR[0]!) sharing CB78 (live.dts icnss2_direct_link_iommu_group0 phandle 0x774):
    //   1) qcom,wcn7750          iommus = <0x23 0x1400 0x01> -> SMR = 0x80011400
    //   2) qcom,icnss-direct-link iommus = <0x23 0x100f 0x00> -> SMR = 0x8000100f
    auto bindSmr = [&](uint32_t wantSmr, uint32_t *outIdx) -> bool {
        uint32_t lim = gWifiSmmu.nsmr < 128u ? gWifiSmmu.nsmr : 128u;
        for (uint32_t at = 1u; at < lim; ++at) {
            uint32_t f0 = mmioRd32(gWifiSmmu.smmu.va, 0x800u + 4u * at);
            if (f0 >> 31) continue;
            uint32_t s0 = mmioRd32(gWifiSmmu.smmu.va, 0xc00u + 4u * at);
            mmioWr32(gWifiSmmu.smmu.va, 0xc00u + 4u * at, bank); // TYPE=0 TRANSLATE, CBNDX=bank
            mmioWr32(gWifiSmmu.smmu.va, 0x800u + 4u * at, wantSmr);
            if (mmioRd32(gWifiSmmu.smmu.va, 0x800u + 4u * at) == wantSmr) {
                *outIdx = at;
                return true;
            }
            mmioWr32(gWifiSmmu.smmu.va, 0x800u + 4u * at, f0);
            mmioWr32(gWifiSmmu.smmu.va, 0xc00u + 4u * at, s0);
        }
        return false;
    };
    const uint32_t wantSmr   = (1u << 31) | (0x01u << 16) | 0x1400u;
    const uint32_t wantDlSmr = (1u << 31) | 0x100fu;
    if (!bindSmr(wantSmr, &gWifiSmmu.smrIdx)) {
        mmioWr32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x00u, 0u);
        sm8845_usbcon_printf("[s6] wifi smmu: no free SMR accepted SID 0x1400/0x01\r\n");
        return false;
    }
    bool dlBound = bindSmr(wantDlSmr, &gWifiSmmu.dlSmrIdx);
    gWifiSmmu.live = true;
    sm8845_usbcon_printf("[s6] wifi smmu UP: CB%u SMR[%u]=0x%08x DL_SMR[%u]=%s(0x%08x) MSI=0xb0000040->0x17010040 TCR2=0x%x FSR=0x%x\r\n",
                         bank, gWifiSmmu.smrIdx, wantSmr,
                         dlBound ? gWifiSmmu.dlSmrIdx : 0u, dlBound ? "OK" : "FAIL", wantDlSmr,
                         mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x10u),
                         mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x58u));
    return true;
}

void wifiSmmuDumpFsr(const char *tag) {
    if (!gWifiSmmu.live || !gWifiSmmu.smmu.va) return;
    uint32_t fsr = mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x58u);
    uint64_t far = static_cast<uint64_t>(mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x60u)) |
                   (static_cast<uint64_t>(mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x64u)) << 32);
    uint32_t gfsr   = mmioRd32(gWifiSmmu.smmu.va, 0x48u);
    uint32_t gfsyn0 = mmioRd32(gWifiSmmu.smmu.va, 0x50u);
    uint32_t gfsyn1 = mmioRd32(gWifiSmmu.smmu.va, 0x54u);
    uint32_t gfsyn2 = mmioRd32(gWifiSmmu.smmu.va, 0x58u);
    sm8845_usbcon_printf("[s6] wifi smmu (%s): CB%u FSR=0x%x FAR=0x%llx | GFSR=0x%x SYN0=0x%x SYN1=0x%x(sid=0x%x) SYN2=0x%x\r\n",
                         tag, gWifiSmmu.bank, fsr, (unsigned long long)far,
                         gfsr, gfsyn0, gfsyn1, gfsyn1 & 0xffffu, gfsyn2);
}

bool wifiLoadUcodeDma(const char *path, uint32_t dmaOff, uint32_t maxLen, uint32_t *outSize) {
    uint8_t *buf = nullptr;
    uint32_t sz = 0;
    char partUsed[32];
    int rc = opd2515_fw_read_slot_file("modem", path, &buf, &sz, partUsed, sizeof(partUsed));
    if (rc != 0 || !buf || !sz || sz > maxLen) {
        sm8845_usbcon_printf("[s6] Wi-Fi ucode %s:%s load failed rc=%d sz=%u max=%u\r\n",
                             partUsed[0] ? partUsed : "modem", path, rc, sz, maxLen);
        if (buf) opd2515_fw_free_buf(buf, sz);
        return false;
    }
    memcpy(gWifiSmmu.dmaVa + dmaOff, buf, sz);
    cleanDcacheRange(gWifiSmmu.dmaVa + dmaOff, sz);
    opd2515_fw_free_buf(buf, sz);
    *outSize = sz;
    sm8845_usbcon_printf("[s6] Wi-Fi ucode %s:%s staged at IOVA 0x%llx (%u B)\r\n",
                         partUsed, path, (unsigned long long)(kWifiIovaBase + dmaOff), sz);
    return true;
}

void wifiStepVregOnly(bool on) {
    // Stock OPD2515 PMIC5 VRM truth (live.dts qcom,wcn7750 + regulator_summary.txt + rpmh_regulator.txt):
    //   PMIC5 modes are 4=LPM, 7=HPM (5 was an invalid legacy PMIC4 AUTO value!).
    //   S2D_E0 (vdd-cx-mx) & S4D_E0 (vdd-1.8-xo) have no qcom,supported-modes -> mode=0 (omit +0x8 write).
    //   S4F_E0 (vdd-1.3-rfa, shared with UFS vccq-parent & BT), L2D_E0, L3D_E0 -> PMIC5 HPM (mode=7).
    if (on) {
        (void)opd2515_rpmh_vrm_vote_client("S2D_E0", OPD_VRM_CLIENT_WIFI,  864u, 0u, 1);
        (void)opd2515_rpmh_vrm_vote_client("S4D_E0", OPD_VRM_CLIENT_WIFI, 1840u, 0u, 1);
        (void)opd2515_rpmh_vrm_vote_client("S4F_E0", OPD_VRM_CLIENT_WIFI, 1256u, 7u, 1);
        (void)opd2515_rpmh_vrm_vote_client("L2D_E0", OPD_VRM_CLIENT_WIFI, 1800u, 7u, 1);
        (void)opd2515_rpmh_vrm_vote_client("L3D_E0", OPD_VRM_CLIENT_WIFI, 1200u, 7u, 1);
        sm8845_usbcon_printf("[s6] Wi-Fi 5x VRM rails -> ON (max-aggregated, PMIC5 HPM=7 on S4F/L2D/L3D)\r\n");
    } else {
        // Never send raw un-refcounted en=0 on UFS/BT-shared rails (S4F_E0 = UFS vccq-parent!).
        sm8845_usbcon_printf("[s6] Wi-Fi 5x VRM rails -> OFF skipped (shared w/ UFS/BT)\r\n");
    }
}

bool wifiStepPower(bool on) {
    int en = on ? 1 : 0;
    wifiStepVregOnly(on);
    (void)opd2515_rpmh_clk_vote_client("rfclka1", OPD_CLK_CLIENT_WIFI, en);
    // Stock Android TLMM pinmux (capture/groundtruth/peripherals/gpio_ufs_wakeup.txt & live.dts):
    //   GPIO 16 (wlan_en):  fn=0, oe=1, out=on, drv=4(10mA), pull=0(no_pull)
    //   GPIO 18 (sw_ctrl):  fn=1(wcn_sw_ctrl), oe=0, drv=0(2mA), pull=1(pull_down)
    //   GPIO 95 (host_sol): fn=0, oe=1, out=0, drv=4(10mA), pull=0(no_pull)
    Window pinW;
    if (on) {
        if (pinW.open(kTlmmPhys + 18ULL * 0x1000ULL, 0x1000)) {
            uint32_t ctl = (mmioRd32(pinW.va, 0x00u) & ~0x3ffu) | (1u << 2) | 1u;
            if (ctl & (1u << 11)) ctl |= (1u << 12);
            mmioWr32(pinW.va, 0x00u, ctl);
            pinW.close();
        }
        if (pinW.open(kTlmmPhys + 95ULL * 0x1000ULL, 0x1000)) {
            uint32_t ctl = (mmioRd32(pinW.va, 0x00u) & ~0x3ffu) | (4u << 6) | (1u << 9);
            if (ctl & (1u << 11)) ctl |= (1u << 12);
            mmioWr32(pinW.va, 0x04u, 0u);
            mmioWr32(pinW.va, 0x00u, ctl);
            pinW.close();
        }
    }
    if (pinW.open(kTlmmPhys + 16ULL * 0x1000ULL, 0x1000)) {
        uint32_t ctl = (mmioRd32(pinW.va, 0x00u) & ~0x3ffu) | (4u << 6) | (1u << 9);
        if (ctl & (1u << 11)) ctl |= (1u << 12);
        mmioWr32(pinW.va, 0x04u, on ? 2u : 0u);
        mmioWr32(pinW.va, 0x00u, ctl);
        IOSleep(10);
        pinW.close();
    }
    if (!on) return true;
    opd2515_wpss_qrtr_set_cb(wifiQrtrRxCb);
    if (opd2515_wpss_trigger_boot() != 0) {
        sm8845_usbcon_printf("[s6] Wi-Fi power: WPSS boot failed\r\n");
        return false;
    }
    return true;
}

bool wifiStepInd(uint32_t node, uint32_t port, uint16_t &txn) {
    // Exact stock icnss2.ko wlfw_ind_register_send_sync_msg for device_id==0x7750 (0x14038..0x140e8)
    uint8_t tlvs[96];
    uint8_t *p = tlvs;
    p = putTlvU8(p,  0x10u, 1u);           // fw_ready_enable
    p = putTlvU8(p,  0x14u, 1u);           // pin_connect_result_enable
    p = putTlvU32(p, 0x15u, 0x4b4e454cu);  // client_id ('KNEL')
    p = putTlvU8(p,  0x18u, 1u);           // fw_init_done_enable
    p = putTlvU8(p,  0x1bu, 1u);           // cal_done_enable
    p = putTlvU8(p,  0x1cu, 1u);           // qdss_trace_req_mem_enable
    p = putTlvU8(p,  0x1du, 1u);           // qdss_trace_save_enable
    p = putTlvU8(p,  0x1eu, 1u);           // qdss_trace_free_enable
    p = putTlvU8(p,  0x1fu, 1u);           // respond_get_info_enable
    p = putTlvU8(p,  0x23u, 1u);           // xo_cal_enable / 0x7750 ind
    p = putTlvU8(p,  0x25u, 1u);           // 0x7750 ind
    return sendQmiWlfwSync(node, port, txn++, 0x0020u, tlvs, static_cast<uint16_t>(p - tlvs), "IND_REGISTER(0x20/7750)");
}

bool wifiStepHcap(uint32_t node, uint32_t port, uint16_t &txn, bool wcn7750Full = true) {
    // Exact stock icnss2.ko wlfw_host_cap_send_sync + icnss_populate_gpio_config (0x1a0c0..0x1a800)
    uint8_t tlvs[320];
    uint8_t *p = tlvs;
    p = putTlvU32(p, 0x10u, 1u);          // num_clients = 1
    p = putTlvU8(p,  0x14u, 1u);          // bdf_support = 1
    p = putTlvU8(p,  0x1au, 0u);          // cal_done = 0
    // TLV 0x1f: ddr_range[3] (static array of 3 x {u64 start, u64 size} = 48 bytes)
    p[0] = 0x1fu; p[1] = 48u; p[2] = 0u; p += 3u;
    const uint64_t kDdrRanges[6] = {
        kWifiIovaBase, kWifiIovaWindow,   // [0]: SMMU S1 IOVA window (0xb0000000, 0x10010000)
        0xd6e00000ULL, 0x00c00000ULL,     // [1]: wlan_msa_region (12 MiB)
        0ULL,          0ULL,              // [2]: unused
    };
    for (unsigned i = 0; i < 6u; ++i) {
        for (unsigned b = 0; b < 8u; ++b) *p++ = static_cast<uint8_t>(kDdrRanges[i] >> (8u * b));
    }
    p = putTlvU32(p, 0x20u, 2u);          // host_build_type = 2
    if (wcn7750Full) {
        p = putTlvU8(p, 0x21u, 1u);
        p[0] = 0x22u; p[1] = 2u; p[2] = 0u; p[3] = 0u; p[4] = 0u; p += 5u;
        p = putTlvU8(p, 0x23u, 0u);
        p[0] = 0x24u; p[1] = 2u; p[2] = 0u; p[3] = 0x20u; p[4] = 0u; p += 5u;
        p = putTlvU8(p, 0x25u, 1u);
        // TLV 0x26: static array of 3 x 6B struct = 18B (MUST accompany TLV 0x25=1!)
        static const uint8_t kTlv26[18] = {
            0x00u, 0x01u, 0x00u, 0x00u, 0x01u, 0x00u,
            0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
            0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        };
        p[0] = 0x26u; p[1] = 18u; p[2] = 0u; p += 3u;
        memcpy(p, kTlv26, 18u); p += 18u;
    }
    p = putTlvU64(p, 0x27u, 1ULL << 6);   // feature_list = BIT(CNSS_AUX_UC_SUPPORT_V01=6)
    p = putTlvU32(p, 0x2cu, 8u);          // ddr_type = 8 (LPDDR5, live.dts)
    if (wcn7750Full) {
        // TLV 0x2d: gpio_num VAR_LEN U32 array (count=6: wlan_en=16, unused=0xffff, host_sol=95, dev_sol=17, sw_ctrl=18, unused=0xffff)
        static const uint32_t kGpioNums[6] = { 16u, 0xffffu, 95u, 17u, 18u, 0xffffu };
        p[0] = 0x2du; p[1] = 25u; p[2] = 0u; p[3] = 6u; p += 4u;
        for (unsigned i = 0; i < 6u; ++i) p = putLe32(p, kGpioNums[i]);
    }
    return sendQmiWlfwSync(node, port, txn++, 0x0034u, tlvs, static_cast<uint16_t>(p - tlvs),
                           wcn7750Full ? "HOST_CAP(0x34/7750)" : "HOST_CAP(0x34/plain)");
}

bool wifiStepQmpVoltage(uint32_t mv) {
    char msg[80];
    snprintf(msg, sizeof(msg), "{class: wlan_pdc, res: S2D0.v, upval: %u}", mv ? mv : 958u);
    int rc = opd2515_qmp_send(msg);
    sm8845_usbcon_printf("[s6] Wi-Fi AOSS QMP '%s' -> rc=%d\r\n", msg, rc);
    return rc == 0;
}

bool wifiStepM3(uint32_t node, uint32_t port, uint16_t &txn) {
    if (!ensureWifiSmmu()) return false;
    uint32_t phySz = 0;
    if (!wifiLoadUcodeDma("image/wcn7750/phy_ucode.elf", kWifiPhyOff, 0x50000u, &phySz)) return false;
    uint8_t tlvs[32];
    uint8_t *p = tlvs;
    p = putTlvU64(p, 0x01u, kWifiIovaBase + kWifiPhyOff);
    p = putTlvU32(p, 0x02u, phySz);
    return sendQmiWlfwSync(node, port, txn++, 0x003cu, tlvs, static_cast<uint16_t>(p - tlvs), "M3_INFO(phy_ucode)");
}

bool wifiStepAux(uint32_t node, uint32_t port, uint16_t &txn) {
    if (!ensureWifiSmmu()) return false;
    uint32_t auxSz = 0;
    if (!wifiLoadUcodeDma("image/wcn7750/aux_ucode.elf", kWifiAuxOff, 0x50000u, &auxSz)) return false;
    uint8_t tlvs[32];
    uint8_t *p = tlvs;
    p = putTlvU64(p, 0x01u, kWifiIovaBase + kWifiAuxOff);
    p = putTlvU32(p, 0x02u, auxSz);
    return sendQmiWlfwSync(node, port, txn++, 0x005au, tlvs, static_cast<uint16_t>(p - tlvs), "AUX_UC_INFO(aux_ucode)");
}

// Exact stock icnss2.ko icnss_wlfw_qdss_dnld_send_sync (QMI 0x0044) required on WCN7750 before FW_INIT_DONE_IND (0x38)!
bool wifiStepQdss(uint32_t node, uint32_t port, uint16_t &txn, uint32_t chunkMax = 3584u) {
    const char *path = "image/wcn7750/qdss_trace_config_perf_v1.cfg";
    uint8_t *buf = nullptr;
    uint32_t sz = 0;
    char partUsed[32];
    int rc = opd2515_fw_read_slot_file("modem", path, &buf, &sz, partUsed, sizeof(partUsed));
    if (rc != 0 || !buf || !sz) {
        sm8845_usbcon_printf("[s6] Wi-Fi QDSS open %s:%s failed rc=%d\r\n",
                             partUsed[0] ? partUsed : "modem", path, rc);
        return false;
    }
    if (chunkMax < 256u || chunkMax > 6144u) chunkMax = 3584u;
    uint8_t *tlvs = static_cast<uint8_t *>(IOMallocData(chunkMax + 64u));
    if (!tlvs) { opd2515_fw_free_buf(buf, sz); return false; }

    bool ok = true;
    uint32_t left = sz, off = 0, seg = 0;
    while (left > 0u) {
        uint32_t n = left < chunkMax ? left : chunkMax;
        uint8_t isEnd = (left <= chunkMax) ? 1u : 0u;
        uint8_t *p = tlvs;
        p = putTlvU32(p, 0x10u, left); // total_size = remaining bytes incl. this chunk (icnss_wlfw_qdss_dnld_send_sync)
        p = putTlvU32(p, 0x11u, seg);  // seg_id
        uint16_t dtlvLen = static_cast<uint16_t>(2u + n);
        p[0] = 0x12u; p[1] = static_cast<uint8_t>(dtlvLen); p[2] = static_cast<uint8_t>(dtlvLen >> 8);
        p[3] = static_cast<uint8_t>(n); p[4] = static_cast<uint8_t>(n >> 8);
        memcpy(p + 5u, buf + off, n);
        p += 5u + n;
        p = putTlvU8(p, 0x13u, isEnd); // end

        uint16_t qRes = 0, qErr = 0;
        if (!sendQmiWlfwSync(node, port, txn++, 0x0044u, tlvs, static_cast<uint16_t>(p - tlvs),
                             isEnd ? "QDSS_DNLD(end)" : "QDSS_DNLD(seg)", &qRes, &qErr)) {
            sm8845_usbcon_printf("[s6] Wi-Fi QDSS failed at seg=%u off=%u/%u res=%u err=%u\r\n",
                                 seg, off, sz, qRes, qErr);
            ok = false;
            break;
        }
        off += n; left -= n; seg++;
    }
    IOFreeData(tlvs, chunkMax + 64u);
    opd2515_fw_free_buf(buf, sz);
    if (ok) sm8845_usbcon_printf("[s6] Wi-Fi QDSS %s downloaded OK (%u B, %u segs)\r\n", path, sz, seg);
    return ok;
}

bool wifiStepSsr(uint32_t node, uint32_t port, uint16_t &txn, uint8_t level = 1u) {
    uint8_t tlvs[8];
    uint8_t *p = putTlvU8(tlvs, 0x10u, level); // wlfw_subsys_restart_level_req_msg_v01 (QMI 0x0055)
    return sendQmiWlfwSync(node, port, txn++, 0x0055u, tlvs, static_cast<uint16_t>(p - tlvs), "SUBSYS_RESTART_LEVEL(0x55)");
}

bool wifiStepCal(uint32_t node, uint32_t port, uint16_t &txn) {
    uint8_t tlvs[32];
    uint8_t *p = tlvs;
    p = putTlvU32(p, 0x01u, 7u); // QMI_WLFW_CALIBRATION_V01 = 7 (stock Android ipc_logging)
    p = putTlvU8(p,  0x10u, 0u);
    if (!sendQmiWlfwSync(node, port, txn++, 0x0022u, tlvs, static_cast<uint16_t>(p - tlvs), "WLAN_MODE(CAL=7)")) return false;
    // Exact stock Android ipc-logging-initial.txt:308: SUBSYS_RESTART_LEVEL(1) right after MODE(7) ACK!
    (void)wifiStepSsr(node, port, txn, 1u);
    // Stock Android calibration takes ~8.1s before PIN_CONNECT_RESULT + CAL_DONE(0x3E) + FW_READY(0x21).
    // Allow 16s of idle wait (draining queued indications does not burn idle budget).
    drainWifiInds(1600u, &gWifiFwReadyInd);
    sm8845_usbcon_printf("[s6] Wi-Fi post-CAL: calDone=%u fwReadyInd=%u\r\n",
                         gWifiCalDoneInd ? 1u : 0u, gWifiFwReadyInd ? 1u : 0u);
    return gWifiFwReadyInd && gWifiCalDoneInd;
}

bool wifiStepMac(uint32_t node, uint32_t port, uint16_t &txn, const uint8_t mac[6]) {
    uint8_t tlvs[16];
    tlvs[0] = 0x10u; tlvs[1] = 6u; tlvs[2] = 0u;
    memcpy(tlvs + 3u, mac, 6u);
    return sendQmiWlfwSync(node, port, txn++, 0x0033u, tlvs, 9u, "WLAN_MAC(0x33)");
}

bool wifiStepIni(uint32_t node, uint32_t port, uint16_t &txn, uint8_t fwLogMode) {
    uint8_t tlvs[16];
    uint8_t *p = tlvs;
    p = putTlvU8(p, 0x10u, fwLogMode); // enablefwlog (stock Android: 1)
    return sendQmiWlfwSync(node, port, txn++, 0x002fu, tlvs, static_cast<uint16_t>(p - tlvs), "WLAN_INI(0x2f)");
}

bool wifiStepCfg(uint32_t node, uint32_t port, uint16_t &txn, bool directLink = true, bool includeShadowV3 = true) {
    // Exact stock OPD2515 qca_cld3_wcn7750.ko:
    //   directLink=true (stock OPD2515 default, FW supports direct link + LPASS_DATA_MSG):
    //     target_ce_config_wlan_wcn7750_direct_link (9 pipes: Pipe0 nent=8, Pipe5 nent=16/256B)
    //     target_service_to_ce_map_wcn7750_direct_link (17 entries: 0x0001->4, 0x0700->0/5)
    //     shadow_reg_v3 (38 entries: 27 UMAC + 11 CE incl. CE5 0x01b8b400/0x01b8b40c)
    //   directLink=false (non-direct-link fallback): 9 pipes + 15 svcs + 36 shadow_reg_v3
    struct CePipe { uint32_t pipe, dir, nent, nbytes, flags; };
    struct CeSvc  { uint32_t svc, dir, pipe; };
    static const CePipe kPipesDl[9] = {
        { 0, 2,   8,  2048, 0 },
        { 1, 1,  32,  2048, 0 },
        { 2, 1,  32,  3520, 0 },
        { 3, 2,  32,  3520, 0 },
        { 4, 2, 256,   256, 8 },
        { 5, 1,  16,   256, 0 },
        { 6, 3,  32, 16384, 0 },
        { 7, 1,  32,  2048, 0 },
        { 8, 3,  32, 16384, 0 },
    };
    static const CePipe kPipesNoDl[9] = {
        { 0, 2,  32,  2048, 0 },
        { 1, 1,  32,  2048, 0 },
        { 2, 1,  32,  3520, 0 },
        { 3, 2,  32,  3520, 0 },
        { 4, 2, 256,   256, 8 },
        { 5, 1,   0,  2048, 0 },
        { 6, 3,  32, 16384, 0 },
        { 7, 1,  32,  2048, 0 },
        { 8, 3,  32, 16384, 0 },
    };
    static const CeSvc kSvcsDl[18] = {
        { 0x0104u, 2, 3 }, { 0x0104u, 1, 2 },
        { 0x0102u, 2, 3 }, { 0x0102u, 1, 2 },
        { 0x0101u, 2, 3 }, { 0x0101u, 1, 2 },
        { 0x0103u, 2, 3 }, { 0x0103u, 1, 2 },
        { 0x0100u, 2, 3 }, { 0x0100u, 1, 2 },
        { 0x0001u, 2, 4 }, { 0x0001u, 1, 2 },
        { 0x0300u, 2, 4 }, { 0x0300u, 1, 1 },
        { 0x0107u, 1, 7 },
        { 0x0700u, 2, 0 }, { 0x0700u, 1, 5 },
        { 0x0000u, 0, 0 }, // stock trailing sentinel (216 B = 18 entries, exact qrtr_13 Len:0x244)
    };
    static const CeSvc kSvcsNoDl[15] = {
        { 0x0104u, 2, 3 }, { 0x0104u, 1, 2 },
        { 0x0102u, 2, 3 }, { 0x0102u, 1, 2 },
        { 0x0101u, 2, 3 }, { 0x0101u, 1, 2 },
        { 0x0103u, 2, 3 }, { 0x0103u, 1, 2 },
        { 0x0100u, 2, 3 }, { 0x0100u, 1, 2 },
        { 0x0001u, 2, 0 }, { 0x0001u, 1, 2 },
        { 0x0300u, 2, 4 }, { 0x0300u, 1, 1 },
        { 0x0107u, 1, 7 },
    };
    static const uint32_t kShadowV3Dl[38] = {
        // hal_construct_srng_shadow_regs(hw_srng_table_7750): 27 SRNGs
        0x00a3b04cu, 0x00a3b054u, 0x00a3b05cu, 0x00a3b064u,
        0x00a3b06cu, 0x00a3b074u, 0x00a3b07cu, 0x00a3b084u,
        0x00a3b08cu, 0x00a3b028u, 0x00a3b020u, 0x00a3b0acu,
        0x00a46000u, 0x00a46008u, 0x00a46010u, 0x00a46018u, 0x00a46020u,
        0x00a370b8u, 0x00a37010u,
        0x00a370ccu, 0x00a370d4u, 0x00a370dcu, 0x00a370e4u,
        0x00a370ecu, 0x00a370f4u, 0x00a370fcu, 0x00a37104u,
        // ce_prepare_shadow_register_v3_cfg_srng(host_ce_config_wlan_wcn7750_direct_link): 11 CE SRNGs
        0x01b80400u, // CE_SRC[0]
        0x01b83400u, 0x01b8340cu, // CE_DST[1], CE_DST_ST[1]
        0x01b85400u, 0x01b8540cu, // CE_DST[2], CE_DST_ST[2]
        0x01b86400u, // CE_SRC[3]
        0x01b88400u, // CE_SRC[4]
        0x01b8b400u, 0x01b8b40cu, // CE_DST[5], CE_DST_ST[5] (direct_link!)
        0x01b8f400u, 0x01b8f40cu, // CE_DST[7], CE_DST_ST[7]
    };
    static const uint32_t kShadowV3NoDl[36] = {
        0x00a3b04cu, 0x00a3b054u, 0x00a3b05cu, 0x00a3b064u,
        0x00a3b06cu, 0x00a3b074u, 0x00a3b07cu, 0x00a3b084u,
        0x00a3b08cu, 0x00a3b028u, 0x00a3b020u, 0x00a3b0acu,
        0x00a46000u, 0x00a46008u, 0x00a46010u, 0x00a46018u, 0x00a46020u,
        0x00a370b8u, 0x00a37010u,
        0x00a370ccu, 0x00a370d4u, 0x00a370dcu, 0x00a370e4u,
        0x00a370ecu, 0x00a370f4u, 0x00a370fcu, 0x00a37104u,
        0x01b80400u,
        0x01b83400u, 0x01b8340cu,
        0x01b85400u, 0x01b8540cu,
        0x01b86400u,
        0x01b88400u,
        0x01b8f400u, 0x01b8f40cu,
    };
    const CePipe *pipes = directLink ? kPipesDl : kPipesNoDl;
    const CeSvc  *svcs  = directLink ? kSvcsDl  : kSvcsNoDl;
    const uint32_t nSvc = directLink ? 18u : 15u;
    const uint32_t *shd = directLink ? kShadowV3Dl : kShadowV3NoDl;
    const uint32_t nShd = directLink ? 38u : 36u;

    uint8_t tlvs[768];
    uint8_t *p = tlvs;
    // TLV 0x10: host_version "5.2.1.144V" (10 chars, stock Android icnss2)
    static const char kVer[] = "5.2.1.144V";
    p[0] = 0x10u; p[1] = 10u; p[2] = 0u; p += 3u;
    memcpy(p, kVer, 10u); p += 10u;
    // TLV 0x11: tgt_cfg (u8 count=9 + 9*20B = 181B)
    p[0] = 0x11u; p[1] = 181u; p[2] = 0u; p[3] = 9u; p += 4u;
    for (unsigned i = 0; i < 9u; ++i) {
        p = putLe32(p, pipes[i].pipe); p = putLe32(p, pipes[i].dir);
        p = putLe32(p, pipes[i].nent); p = putLe32(p, pipes[i].nbytes); p = putLe32(p, pipes[i].flags);
    }
    // TLV 0x12: svc_cfg (u8 count + nSvc*12B)
    uint16_t svcLen = static_cast<uint16_t>(1u + nSvc * 12u);
    p[0] = 0x12u; p[1] = static_cast<uint8_t>(svcLen); p[2] = static_cast<uint8_t>(svcLen >> 8);
    p[3] = static_cast<uint8_t>(nSvc); p += 4u;
    for (unsigned i = 0; i < nSvc; ++i) {
        p = putLe32(p, svcs[i].svc); p = putLe32(p, svcs[i].dir); p = putLe32(p, svcs[i].pipe);
    }
    if (includeShadowV3) {
        // TLV 0x17: shadow_reg_v3_cfg (u8 count + nShd*4B)
        uint16_t shdLen = static_cast<uint16_t>(1u + nShd * 4u);
        p[0] = 0x17u; p[1] = static_cast<uint8_t>(shdLen); p[2] = static_cast<uint8_t>(shdLen >> 8);
        p[3] = static_cast<uint8_t>(nShd); p += 4u;
        for (unsigned i = 0; i < nShd; ++i) p = putLe32(p, shd[i]);
    }
    const char *lbl = directLink ? (includeShadowV3 ? "WLAN_CFG(dl+38)" : "WLAN_CFG(dl/nov3)")
                                 : (includeShadowV3 ? "WLAN_CFG(nodl+36)" : "WLAN_CFG(nodl/nov3)");
    return sendQmiWlfwSync(node, port, txn++, 0x0023u, tlvs, static_cast<uint16_t>(p - tlvs), lbl);
}

bool wifiStepMode(uint32_t node, uint32_t port, uint16_t &txn, uint32_t mode) {
    uint8_t tlvs[32];
    uint8_t *p = tlvs;
    p = putTlvU32(p, 0x01u, mode);
    p = putTlvU8(p,  0x10u, 0u);
    char lbl[32];
    snprintf(lbl, sizeof(lbl), "WLAN_MODE(%u)", mode);
    bool ok = sendQmiWlfwSync(node, port, txn++, 0x0022u, tlvs, static_cast<uint16_t>(p - tlvs), lbl);
    if (ok) gWifiInMission = (mode == 0u);
    return ok;
}

bool wifiStepWake(uint32_t node, uint32_t port, uint16_t &txn, uint32_t enable) {
    uint8_t tlvs[16];
    uint8_t *p = putTlvU32(tlvs, 0x10u, enable ? 1u : 0u); // wlfw_soc_wake_req_msg_v01_ei (QMI 0x004F)
    return sendQmiWlfwSync(node, port, txn++, 0x004fu, tlvs, static_cast<uint16_t>(p - tlvs),
                           enable ? "SOC_WAKE(1)" : "SOC_WAKE(0)");
}

void wifiStepBarReadOnly(const char *tag = "mission", uint32_t customOff = 0xffffffffu) {
    if (!gWifiInMission) {
        sm8845_usbcon_printf("[s6] Wi-Fi BAR read REFUSED: not in MISSION mode (safety guardrail)\r\n");
        return;
    }
    if (!gWifiBarAddr || gWifiBarSize < 0x180000u) {
        sm8845_usbcon_printf("[s6] Wi-Fi BAR read REFUSED: BAR addr=0x%llx size=0x%x invalid\r\n",
                             (unsigned long long)gWifiBarAddr, gWifiBarSize);
        return;
    }
    // Exact WCN7750 windowed BAR offsets from qca_cld3_wcn7750.ko hal_get_window_address_7750 + hw_srng_table_7750:
    //   Window 0x37 -> BAR+0x100000 (0x01b80000..0x01bfffff: CE0..CE11)
    //   Window 0x14 -> BAR+0x080000 (0x00a00000..0x00a7ffff: UMAC/REO/WBM/TCL)
    Window bar;
    if (bar.open(gWifiBarAddr, gWifiBarSize, true)) {
        if (customOff != 0xffffffffu) {
            customOff &= ~3u;
            if (customOff + 16u > gWifiBarSize) {
                sm8845_usbcon_printf("[s6] Wi-Fi BAR+0x%x out of bounds (size=0x%x)\r\n", customOff, gWifiBarSize);
            } else {
                sm8845_usbcon_printf("[s6] Wi-Fi BAR(0x%llx)+0x%06x: %08x %08x %08x %08x\r\n",
                                     (unsigned long long)gWifiBarAddr, customOff,
                                     mmioRd32(bar.va, customOff + 0u), mmioRd32(bar.va, customOff + 4u),
                                     mmioRd32(bar.va, customOff + 8u), mmioRd32(bar.va, customOff + 12u));
            }
            bar.close();
            return;
        }
        sm8845_usbcon_printf("[s6] Wi-Fi MISSION BAR(0x%llx) RO probe [%s] (7 WCN7750-verified regs):\r\n",
                             (unsigned long long)gWifiBarAddr, tag);
        sm8845_usbcon_printf("[s6]   CE0(100000)=0x%08x CE0+8(100008)=0x%08x CE0_HP(100400)=0x%08x CE1_DST(103000)=0x%08x\r\n",
                             mmioRd32(bar.va, 0x100000u), mmioRd32(bar.va, 0x100008u),
                             mmioRd32(bar.va, 0x100400u), mmioRd32(bar.va, 0x103000u));
        sm8845_usbcon_printf("[s6]   CE1_ST(103058)=0x%08x REO_DST0(0b8500)=0x%08x WBM(0b4d3c)=0x%08x\r\n",
                             mmioRd32(bar.va, 0x103058u), mmioRd32(bar.va, 0x0b8500u),
                             mmioRd32(bar.va, 0x0b4d3cu));
        bar.close();
    }
}

void runWifiMissionProbe() {
    uint32_t mode = __atomic_load_n(&gWifiMissionMode, __ATOMIC_ACQUIRE);
    sm8845_usbcon_printf("\r\n[s6] === Stage-6b WCN7750 Wi-Fi Stock-Truth Sequence (%s) ===\r\n",
                         mode == 1u ? "bin+cal" : (mode == 2u ? "elf-nocal" : "elf+qmp+cal+vregcyc+ini+cfg+mission+smp2p"));
    gWifiBoardId = 0xffu; gWifiVoltageMv = 958u;
    gWifiBarAddr = 0; gWifiBarSize = 0; gWifiInMission = false;
    memset(&gWifiS6Diag, 0, sizeof(gWifiS6Diag));
    opd2515_wifi_reset_state();
    gWifiFwMemReady = false; gWifiFwInitDone = false; gWifiFwReadyInd = false; gWifiCalDoneInd = false;
    wifiClearQmiRing();

    if (!ensureWifiSmmu()) return;
    if (!wifiStepPower(true)) return;
    uint32_t node = 0, port = 0, inst = 0;
    if (opd2515_wpss_get_wlfw(&node, &port, &inst) != 0) return;

    uint16_t &txn = gWifiStepTxn;
    if (!wifiStepInd(node, port, txn)) return;
    if (!wifiStepHcap(node, port, txn)) return;
    if (!sendQmiWlfwSync(node, port, txn++, 0x0024u, nullptr, 0u, "CAP_REQ(0x24)")) return;
    bool qmpOk = wifiStepQmpVoltage(gWifiVoltageMv);
    if (!qmpOk) {
        IOSleep(50);
        qmpOk = wifiStepQmpVoltage(gWifiVoltageMv);
    }
    if (qmpOk) gWifiS6Diag.healthBits |= OPD_WHEALTH_QMP_OK;
    else       sm8845_usbcon_printf("[s6] WARNING: Wi-Fi QMP voltage update failed after retry\r\n");
    if (!sendQmiWlfwSync(node, port, txn++, 0x004cu, nullptr, 0u, "DEVICE_INFO(0x4c)")) return;
    drainWifiInds(50u, &gWifiFwMemReady);

    // Exact stock Android OPD2515 download order:
    //   /odm/etc/wifi/wcn7750/regdb.bin (type=4) -> /odm/etc/wifi/wcn7750/bdwlan.elf (type=1)
    //   -> M3(phy_ucode) -> AUX(aux_ucode) -> QDSS(0x44).
    // Prefer SHA-pinned ODM blobs (OPD2515 PCB FEM/LNA/antenna switch); fall back to active modem_<slot> if absent.
    bool regdbOk = false;
    if (mode != 1u && opd2515_wifi_regdb_size > 0u) {
        regdbOk = wifiDownloadBdfBuf(node, port, txn, "odm:wcn7750/regdb.bin",
                                     opd2515_wifi_regdb_image, static_cast<uint32_t>(opd2515_wifi_regdb_size),
                                     gWifiBoardId, 4u);
    } else {
        regdbOk = wifiDownloadBdfFile(node, port, txn, "image/wcn7750/regdb.bin", gWifiBoardId, 4u);
    }
    if (regdbOk) gWifiS6Diag.healthBits |= OPD_WHEALTH_REGDB_OK;
    else         sm8845_usbcon_printf("[s6] WARNING: Wi-Fi regdb.bin download failed\r\n");
    if (mode != 1u && opd2515_wifi_bdwlan_size > 0u) {
        if (!wifiDownloadBdfBuf(node, port, txn, "odm:wcn7750/bdwlan.elf",
                                opd2515_wifi_bdwlan_image, static_cast<uint32_t>(opd2515_wifi_bdwlan_size),
                                gWifiBoardId, 1u)) return;
    } else {
        const char *bdfPath = (mode == 1u) ? "image/wcn7750/bdwlan.bin" : "image/wcn7750/bdwlan.e01";
        if (!wifiDownloadBdfFile(node, port, txn, bdfPath, gWifiBoardId, 0u)) return;
    }
    if (!wifiStepM3(node, port, txn))   sm8845_usbcon_printf("[s6] WARNING: Wi-Fi M3_INFO failed\r\n");
    if (!wifiStepAux(node, port, txn))  sm8845_usbcon_printf("[s6] WARNING: Wi-Fi AUX_UC_INFO failed\r\n");
    if (!wifiStepQdss(node, port, txn)) sm8845_usbcon_printf("[s6] WARNING: Wi-Fi QDSS_DNLD failed\r\n");

    drainWifiInds(800u, &gWifiFwInitDone);
    gWifiS6Diag.fwInitDone = gWifiFwInitDone ? 1u : 0u;
    if (gWifiFwInitDone) gWifiS6Diag.healthBits |= OPD_WHEALTH_FW_INIT_DONE;
    wifiSmmuDumpFsr("post-ucode");
    sm8845_usbcon_printf("[s6] Wi-Fi post-ucode: fwMemReady=%u fwInitDone=%u fwReadyInd=%u calDone=%u bar=0x%llx(0x%x)\r\n",
                         gWifiFwMemReady ? 1u : 0u, gWifiFwInitDone ? 1u : 0u,
                         gWifiFwReadyInd ? 1u : 0u, gWifiCalDoneInd ? 1u : 0u,
                         (unsigned long long)gWifiBarAddr, gWifiBarSize);
    if (!gWifiFwInitDone) {
        sm8845_usbcon_printf("[s6] ERROR: Wi-Fi FW_INIT_DONE(0x38) timed out; aborting before MISSION\r\n");
        return;
    }

    // Cold-boot calibration (mode=7) unless explicitly skipped (mode==2)
    bool calOk = (mode == 2u);
    if (mode != 2u) {
        calOk = wifiStepCal(node, port, txn);
    }
    gWifiS6Diag.calDone = gWifiCalDoneInd ? 1u : 0u;
    gWifiS6Diag.fwReadyInd = gWifiFwReadyInd ? 1u : 0u;
    if (calOk) {
        gWifiS6Diag.healthBits |= OPD_WHEALTH_CAL_OK;
    } else {
        sm8845_usbcon_printf("[s6] ERROR: Wi-Fi CAL=7 failed (calDone=%u fwReady=%u); aborting before MISSION\r\n",
                             gWifiCalDoneInd ? 1u : 0u, gWifiFwReadyInd ? 1u : 0u);
        return;
    }
    // Post-CAL WLAN_MAC(0x33) + re-affirm PMIC5 HPM rails without cutting UFS/BT-shared S4F_E0.
    static const uint8_t kDefaultMac[6] = { 0x02u, 0x25u, 0x15u, 0x77u, 0x50u, 0x01u };
    bool macOk = wifiStepMac(node, port, txn, kDefaultMac);
    if (macOk) {
        gWifiS6Diag.healthBits |= OPD_WHEALTH_MAC_QMI_OK;
    } else {
        sm8845_usbcon_printf("[s6] ERROR: Wi-Fi WLAN_MAC(0x33) failed; aborting before MISSION\r\n");
        return;
    }
    wifiStepVregOnly(true);
    IOSleep(10);

    if (!wifiStepIni(node, port, txn, 1u)) sm8845_usbcon_printf("[s6] WARNING: Wi-Fi WLAN_INI(0x2f) failed\r\n");
    if (!wifiStepCfg(node, port, txn)) return;
    if (wifiStepMode(node, port, txn, 0u)) {
        // NOTE: Stock icnss2.ko NEVER sends QMI SOC_WAKE (0x004f) on WCN7750 (zero callers in icnss2.ko);
        // Boot #74 proved WLAN_MODE(0) returned res=0 err=0 and sending QMI 0x004f crashed WPSS!
        // SMP2P 'wlan_soc_wake' is sent AFTER WMI_READY (matching stock ipc-logging-initial.txt:752-783).
        IOSleep(100);
        wifiSmmuDumpFsr("post-mode0");
        opd2515_wpss_smp2p_dump();
        if (opd2515_wpss_is_fatal()) {
            gWifiInMission = false;
            sm8845_usbcon_printf("[s6] WPSS fatal detected post-MODE(0) (without QMI 0x4f!)\r\n");
            opd2515_wpss_dump_crash_reason();
            return;
        }
        wifiStepBarReadOnly("post-mode0");
        sm8845_usbcon_printf("[s6] Wi-Fi MISSION ready (BAR live, WPSS healthy)\r\n");
    } else {
        wifiSmmuDumpFsr("post-mode0-fail");
        opd2515_wpss_dump_crash_reason();
    }
}

static bool parseDecStep(const char **pp, uint32_t *out) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    uint32_t v = 0; bool any = false;
    while (*p >= '0' && *p <= '9') { v = v * 10u + static_cast<uint32_t>(*p - '0'); p++; any = true; }
    *pp = p;
    if (any) *out = v;
    return any;
}

void runWifiStepCmd() {
    const char *s = gWifiStepArg;
    while (*s == ' ') s++;
    sm8845_usbcon_printf("\r\n[s6] wifi step: '%s'\r\n", s);
    if (strcmp(s, "smmu") == 0) { (void)ensureWifiSmmu(); wifiSmmuDumpFsr("step"); return; }
    if (strcmp(s, "smem") == 0) { opd2515_wpss_dump_crash_reason(); wifiSmmuDumpFsr("smem"); return; }
    if (strcmp(s, "smp2p") == 0) { opd2515_wpss_smp2p_dump(); return; }
    if (strcmp(s, "vreg 1") == 0 || strcmp(s, "vreg") == 0) { wifiStepVregOnly(true); return; }
    if (strcmp(s, "vreg 0") == 0) { wifiStepVregOnly(false); return; }
    if (strcmp(s, "power") == 0 || strcmp(s, "power 1") == 0) { (void)wifiStepPower(true); return; }
    if (strcmp(s, "power 0") == 0) { (void)wifiStepPower(false); return; }
    if (strcmp(s, "restart") == 0) {
        opd2515_wifi_reset_state();
        IOSleep(60); // let wifiWorkerLoop observe ceReady=false before WPSS reset
        gWifiInMission = false; gWifiFwMemReady = false; gWifiFwInitDone = false;
        gWifiFwReadyInd = false; gWifiCalDoneInd = false;
        int rc = opd2515_wpss_restart();
        sm8845_usbcon_printf("[s6] wifi step restart -> rc=%d\r\n", rc);
        return;
    }
    if (strncmp(s, "qmp", 3) == 0) {
        uint32_t mv = gWifiVoltageMv ? gWifiVoltageMv : 958u;
        const char *p = s + 3; (void)parseDecStep(&p, &mv);
        (void)wifiStepQmpVoltage(mv);
        return;
    }
    if (strncmp(s, "bar", 3) == 0 && (s[3] == '\0' || s[3] == ' ')) {
        uint32_t off = 0xffffffffu;
        const char *p = s + 3;
        while (*p == ' ') p++;
        if (*p) {
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
            uint32_t v = 0; bool any = false;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                uint32_t d = (*p <= '9') ? static_cast<uint32_t>(*p - '0')
                           : ((*p <= 'F') ? static_cast<uint32_t>(*p - 'A' + 10) : static_cast<uint32_t>(*p - 'a' + 10));
                v = (v << 4) | d; p++; any = true;
            }
            if (any) off = v;
        }
        wifiStepBarReadOnly("step", off);
        return;
    }
    if (strncmp(s, "drain", 5) == 0) {
        uint32_t ms = 1000u; const char *p = s + 5; (void)parseDecStep(&p, &ms);
        drainWifiInds((ms + 9u) / 10u, nullptr);
        sm8845_usbcon_printf("[s6] wifi flags: memRdy=%u initDone=%u calDone=%u fwRdy=%u mission=%u\r\n",
                             gWifiFwMemReady?1u:0u, gWifiFwInitDone?1u:0u, gWifiCalDoneInd?1u:0u, gWifiFwReadyInd?1u:0u, gWifiInMission?1u:0u);
        return;
    }
    uint32_t node = 0, port = 0, inst = 0;
    if (opd2515_wpss_get_wlfw(&node, &port, &inst) != 0) {
        sm8845_usbcon_printf("[s6] wifi step: WPSS/WLFW not up (run `s6 wifi step power` or `restart`)\r\n");
        return;
    }
    uint16_t &txn = gWifiStepTxn;
    if (strcmp(s, "ind") == 0)           (void)wifiStepInd(node, port, txn);
    else if (strcmp(s, "hcap") == 0 || strcmp(s, "hcap7750") == 0) (void)wifiStepHcap(node, port, txn, true);
    else if (strcmp(s, "hcap plain") == 0) (void)wifiStepHcap(node, port, txn, false);
    else if (strcmp(s, "cap") == 0)      (void)sendQmiWlfwSync(node, port, txn++, 0x0024u, nullptr, 0u, "CAP_REQ(0x24)");
    else if (strcmp(s, "devinfo") == 0) { (void)sendQmiWlfwSync(node, port, txn++, 0x004cu, nullptr, 0u, "DEVICE_INFO(0x4c)"); drainWifiInds(50u, &gWifiFwMemReady); }
    else if (strncmp(s, "bdf", 3) == 0) {
        const char *p = s + 3; while (*p == ' ') p++;
        if (strcmp(p, "odm") == 0) {
            if (opd2515_wifi_regdb_size > 0u)
                (void)wifiDownloadBdfBuf(node, port, txn, "odm:wcn7750/regdb.bin",
                                         opd2515_wifi_regdb_image, static_cast<uint32_t>(opd2515_wifi_regdb_size),
                                         gWifiBoardId, 4u);
            if (opd2515_wifi_bdwlan_size > 0u)
                (void)wifiDownloadBdfBuf(node, port, txn, "odm:wcn7750/bdwlan.elf",
                                         opd2515_wifi_bdwlan_image, static_cast<uint32_t>(opd2515_wifi_bdwlan_size),
                                         gWifiBoardId, 1u);
            else
                sm8845_usbcon_printf("[s6] wifi step bdf odm: pinned ODM BDF not linked\r\n");
            return;
        }
        char path[96] = "image/wcn7750/bdwlan.e01";
        uint32_t btype = 0u;
        if (*p) {
            unsigned i = 0;
            while (*p && *p != ' ' && i < sizeof(path) - 1u) path[i++] = *p++;
            path[i] = '\0';
            (void)parseDecStep(&p, &btype);
        }
        (void)wifiDownloadBdfFile(node, port, txn, path, gWifiBoardId, btype);
    }
    else if (strcmp(s, "m3") == 0)      (void)wifiStepM3(node, port, txn);
    else if (strcmp(s, "aux") == 0)     { (void)wifiStepAux(node, port, txn); drainWifiInds(100u, &gWifiFwInitDone); wifiSmmuDumpFsr("aux"); }
    else if (strncmp(s, "qdss", 4) == 0) {
        uint32_t cmax = 3584u; const char *p = s + 4; (void)parseDecStep(&p, &cmax);
        (void)wifiStepQdss(node, port, txn, cmax);
        drainWifiInds(300u, &gWifiFwInitDone);
        sm8845_usbcon_printf("[s6] wifi post-qdss: initDone=%u calDone=%u fwRdy=%u\r\n",
                             gWifiFwInitDone?1u:0u, gWifiCalDoneInd?1u:0u, gWifiFwReadyInd?1u:0u);
    }
    else if (strcmp(s, "cal") == 0)     (void)wifiStepCal(node, port, txn);
    else if (strncmp(s, "ssr", 3) == 0) { uint32_t lv = 1u; const char *p = s + 3; (void)parseDecStep(&p, &lv); (void)wifiStepSsr(node, port, txn, static_cast<uint8_t>(lv)); }
    else if (strncmp(s, "mac", 3) == 0) {
        uint8_t mac[6] = { 0x02u, 0x25u, 0x15u, 0x77u, 0x50u, 0x01u };
        const char *p = s + 3;
        for (unsigned i = 0; i < 6u; ++i) {
            while (*p == ' ' || *p == ':') p++;
            uint32_t v = 0;
            bool okByte = false;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                uint32_t d = (*p <= '9') ? static_cast<uint32_t>(*p - '0')
                           : ((*p <= 'F') ? static_cast<uint32_t>(*p - 'A' + 10) : static_cast<uint32_t>(*p - 'a' + 10));
                v = (v << 4) | d; p++; okByte = true;
            }
            if (okByte) mac[i] = static_cast<uint8_t>(v & 0xffu);
        }
        (void)wifiStepMac(node, port, txn, mac);
    }
    else if (strncmp(s, "ini", 3) == 0) { uint32_t m = 1u; const char *p = s + 3; (void)parseDecStep(&p, &m); (void)wifiStepIni(node, port, txn, static_cast<uint8_t>(m)); }
    else if (strcmp(s, "cfg") == 0)          (void)wifiStepCfg(node, port, txn, true, true);
    else if (strcmp(s, "cfg nodl") == 0)     (void)wifiStepCfg(node, port, txn, false, true);
    else if (strcmp(s, "cfg noshadow") == 0) (void)wifiStepCfg(node, port, txn, true, false);
    else if (strncmp(s, "mode", 4) == 0) { uint32_t m = 0u; const char *p = s + 4; (void)parseDecStep(&p, &m); (void)wifiStepMode(node, port, txn, m); }
    else if (strncmp(s, "wake", 4) == 0) { uint32_t en = 1u; const char *p = s + 4; (void)parseDecStep(&p, &en); int rc = opd2515_wpss_smp2p_soc_wake(en ? 1 : 0); sm8845_usbcon_printf("[s6] wifi step SMP2P wake(%u) -> rc=%d\r\n", en ? 1u : 0u, rc); }
    else if (strncmp(s, "qmiwake", 7) == 0) { uint32_t en = 1u; const char *p = s + 7; (void)parseDecStep(&p, &en); (void)wifiStepWake(node, port, txn, en); }
    else sm8845_usbcon_printf("[s6] wifi step cmds: smmu|smem|smp2p|vreg [0|1]|power [0|1]|restart|ind|hcap [plain]|cap|qmp [mv]|devinfo|bdf [path [type]]|m3|aux|qdss [chunk]|cal|ssr [n]|mac [hex6]|ini [0|1]|cfg [nodl|noshadow]|mode <n>|wake [0|1]|qmiwake [0|1]|bar [hex]|drain [ms]\r\n");
}

// ============================================================================
// PART 2: WCN7750 BLUETOOTH "ORNE" (QUP2 SE6 GENI UART + SPMI Bus0 PPID 0x38a)
// ============================================================================
int32_t spmiFindApidBus0(uint32_t ppid, uint32_t *outOwn) {
    Window core, map, own;
    if (!core.open(kSpmiCorePhys, 0x1000, true) ||
        !map.open(kSpmiMapPhys, 0x8000, true) ||
        !own.open(kSpmiOwn0Phys, 0x8000, true)) {
        core.close(); map.close(); own.close();
        return -1;
    }
    uint32_t ver = mmioRd32(core.va, 0x00u);
    uint32_t feat = mmioRd32(core.va, 0x04u);
    uint32_t maxApids = (((ver >> 28) & 0xfu) >= 8u) ? (feat & 0x1fffu) : (feat & 0x7ffu);
    if (!maxApids || maxApids > 4096u) maxApids = 2048u;
    int32_t found = -1;
    for (uint32_t a = 0; a < maxApids; ++a) {
        uint32_t m = mmioRd32(map.va, a * 4u);
        if ((m & 0xfffu) == ppid && (m >> 31)) {
            found = static_cast<int32_t>(a);
            if (outOwn) *outOwn = mmioRd32(own.va, a * 4u);
            break;
        }
    }
    core.close(); map.close(); own.close();
    return found;
}

int spmiObsRd8(uint32_t apid, uint8_t reg) {
    uint64_t pa = kSpmiObsPhys + static_cast<uint64_t>(apid) * 0x20ULL;
    uint64_t base = pa & ~0xfffULL, off = pa & 0xfffULL;
    Window obs;
    if (!obs.open(base, 0x1000)) return -1;
    mmioWr32(obs.va, off + 0x00u, (1u << 27) | (static_cast<uint32_t>(reg) << 4));
    uint32_t st = 0;
    for (unsigned t = 0; t < 100u; ++t) {
        st = mmioRd32(obs.va, off + 0x08u);
        if (st & 1u) break;
        IODelay(10);
    }
    int v = (st == 1u) ? static_cast<int>(mmioRd32(obs.va, off + 0x18u) & 0xffu) : -1;
    obs.close();
    return v;
}

bool spmiChnWr8(uint32_t apid, uint8_t reg, uint8_t val) {
    uint64_t pa = kSpmiChnPhys + static_cast<uint64_t>(apid) * 0x200ULL;
    uint64_t base = pa & ~0xfffULL, off = pa & 0xfffULL;
    Window chn;
    if (!chn.open(base, 0x1000)) return false;
    mmioWr32(chn.va, off + 0x10u, val);
    mmioWr32(chn.va, off + 0x00u, static_cast<uint32_t>(reg) << 4);
    uint32_t st = 0;
    for (unsigned t = 0; t < 500u; ++t) {
        st = mmioRd32(chn.va, off + 0x08u);
        if (st & 1u) break;
        IODelay(2);
    }
    chn.close();
    return st == 1u;
}

// Verified gcc-kaanapali.c / gcc-sm8750.c QUPv3 Wrap2 SE6 clock offsets:
//   vote=0x52010 (core=0, s_ahb=1, m_ahb=2, core_2x=3, s6=10)
//   CBCR=0x1e76c, RCG=0x1e77c (CMD +0x00, CFG +0x04, M +0x08, N +0x0c, D +0x10, CMD_DFSR +0x14)
constexpr uint32_t kGccWrap2S6Cbcr = 0x1e76cu;
constexpr uint32_t kGccWrap2S6Rcg  = 0x1e77cu;

void runBtSurveyReadOnly() {
    sm8845_usbcon_printf("\r\n[s6] === Read-Only WCN7750 Bluetooth (Orne / QUP2 SE6 / SPMI Bus0) Survey (0 writes) ===\r\n");
    // 1. SPMI v8 Bus 0 bt_en (PPID 0x38a) & bt_fmd_clk (PPID 0x38d)
    for (unsigned k = 0; k < 2u; ++k) {
        uint32_t ppid = k == 0 ? kBtEnPpid : kBtFmdPpid;
        uint32_t own = 0xffffffffu;
        int32_t apid = spmiFindApidBus0(ppid, &own);
        sm8845_usbcon_printf("[s6]   SPMI %s (PPID 0x%03x): APID=%d own=0x%x\r\n",
                             k == 0 ? "bt_en" : "bt_fmd_clk", ppid, apid, own);
        if (apid >= 0) {
            sm8845_usbcon_printf("[s6]     TYPE=0x%02x SUB=0x%02x RT_STS=0x%02x MODE=0x%02x VIN=0x%02x PULL=0x%02x SRC=0x%02x OUT=0x%02x EN=0x%02x\r\n",
                                 spmiObsRd8(apid, 0x04) & 0xff, spmiObsRd8(apid, 0x05) & 0xff,
                                 spmiObsRd8(apid, 0x10) & 0xff, spmiObsRd8(apid, 0x40) & 0xff,
                                 spmiObsRd8(apid, 0x41) & 0xff, spmiObsRd8(apid, 0x42) & 0xff,
                                 spmiObsRd8(apid, 0x44) & 0xff, spmiObsRd8(apid, 0x45) & 0xff,
                                 spmiObsRd8(apid, 0x46) & 0xff);
        }
    }
    // 2. TLMM UART pins GPIO 24..27
    dumpTlmmPin("bt_cts", 24u);
    dumpTlmmPin("bt_rts", 25u);
    dumpTlmmPin("bt_tx",  26u);
    dumpTlmmPin("bt_rx",  27u);

    // 3. cmd-db 6 BT rails + RF clocks
    static const char *const kBtRes[] = { "L3D_E0", "L2D_E0", "S2D_E0", "S4D_E0", "S4F_E0", "S3D_E0", "rfclka1", "rfclkd1" };
    dumpCmdDbList("bt", kBtRes, 8u);

    // 4. Read-only FAT listing of active bluetooth_<slot> partition (ALWAYS run before any GCC/QUP MMIO)
    opd2515_fw_list_slot_part("bluetooth", "", nullptr);
    opd2515_fw_list_slot_part("bluetooth", "image", nullptr);

    // 5. Verified GCC votes & Wrap2/SE6 CBCR + RCG only (ZERO blind scanning!)
    Window gcc;
    if (gcc.open(kGccPhys, 0xb0000ULL, true)) {
        uint32_t v08 = mmioRd32(gcc.va, 0x52008u);
        uint32_t v10 = mmioRd32(gcc.va, 0x52010u);
        uint32_t v18 = mmioRd32(gcc.va, 0x52018u);
        uint32_t mahb = mmioRd32(gcc.va, 0x23298u), sahb = mmioRd32(gcc.va, 0x2329cu);
        uint32_t core = mmioRd32(gcc.va, 0x232a0u), c2x  = mmioRd32(gcc.va, 0x232b4u);
        uint32_t s6cb = mmioRd32(gcc.va, kGccWrap2S6Cbcr);
        uint32_t rcmd = mmioRd32(gcc.va, kGccWrap2S6Rcg + 0x00u);
        uint32_t rcfg = mmioRd32(gcc.va, kGccWrap2S6Rcg + 0x04u);
        uint32_t rm   = mmioRd32(gcc.va, kGccWrap2S6Rcg + 0x08u);
        uint32_t rn   = mmioRd32(gcc.va, kGccWrap2S6Rcg + 0x0cu);
        uint32_t rd   = mmioRd32(gcc.va, kGccWrap2S6Rcg + 0x10u);
        uint32_t dfsr = mmioRd32(gcc.va, kGccWrap2S6Rcg + 0x14u);
        sm8845_usbcon_printf("[s6]   GCC votes: 52008=0x%08x 52010=0x%08x 52018=0x%08x\r\n", v08, v10, v18);
        sm8845_usbcon_printf("[s6]   Wrap2 CBCRs: mahb(23298)=0x%08x sahb(2329c)=0x%08x core(232a0)=0x%08x c2x(232b4)=0x%08x s6(1e76c)=0x%08x\r\n",
                             mahb, sahb, core, c2x, s6cb);
        sm8845_usbcon_printf("[s6]   Wrap2 S6 RCG(1e77c): cmd=0x%08x cfg=0x%08x m=0x%x n=0x%x d=0x%x dfsr=0x%08x(DFS=%s)\r\n",
                             rcmd, rcfg, rm, rn, rd, dfsr, (dfsr & 1u) ? "on" : "off");
        // Strictly refuse to read SE6 (0x898000) unless core, c2x AND s6 CBCR are ALL unhalted!
        if (((core | c2x | s6cb) & (1u << 31)) == 0u) {
            Window q2, se;
            if (q2.open(kQup2Phys, 0x1000, true) && se.open(kBtUartPhys, 0x4000, true)) {
                sm8845_usbcon_printf("[s6]   QUP2 hwver=0x%08x | SE6(0x898000) fw=0x%08x ifdis=0x%x p0=0x%08x p1=0x%08x\r\n",
                                     mmioRd32(q2.va, 0x04u), mmioRd32(se.va, 0x68u), mmioRd32(se.va, 0x64u),
                                     mmioRd32(se.va, 0xe24u), mmioRd32(se.va, 0xe28u));
            }
            q2.close(); se.close();
        } else {
            sm8845_usbcon_printf("[s6]   SE6 clock OFF at idle (s6_cbcr=0x%08x; 0x898000 safely NOT read)\r\n", s6cb);
        }
        gcc.close();
    }
}

bool btSeTx(volatile uint8_t *se, uint32_t txdepth, const uint8_t *b, uint32_t n) {
    mmioWr32(se, 0x618u, 0xffffffffu);
    mmioWr32(se, 0x270u, n);
    mmioWr32(se, 0x600u, 1u << 27); // UART_START_TX
    uint64_t dl = 0;
    clock_interval_to_deadline(200, kMillisecondScale, &dl);
    for (uint32_t i = 0; i < n; ++i) {
        while ((mmioRd32(se, 0x800u) & 0x0fffffffu) >= txdepth) {
            if (mach_absolute_time() > dl) goto stuck;
        }
        mmioWr32(se, 0x700u, b[i]);
    }
    while (!(mmioRd32(se, 0x610u) & 1u)) {
        if (mach_absolute_time() > dl) goto stuck;
    }
    mmioWr32(se, 0x618u, 1u);
    return true;
stuck:
    mmioWr32(se, 0x604u, 1u << 2); // M_GENI_CMD_CANCEL
    IODelay(1000);
    if (!(mmioRd32(se, 0x610u) & (1u << 4))) {
        mmioWr32(se, 0x604u, 1u << 1); // M_GENI_CMD_ABORT
        IODelay(1000);
    }
    mmioWr32(se, 0x618u, 0xffffffffu);
    return false;
}

uint32_t btSeRx(volatile uint8_t *se, uint32_t waitMs, uint8_t *out, uint32_t maxLen) {
    uint64_t dl = 0;
    clock_interval_to_deadline(waitMs, kMillisecondScale, &dl);
    uint32_t m = 0;
    do {
        while (mmioRd32(se, 0x804u) & 0x1ffffffu) {
            uint8_t b = static_cast<uint8_t>(mmioRd32(se, 0x780u) & 0xffu);
            if (m < maxLen) out[m++] = b;
        }
        if (m >= 3u && out[0] == 0x04u && m >= 3u + out[2]) break;
        IODelay(100);
    } while (mach_absolute_time() < dl);
    return m;
}

volatile uint32_t gBtArgCbcr = 0;
volatile uint32_t gBtArgVoteBit = 10u;

void runBtStageAProbe() {
    sm8845_usbcon_printf("\r\n[s6] === Stage-A WCN7750 BT ROM HCI Probe (GENI FIFO UART + SPMI bt_en) ===\r\n");
    uint32_t own = 0xffffffffu;
    int32_t apid = spmiFindApidBus0(kBtEnPpid, &own);
    if (apid < 0 || own != 0u) {
        sm8845_usbcon_printf("[s6] BT REFUSED: PPID 0x%03x APID=%d own=0x%x (need EE=0)\r\n", kBtEnPpid, apid, own);
        return;
    }
    uint32_t seCbcr = __atomic_load_n(&gBtArgCbcr, __ATOMIC_ACQUIRE);
    if (!seCbcr) seCbcr = kGccWrap2S6Cbcr;
    uint32_t seVoteBit = __atomic_load_n(&gBtArgVoteBit, __ATOMIC_ACQUIRE);

    // 1. Vote 6 WCN/BT RPMh rails + rfclka1 (PMIC5 HPM=7 on L3D/L2D/S4F; omit mode=0 on S2D/S4D/S3D)
    (void)opd2515_rpmh_vrm_vote("L3D_E0", 1200u, 7u, 1);
    (void)opd2515_rpmh_vrm_vote("L2D_E0", 1800u, 7u, 1);
    (void)opd2515_rpmh_vrm_vote("S2D_E0",  976u, 0u, 1);
    (void)opd2515_rpmh_vrm_vote("S4D_E0", 1856u, 0u, 1);
    (void)opd2515_rpmh_vrm_vote("S4F_E0", 1304u, 7u, 1);
    (void)opd2515_rpmh_vrm_vote("S3D_E0", 2156u, 0u, 1);
    (void)opd2515_rpmh_clk_vote("rfclka1", 1);

    // 2. Vote GCC Wrap2 + SE6 clocks
    Window gcc, q2, se;
    if (!gcc.open(kGccPhys, 0xb0000ULL) || !q2.open(kQup2Phys, 0x1000) || !se.open(kBtUartPhys, 0x4000)) {
        sm8845_usbcon_printf("[s6] BT map failed\r\n");
        gcc.close(); q2.close(); se.close();
        return;
    }
    uint32_t v10Old = mmioRd32(gcc.va, 0x52010u);
    uint32_t wantVote = 0x0fu | (1u << seVoteBit); // wrap2 core/sahb/mahb/c2x + SE6
    mmioWr32(gcc.va, 0x52010u, v10Old | wantVote);
    for (unsigned i = 0; i < 100u; ++i) {
        uint32_t c = mmioRd32(gcc.va, 0x232a0u) | mmioRd32(gcc.va, 0x232b4u) | mmioRd32(gcc.va, seCbcr);
        if ((c & (1u << 31)) == 0u) break;
        IODelay(10);
    }
    uint32_t core = mmioRd32(gcc.va, 0x232a0u), c2x = mmioRd32(gcc.va, 0x232b4u), scb = mmioRd32(gcc.va, seCbcr);
    sm8845_usbcon_printf("[s6] BT Wrap2 voted(bit=%u cbcr=0x%x): core=0x%08x c2x=0x%08x se=0x%08x\r\n",
                         seVoteBit, seCbcr, core, c2x, scb);
    if (((core | c2x | scb) & (1u << 31)) != 0u) {
        sm8845_usbcon_printf("[s6] BT REFUSED: Wrap2 or SE6 clock still OFF (0x898000 NOT read)\r\n");
        mmioWr32(gcc.va, 0x52010u, v10Old);
        gcc.close(); q2.close(); se.close();
        return;
    }
    uint32_t hwver = mmioRd32(q2.va, 0x04u);
    uint32_t fw = mmioRd32(se.va, 0x68u);
    uint32_t ifdis = mmioRd32(se.va, 0x64u);
    uint32_t proto = (fw >> 8) & 0xffu;
    uint32_t txdepth = (mmioRd32(se.va, 0xe24u) >> 16) & 0x3fu;
    uint32_t rxdepth = (mmioRd32(se.va, 0xe28u) >> 16) & 0x3fu;
    uint32_t oversampling = (hwver >= 0x20050000u) ? 16u : 32u;
    if (!txdepth) txdepth = 16u;
    if (!rxdepth) rxdepth = 16u;
    sm8845_usbcon_printf("[s6] BT QUP2 hwver=0x%08x(os=%u) SE6 fw=0x%08x(proto=%u) ifdis=0x%x fifo=%u/%u\r\n",
                         hwver, oversampling, fw, proto, ifdis, txdepth, rxdepth);
    if (proto != 2u || (ifdis & 1u)) {
        sm8845_usbcon_printf("[s6] BT REFUSED: SE6 not UART FIFO (proto=%u ifdis=0x%x)\r\n", proto, ifdis);
        mmioWr32(gcc.va, 0x52010u, v10Old);
        gcc.close(); q2.close(); se.close();
        return;
    }

    // Configure SE6 RCG for 115200 baud (supports both DFS-on and DFS-off direct M/N/D!)
    uint32_t rcg = seCbcr + 0x10u;
    bool dfsEn = (mmioRd32(gcc.va, rcg + 0x14u) & 1u) != 0u;
    uint32_t rcgSaved[4] = {};
    bool rcgTouched = false;
    uint32_t clkSel = 0u, clkDiv = 1u;
    uint64_t wantRate = 115200ULL * oversampling;

    if (dfsEn) {
        uint32_t dfs[8] = {};
        for (unsigned l = 0; l < 8u; ++l) {
            uint32_t cfg = mmioRd32(gcc.va, rcg + 0x1cu + 4u * l);
            uint32_t src = (cfg >> 8) & 7u, hid = cfg & 0x1fu, mode = (cfg >> 12) & 3u;
            uint64_t p = (src == 0u) ? 19200000ULL : (src == 1u ? 600000000ULL : (src == 6u ? 300000000ULL : 0ULL));
            uint64_t f = p;
            if (hid) f = (f * 2ULL) / (hid + 1u);
            if (mode && p) {
                uint32_t m = mmioRd32(gcc.va, rcg + 0x5cu + 4u * l) & 0xffffu;
                uint32_t n = ((~mmioRd32(gcc.va, rcg + 0x9cu + 4u * l)) & 0xffffu) + m;
                f = n ? (f * m) / n : 0ULL;
            }
            dfs[l] = static_cast<uint32_t>(f);
        }
        sm8845_usbcon_printf("[s6] BT DFS(ON) Hz: %u %u %u %u %u %u %u %u\r\n",
                             dfs[0], dfs[1], dfs[2], dfs[3], dfs[4], dfs[5], dfs[6], dfs[7]);
        int dfsIdx = -1;
        for (unsigned l = 0; l < 8u; ++l) {
            if (dfs[l] >= wantRate && (dfs[l] % wantRate) == 0u) {
                uint32_t d = static_cast<uint32_t>(dfs[l] / wantRate);
                if (d <= 0xfffu) { dfsIdx = static_cast<int>(l); clkDiv = d; break; }
            }
        }
        if (dfsIdx < 0) {
            sm8845_usbcon_printf("[s6] BT: no exact 115200*%u DFS level found; aborting before bt_en\r\n", oversampling);
            mmioWr32(gcc.va, 0x52010u, v10Old);
            gcc.close(); q2.close(); se.close();
            return;
        }
        clkSel = static_cast<uint32_t>(dfsIdx);
    } else {
        // Direct RCG: F(7372800, GPLL0_OUT_EVEN(src=6, 300MHz), hid=1, M=384, N=15625) -> div = 7372800 / (115200 * os)
        for (uint32_t i = 0; i < 4u; ++i) rcgSaved[i] = mmioRd32(gcc.va, rcg + 4u + 4u * i);
        rcgTouched = true;
        uint32_t m = 384u, n = 15625u, d = n;
        mmioWr32(gcc.va, rcg + 0x08u, m & 0xffffu);
        mmioWr32(gcc.va, rcg + 0x0cu, (~(n - m)) & 0xffffu);
        mmioWr32(gcc.va, rcg + 0x10u, (~d) & 0xffffu);
        uint32_t cfg = (rcgSaved[0] & ~(0x1fu | (7u << 8) | (3u << 12))) | 1u | (6u << 8) | (2u << 12);
        mmioWr32(gcc.va, rcg + 0x04u, cfg);
        mmioWr32(gcc.va, rcg + 0x00u, mmioRd32(gcc.va, rcg + 0x00u) | 1u);
        for (unsigned i = 0; i < 500u && (mmioRd32(gcc.va, rcg + 0x00u) & 1u); ++i) IODelay(2);
        bool updated = (mmioRd32(gcc.va, rcg + 0x00u) & 1u) == 0u;
        clkSel = 0u;
        clkDiv = static_cast<uint32_t>(7372800ULL / wantRate);
        sm8845_usbcon_printf("[s6] BT DFS(OFF) RCG<-7.3728MHz (updated=%u) div=%u\r\n", updated ? 1u : 0u, clkDiv);
        if (!updated) {
            mmioWr32(gcc.va, rcg + 0x08u, rcgSaved[1]);
            mmioWr32(gcc.va, rcg + 0x0cu, rcgSaved[2]);
            mmioWr32(gcc.va, rcg + 0x10u, rcgSaved[3]);
            mmioWr32(gcc.va, rcg + 0x04u, rcgSaved[0]);
            mmioWr32(gcc.va, rcg + 0x00u, mmioRd32(gcc.va, rcg + 0x00u) | 1u);
            mmioWr32(gcc.va, 0x52010u, v10Old);
            gcc.close(); q2.close(); se.close();
            return;
        }
    }

    // 3. Configure SE6 FIFO mode 115200 8N1 & run internal loopback (0x22c = 3) FIRST!
    mmioWr32(se.va, 0x634u, 1u << 1); // S_ABORT
    IODelay(1000);
    mmioWr32(se.va, 0xe18u, 0u);
    mmioWr32(se.va, 0x618u, 0xffffffffu);
    mmioWr32(se.va, 0x648u, 0xffffffffu);
    mmioWr32(se.va, 0x28u, mmioRd32(se.va, 0x28u) | 0x7fu);
    mmioWr32(se.va, 0xe30u, mmioRd32(se.va, 0xe30u) | 0xfu);
    mmioWr32(se.va, 0x24u, 0x7fu);
    mmioWr32(se.va, 0x20u, 1u);
    mmioWr32(se.va, 0xe1cu, mmioRd32(se.va, 0xe1cu) | 0xfu);
    mmioWr32(se.va, 0x258u, mmioRd32(se.va, 0x258u) & ~1u); // FIFO mode
    mmioWr32(se.va, 0x810u, 2u);
    mmioWr32(se.va, 0x814u, rxdepth - 2u);
    mmioWr32(se.va, 0x614u, mmioRd32(se.va, 0x614u) | 0x31u);
    mmioWr32(se.va, 0x644u, mmioRd32(se.va, 0x644u) | 0x21u);
    mmioWr32(se.va, 0x260u, 0xfu); mmioWr32(se.va, 0x264u, 0u);
    mmioWr32(se.va, 0x284u, 0xfu); mmioWr32(se.va, 0x288u, 0u);
    mmioWr32(se.va, 0x25cu, 1u << 1); // ignore CTS
    mmioWr32(se.va, 0x2a4u, 0u); mmioWr32(se.va, 0x280u, 0u); mmioWr32(se.va, 0x2a8u, 0u);
    mmioWr32(se.va, 0x268u, 8u); mmioWr32(se.va, 0x28cu, 8u);
    mmioWr32(se.va, 0x26cu, 0u); mmioWr32(se.va, 0x294u, 160u);
    mmioWr32(se.va, 0x2acu, 0u);
    mmioWr32(se.va, 0x7cu, clkSel);
    mmioWr32(se.va, 0x48u, (clkDiv << 4) | 1u);
    mmioWr32(se.va, 0x4cu, (clkDiv << 4) | 1u);
    mmioWr32(se.va, 0x22cu, 3u); // INTERNAL LOOPBACK
    mmioWr32(se.va, 0x630u, 1u << 27); // S_START_READ
    IODelay(500);
    static const uint8_t kLb[4] = { 0x01, 0x03, 0x0c, 0x00 };
    uint8_t rx[64] = {};
    bool lbTx = btSeTx(se.va, txdepth, kLb, 4u);
    uint32_t lbRx = lbTx ? btSeRx(se.va, 50u, rx, sizeof(rx)) : 0u;
    bool lbOk = (lbRx == 4u && memcmp(rx, kLb, 4u) == 0);
    sm8845_usbcon_printf("[s6] BT GENI internal loopback (dfs=%u sel=%u div=%u): tx=%u rx=%u match=%u\r\n",
                         dfsEn ? 1u : 0u, clkSel, clkDiv, lbTx ? 1u : 0u, lbRx, lbOk ? 1u : 0u);
    mmioWr32(se.va, 0x22cu, 0u); // disable loopback
    if (!lbOk) {
        mmioWr32(se.va, 0x634u, 1u << 1);
        if (rcgTouched) {
            mmioWr32(gcc.va, rcg + 0x08u, rcgSaved[1]);
            mmioWr32(gcc.va, rcg + 0x0cu, rcgSaved[2]);
            mmioWr32(gcc.va, rcg + 0x10u, rcgSaved[3]);
            mmioWr32(gcc.va, rcg + 0x04u, rcgSaved[0]);
            mmioWr32(gcc.va, rcg + 0x00u, mmioRd32(gcc.va, rcg + 0x00u) | 1u);
        }
        mmioWr32(gcc.va, 0x52010u, v10Old);
        gcc.close(); q2.close(); se.close();
        return;
    }

    // 4. Mux TLMM GPIO 24..27 to qup2_se6 (func=1) & assert PMIC bt_en (PPID 0x38a, DIG_VIN=2!)
    Window pads[4];
    uint32_t savedPad[4] = {};
    static const uint32_t kPulls[4] = { 0u, 1u, 3u, 0u }; // CTS=none, RTS=down, TX=up, RX=none
    for (unsigned i = 0; i < 4u; ++i) {
        if (pads[i].open(kTlmmPhys + static_cast<uint64_t>(24u + i) * 0x1000ULL, 0x1000)) {
            uint32_t old = mmioRd32(pads[i].va, 0x00u);
            savedPad[i] = old;
            uint32_t nv = (old & ~0x3ffu) | (1u << 2) | kPulls[i];
            if (nv & (1u << 11)) nv |= (1u << 12);
            mmioWr32(pads[i].va, 0x00u, nv);
        }
    }
    int savedMode = spmiObsRd8(apid, 0x40), savedVin = spmiObsRd8(apid, 0x41);
    int savedPull = spmiObsRd8(apid, 0x42), savedSrc = spmiObsRd8(apid, 0x44);
    int savedEn   = spmiObsRd8(apid, 0x46);
    (void)spmiChnWr8(apid, 0x41, 0x02); // DIG_VIN = 2 (live.dts power-source=<2>!)
    (void)spmiChnWr8(apid, 0x42, 0x05); // DIG_PULL = NO_PULL
    (void)spmiChnWr8(apid, 0x40, 0x01); // MODE = DIGITAL_OUTPUT
    (void)spmiChnWr8(apid, 0x44, 0x80); // DIG_OUT_SRC = HIGH
    (void)spmiChnWr8(apid, 0x46, 0x80); // EN_CTL = ENABLE
    IOSleep(120);
    sm8845_usbcon_printf("[s6] BT bt_en asserted (RT_STS=0x%02x); probing 115200 HCI...\r\n",
                         spmiObsRd8(apid, 0x10) & 0xff);

    // Drain any boot noise
    while (mmioRd32(se.va, 0x804u) & 0x1ffffffu) (void)mmioRd32(se.va, 0x780u);

    auto hciCmd = [&](const char *name, const uint8_t *cmd, uint32_t clen) -> bool {
        uint8_t buf[64] = {};
        if (!btSeTx(se.va, txdepth, cmd, clen)) {
            sm8845_usbcon_printf("[s6] BT %s: TX failed\r\n", name);
            return false;
        }
        uint32_t got = btSeRx(se.va, 500u, buf, sizeof(buf));
        sm8845_usbcon_printf("[s6] BT %s: rx=%uB:", name, got);
        for (uint32_t i = 0; i < got && i < 32u; ++i) sm8845_usbcon_printf(" %02x", buf[i]);
        sm8845_usbcon_printf("\r\n");
        return got >= 4u && buf[0] == 0x04u;
    };

    static const uint8_t kHciReset[]   = { 0x01, 0x03, 0x0c, 0x00 };
    static const uint8_t kWakeFd[]     = { 0xfd };
    static const uint8_t kEdlVer[]     = { 0x01, 0x00, 0xfc, 0x01, 0x19 };
    static const uint8_t kEdlBid[]     = { 0x01, 0x00, 0xfc, 0x01, 0x23 };
    static const uint8_t kEdlBuild[]   = { 0x01, 0x00, 0xfc, 0x01, 0x20 };
    static const uint8_t kReadLocVer[] = { 0x01, 0x01, 0x10, 0x00 };

    bool alive = hciCmd("HCI_Reset", kHciReset, sizeof(kHciReset));
    if (!alive) {
        (void)btSeTx(se.va, txdepth, kWakeFd, 1u);
        IOSleep(20);
        alive = hciCmd("HCI_Reset(after 0xFD)", kHciReset, sizeof(kHciReset));
    }
    if (alive) {
        (void)hciCmd("EDL_PATCH_VER(0x19)", kEdlVer, sizeof(kEdlVer));
        (void)hciCmd("EDL_GET_BID(0x23)",   kEdlBid, sizeof(kEdlBid));
        (void)hciCmd("EDL_BUILD_INFO(0x20)", kEdlBuild, sizeof(kEdlBuild));
        (void)hciCmd("Read_Local_Ver(1001)", kReadLocVer, sizeof(kReadLocVer));
    }

    // 5. Clean reversible undo (leave RPMh rails voted)
    (void)spmiChnWr8(apid, 0x44, 0x00); // bt_en LOW
    if (savedMode >= 0) (void)spmiChnWr8(apid, 0x40, static_cast<uint8_t>(savedMode));
    if (savedVin >= 0)  (void)spmiChnWr8(apid, 0x41, static_cast<uint8_t>(savedVin));
    if (savedPull >= 0) (void)spmiChnWr8(apid, 0x42, static_cast<uint8_t>(savedPull));
    if (savedSrc >= 0)  (void)spmiChnWr8(apid, 0x44, static_cast<uint8_t>(savedSrc));
    if (savedEn >= 0)   (void)spmiChnWr8(apid, 0x46, static_cast<uint8_t>(savedEn));
    for (unsigned i = 0; i < 4u; ++i) {
        if (pads[i].va) mmioWr32(pads[i].va, 0x00u, savedPad[i]);
        pads[i].close();
    }
    mmioWr32(se.va, 0x634u, 1u << 1);
    if (rcgTouched) {
        mmioWr32(gcc.va, rcg + 0x08u, rcgSaved[1]);
        mmioWr32(gcc.va, rcg + 0x0cu, rcgSaved[2]);
        mmioWr32(gcc.va, rcg + 0x10u, rcgSaved[3]);
        mmioWr32(gcc.va, rcg + 0x04u, rcgSaved[0]);
        mmioWr32(gcc.va, rcg + 0x00u, mmioRd32(gcc.va, rcg + 0x00u) | 1u);
        for (unsigned i = 0; i < 500u && (mmioRd32(gcc.va, rcg + 0x00u) & 1u); ++i) IODelay(2);
    }
    mmioWr32(gcc.va, 0x52010u, v10Old);
    gcc.close(); q2.close(); se.close();
    sm8845_usbcon_printf("[s6] BT Stage-A probe complete (cleanly undone, alive=%u)\r\n", alive ? 1u : 0u);
}

// ============================================================================
// PART 3: BUILT-IN MICROPHONE (WCD9378 AMIC -> SoundWire swr2 -> va/tx-macro)
// ============================================================================
bool gMicPrmVoted = false;

bool micPrmVoteAll(bool up) {
    uint8_t pkt[GPR_MAX_PACKET];
    uint32_t tok = up ? 600u : 650u;
    uint32_t st = 0, op = 0;
    if (up) {
        if (gMicPrmVoted) return true;
        uint32_t n = ar_prm_vote(pkt, sizeof(pkt), AR_PRM_IID, ++tok, AR_HW_MACRO, 1);
        bool hwOk = (opd2515_adsp_send_gpr_sync(pkt, n, "PRM_HW_MACRO(1)", &st, &op) == 0);
        n = ar_prm_vote(pkt, sizeof(pkt), AR_PRM_IID, ++tok, AR_HW_DCODEC, 1);
        hwOk &= (opd2515_adsp_send_gpr_sync(pkt, n, "PRM_HW_DCODEC(1)", &st, &op) == 0);
        static const struct { uint32_t hz, attr; } kTries[3] = { { 19200000u, 1u }, { 9600000u, 1u }, { 19200000u, 0u } };
        static const struct { uint32_t id; const char *name; } kClks[3] = {
            { AR_CLK_TX_CORE_MCLK,    "PRM_TX_MCLK(0x30c)" },
            { AR_CLK_RX_TX_CORE_MCLK, "PRM_RX_TX_MCLK(0x312)" },
            { AR_CLK_VA_CORE_MCLK,    "PRM_VA_MCLK(0x307)" },
        };
        for (unsigned c = 0; c < 3u; ++c) {
            for (unsigned i = 0; i < 3u; ++i) {
                n = ar_prm_clock_attr(pkt, sizeof(pkt), AR_PRM_IID, ++tok, kClks[c].id, kTries[i].hz, kTries[i].attr);
                if (opd2515_adsp_send_gpr_sync(pkt, n, kClks[c].name, &st, &op) == 0) break;
            }
        }
        gMicPrmVoted = hwOk;
        return hwOk;
    } else {
        gMicPrmVoted = false;
        uint32_t n = ar_prm_clock(pkt, sizeof(pkt), AR_PRM_IID, ++tok, AR_CLK_VA_CORE_MCLK, 0u);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "PRM_VA_MCLK(REL)", &st, &op);
        n = ar_prm_clock(pkt, sizeof(pkt), AR_PRM_IID, ++tok, AR_CLK_RX_TX_CORE_MCLK, 0u);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "PRM_RX_TX_MCLK(REL)", &st, &op);
        n = ar_prm_clock(pkt, sizeof(pkt), AR_PRM_IID, ++tok, AR_CLK_TX_CORE_MCLK, 0u);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "PRM_TX_MCLK(REL)", &st, &op);
        n = ar_prm_vote(pkt, sizeof(pkt), AR_PRM_IID, ++tok, AR_HW_DCODEC, 0);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "PRM_HW_DCODEC(0)", &st, &op);
        n = ar_prm_vote(pkt, sizeof(pkt), AR_PRM_IID, ++tok, AR_HW_MACRO, 0);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "PRM_HW_MACRO(0)", &st, &op);
        return true;
    }
}

void runMicSurveyReadOnly() {
    sm8845_usbcon_printf("\r\n[s6] === Read-Only Mic (WCD9378 / LPASS TX+VA Macro / AudioReach Capture) Survey ===\r\n");
    dumpTlmmPin("wcd9378_rst", 186u);
    Window wakeW;
    if (wakeW.open(0x0f1a6000ULL, 0x1000, true)) {
        sm8845_usbcon_printf("[s6]   chip-wakeup-reg(0x0f1a6008) = 0x%08x\r\n", mmioRd32(wakeW.va, 0x08u));
        wakeW.close();
    }
    static const char *const kMicRails[] = { "L15B_E0", "L1F_E0", "B1B_E0" };
    dumpCmdDbList("mic", kMicRails, 3u);

    if (opd2515_adsp_trigger_boot() != 0) {
        sm8845_usbcon_printf("[s6]   ADSP not up; skipping PRM/LPASS read\r\n");
        return;
    }
    if (!micPrmVoteAll(true)) {
        sm8845_usbcon_printf("[s6]   PRM votes failed; releasing and skipping LPASS MMIO\r\n");
        micPrmVoteAll(false);
        return;
    }
    Window lpi, va, txm;
    if (lpi.open(kLpiTlmmPhys, 0x10000, true)) {
        sm8845_usbcon_printf("[s6]   lpi_tlmm(0x7760000): g0=0x%08x g1=0x%08x g2=0x%08x g14=0x%08x | dmic g6=0x%08x g7=0x%08x\r\n",
                             mmioRd32(lpi.va, 0x0000u), mmioRd32(lpi.va, 0x1000u),
                             mmioRd32(lpi.va, 0x2000u), mmioRd32(lpi.va, 0xe000u),
                             mmioRd32(lpi.va, 0x6000u), mmioRd32(lpi.va, 0x7000u));
        lpi.close();
    }
    if (va.open(kVaMacroPhys, 0x4000, true)) {
        sm8845_usbcon_printf("[s6]   va-macro(0x7660000): mclk=0x%x fs=0x%x swr=0x%x top=0x%x mic0..2=0x%x/0x%x/0x%x\r\n",
                             mmioRd32(va.va, 0x00u), mmioRd32(va.va, 0x04u), mmioRd32(va.va, 0x08u),
                             mmioRd32(va.va, 0x80u), mmioRd32(va.va, 0xd0u), mmioRd32(va.va, 0xd4u), mmioRd32(va.va, 0xd8u));
        va.close();
    }
    if (txm.open(kTxMacroPhys, 0x4000, true)) {
        sm8845_usbcon_printf("[s6]   tx-macro(0x6ae0000): mclk=0x%x fs=0x%x swr=0x%x top=0x%x tx0=0x%x/%x\r\n",
                             mmioRd32(txm.va, 0x00u), mmioRd32(txm.va, 0x04u), mmioRd32(txm.va, 0x08u),
                             mmioRd32(txm.va, 0x80u), mmioRd32(txm.va, 0x400u), mmioRd32(txm.va, 0x404u));
        txm.close();
    }
    // Test AudioReach capture graph open/config/close (AR_SG_MIC 0x4007 + AR_SG_CAPTURE 0x4003)
    uint8_t pkt[GPR_MAX_PACKET];
    uint32_t tok = 700u, st = 0, op = 0;
    const ArFormat mono = { 48000u, 16u, 1u };
    uint32_t n = ar_open_mic_device(pkt, sizeof(pkt), 0x2003u, ++tok);
    bool micOpen = (opd2515_adsp_send_gpr_sync(pkt, n, "GRAPH_OPEN(mic_0x4007)", &st, &op) == 0);
    if (micOpen) {
        n = ar_config_mic_device(pkt, sizeof(pkt), 0x2003u, ++tok, &mono, 1u);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "SET_CFG(mic_tx3)", &st, &op);
        n = ar_open_capture_stream(pkt, sizeof(pkt), 0x2003u, ++tok);
        bool capOpen = (opd2515_adsp_send_gpr_sync(pkt, n, "GRAPH_OPEN(cap_0x4003)", &st, &op) == 0);
        if (capOpen) {
            n = ar_config_capture_stream(pkt, sizeof(pkt), 0x2003u, ++tok, &mono);
            (void)opd2515_adsp_send_gpr_sync(pkt, n, "SET_CFG(cap_48k_1ch)", &st, &op);
            n = ar_graph_command(pkt, sizeof(pkt), 0x2003u, ++tok, AR_OP_GRAPH_CLOSE, AR_SG_CAPTURE);
            (void)opd2515_adsp_send_gpr_sync(pkt, n, "GRAPH_CLOSE(cap)", &st, &op);
        }
        n = ar_graph_command(pkt, sizeof(pkt), 0x2003u, ++tok, AR_OP_GRAPH_CLOSE, AR_SG_MIC);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "GRAPH_CLOSE(mic)", &st, &op);
    }
    micPrmVoteAll(false);
}

struct SwrPager {
    uint32_t cmdId = 0;
    int16_t  page1 = -1;
    int16_t  page2 = -1;
};

int32_t swrFifoRead8(volatile uint8_t *swr, uint32_t dev, uint16_t reg, uint32_t &cmdId) {
    cmdId = (cmdId >= 14u) ? 1u : (cmdId + 1u);
    uint32_t val = reg | (cmdId << 16) | (dev << 20) | (1u << 24);
    IODelay(100);
    mmioWr32(swr, 0x5024u, val);
    IODelay(250);
    uint32_t st = 0;
    for (unsigned i = 0; i < 20u; ++i) {
        st = mmioRd32(swr, 0x5050u);
        if ((st >> 16) & 0x1fu) break;
        IODelay(500);
    }
    if (!((st >> 16) & 0x1fu)) return -1;
    uint32_t d = mmioRd32(swr, 0x5040u);
    if (((d >> 8) & 0xfu) != (cmdId & 0xfu)) return -2;
    return static_cast<int32_t>(d & 0xffu);
}

bool swrFifoWrite8(volatile uint8_t *swr, uint32_t dev, uint16_t reg, uint8_t data, uint32_t &cmdId) {
    for (unsigned i = 0; i < 100u && (((mmioRd32(swr, 0x5050u) >> 8) & 0x1fu) >= 8u); ++i) IODelay(50);
    cmdId = (cmdId >= 14u) ? 1u : (cmdId + 1u);
    uint32_t val = reg | (cmdId << 16) | (dev << 20) | (static_cast<uint32_t>(data) << 24);
    mmioWr32(swr, 0x5020u, val);
    IODelay(80);
    return true;
}

// MIPI SoundWire SCP Address Paging (drivers/soundwire/qcom.c + include/linux/soundwire/sdw_registers.h):
//   addr >= 0x8000 -> SCP_ADDRPAGE1 (0x48) = bits [30:23], SCP_ADDRPAGE2 (0x49) = bits [22:15],
//   wire reg = BIT(15) | (addr & 0x7fff). Cached per slave to preserve MBQ atomicity.
bool swrEnsurePage(volatile uint8_t *swr, uint32_t dev, uint32_t addr, SwrPager &pg, uint16_t &wireReg) {
    if (addr < 0x8000u) {
        wireReg = static_cast<uint16_t>(addr);
        return true;
    }
    uint8_t p1 = static_cast<uint8_t>((addr >> 23) & 0xffu);
    uint8_t p2 = static_cast<uint8_t>((addr >> 15) & 0xffu);
    if (pg.page1 != static_cast<int16_t>(p1)) {
        if (!swrFifoWrite8(swr, dev, 0x48u, p1, pg.cmdId)) return false;
        pg.page1 = static_cast<int16_t>(p1);
    }
    if (pg.page2 != static_cast<int16_t>(p2)) {
        if (!swrFifoWrite8(swr, dev, 0x49u, p2, pg.cmdId)) return false;
        pg.page2 = static_cast<int16_t>(p2);
    }
    wireReg = static_cast<uint16_t>(0x8000u | (addr & 0x7fffu));
    return true;
}

int32_t swrSdcaRead8(volatile uint8_t *swr, uint32_t dev, uint32_t addr, SwrPager &pg) {
    uint16_t wire = 0;
    if (!swrEnsurePage(swr, dev, addr, pg, wire)) return -3;
    return swrFifoRead8(swr, dev, wire, pg.cmdId);
}

bool swrSdcaWrite8(volatile uint8_t *swr, uint32_t dev, uint32_t addr, uint8_t data, SwrPager &pg) {
    uint16_t wire = 0;
    if (!swrEnsurePage(swr, dev, addr, pg, wire)) return false;
    return swrFifoWrite8(swr, dev, wire, data, pg.cmdId);
}

bool swrSdcaUpdate8(volatile uint8_t *swr, uint32_t dev, uint32_t addr, uint8_t mask, uint8_t bits, SwrPager &pg) {
    int32_t cur = swrSdcaRead8(swr, dev, addr, pg);
    if (cur < 0) return false;
    uint8_t nv = static_cast<uint8_t>((static_cast<uint8_t>(cur) & ~mask) | (bits & mask));
    return swrSdcaWrite8(swr, dev, addr, nv, pg);
}

static inline void invDcacheRange(const void *va, size_t len) {
    uintptr_t a = reinterpret_cast<uintptr_t>(va) & ~63ULL;
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + len;
    for (; a < end; a += 64u) {
        __asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" : : : "memory");
}

// ---- Stage-6b Built-in Mic Capture Pipeline (WCD9378 SDCA -> swr2 -> tx-macro -> AudioReach -> IOAudio2Device "Mic") ----
constexpr uint32_t kMicCapOffset = 0x8000u; // Exclusive second 32 KiB half of CB7 DMA buffer (0x8000..0xffff)
constexpr uint32_t kMicCapSlots  = 4u;
constexpr uint32_t kMicCapStride = 8192u;   // 4 * 8192 = 32 KiB
constexpr uint32_t kMicCapBytes  = 7680u;   // 3840 mono s16 samples = 80 ms @ 48 kHz (q6apm capture >= 6144 B)
constexpr uint32_t kMicCapPort   = 0x2003u;

struct MicCapState {
    uint8_t *dmaVa = nullptr;
    uint64_t dspAddr = 0;
    uint32_t mapHandle = 0;
    volatile uint32_t active = 0;
    volatile uint32_t stopReq = 0;
    volatile uint32_t liveMode = 0;
    // Stock OPD2515 defaults (capture/stage6-groundtruth/diff-*.patch):
    //   amicSel=0: dual-mic stereo (AMIC4/ADC3 -> DEC0 + AMIC1/ADC1 -> DEC1), CODEC_DMA-LPAIF_RXTX-TX-3 (1,4), ch_mask=0x3
    //   amicSel=1..4: single-mic mono (1=AMIC1, 2=AMIC2, 3=AMIC3, 4=AMIC4)
    volatile uint32_t amicSel  = 0u;
    volatile uint32_t intfType = 1u;  // 1=LPAIF_RXTX, 2=LPAIF_VA
    volatile uint32_t intfIdx  = 4u;  // 4=CODEC_TX3 (LPAIF_RXTX-TX-3), 1=TX0, 5=TX4
    volatile uint32_t chMask   = 3u;  // bitmask of CODEC_DMA channels (0x3 = DEC0+DEC1)
    volatile uint32_t numCh    = 2u;  // 1 or 2
    volatile uint32_t capFlags = 0u;  // bit0=skip WCD reset/re-init (use live regs tweaked via swr/txm/vam/swrm!)
    volatile uint32_t donePeriods = 0;
    volatile uint32_t askedPeriods = 0;
    volatile uint32_t maxPeriods = 25u;
    volatile uint32_t errCount = 0;
    volatile int32_t  peak = 0;
    volatile int32_t  peakCh0 = 0;
    volatile int32_t  peakCh1 = 0;
    volatile uint64_t absSum = 0;
    volatile uint64_t sampleCount = 0;
    volatile uint64_t nonZero = 0;
    uint32_t lastWcdDev = 1u;
};
MicCapState gMicCap;

void micCapReadDoneCb(uint64_t addr, uint32_t bytes, uint32_t status) {
    if (!__atomic_load_n(&gMicCap.active, __ATOMIC_ACQUIRE)) return;
    if (status != 0u) gMicCap.errCount = gMicCap.errCount + 1u;
    uint64_t base = gMicCap.dspAddr + kMicCapOffset;
    if (addr >= base && addr < base + static_cast<uint64_t>(kMicCapSlots) * kMicCapStride) {
        uint32_t slot = static_cast<uint32_t>((addr - base) / kMicCapStride);
        uint8_t *slotVa = gMicCap.dmaVa + kMicCapOffset + slot * kMicCapStride;
        uint32_t gotBytes = bytes ? bytes : kMicCapBytes;
        if (gotBytes > kMicCapBytes) gotBytes = kMicCapBytes;
        invDcacheRange(slotVa, gotBytes);
        const int16_t *pcm = reinterpret_cast<const int16_t *>(slotVa);
        uint32_t cnt = gotBytes / 2u;
        uint32_t nch = __atomic_load_n(&gMicCap.numCh, __ATOMIC_ACQUIRE);
        uint64_t localSum = 0, localNz = 0;
        int32_t localPeak = gMicCap.peak, p0 = gMicCap.peakCh0, p1 = gMicCap.peakCh1;
        if (nch == 2u) {
            int16_t monoBuf[2048];
            uint32_t frames = cnt / 2u;
            uint32_t m = 0;
            for (uint32_t i = 0; i < frames; ++i) {
                int32_t s0 = pcm[2u * i], s1 = pcm[2u * i + 1u];
                int32_t a0 = s0 < 0 ? -s0 : s0, a1 = s1 < 0 ? -s1 : s1;
                if (a0 > p0) p0 = a0;
                if (a1 > p1) p1 = a1;
                int32_t mx = a0 > a1 ? a0 : a1;
                if (mx > localPeak) localPeak = mx;
                localSum += static_cast<uint64_t>(a0 + a1);
                if (a0) localNz++;
                if (a1) localNz++;
                monoBuf[m++] = static_cast<int16_t>((s0 + s1) >> 1);
                if (m == 2048u) { opd2515_audio_push_mic(monoBuf, m); m = 0; }
            }
            if (m) opd2515_audio_push_mic(monoBuf, m);
        } else {
            for (uint32_t i = 0; i < cnt; ++i) {
                int32_t v = pcm[i] < 0 ? -static_cast<int32_t>(pcm[i]) : static_cast<int32_t>(pcm[i]);
                localSum += static_cast<uint64_t>(v);
                if (v > localPeak) localPeak = v;
                if (v > p0) p0 = v;
                if (v) localNz++;
            }
            opd2515_audio_push_mic(pcm, cnt);
        }
        gMicCap.absSum = gMicCap.absSum + localSum;
        gMicCap.sampleCount = gMicCap.sampleCount + cnt;
        gMicCap.peak = localPeak;
        gMicCap.peakCh0 = p0;
        gMicCap.peakCh1 = p1;
        gMicCap.nonZero = gMicCap.nonZero + localNz;
        uint32_t done = __atomic_fetch_add(&gMicCap.donePeriods, 1u, __ATOMIC_ACQ_REL) + 1u;
        bool keepGoing = !__atomic_load_n(&gMicCap.stopReq, __ATOMIC_ACQUIRE) &&
                         (__atomic_load_n(&gMicCap.liveMode, __ATOMIC_ACQUIRE) || done < gMicCap.maxPeriods);
        if (keepGoing) {
            uint8_t pkt[GPR_MAX_PACKET];
            uint32_t tok = __atomic_fetch_add(&gMicCap.askedPeriods, 1u, __ATOMIC_RELAXED);
            uint32_t n = ar_read(pkt, sizeof(pkt), kMicCapPort, tok,
                                 gMicCap.dspAddr + kMicCapOffset + static_cast<uint64_t>(slot) * kMicCapStride,
                                 gMicCap.mapHandle, kMicCapBytes);
            (void)opd2515_adsp_send_gpr_raw(pkt, n);
        }
    }
}

static uint32_t popcount32(uint32_t v) {
    uint32_t c = 0;
    while (v) { c += v & 1u; v >>= 1; }
    return c;
}

void runMicCapture(bool liveContinuous) {
    uint32_t amic     = __atomic_load_n(&gMicCap.amicSel,  __ATOMIC_ACQUIRE);
    uint32_t intfType = __atomic_load_n(&gMicCap.intfType, __ATOMIC_ACQUIRE);
    uint32_t intfIdx  = __atomic_load_n(&gMicCap.intfIdx,  __ATOMIC_ACQUIRE);
    uint32_t chMask   = __atomic_load_n(&gMicCap.chMask,   __ATOMIC_ACQUIRE);
    uint32_t flags    = __atomic_load_n(&gMicCap.capFlags, __ATOMIC_ACQUIRE);
    if (amic > 4u) amic = 0u;
    if (!chMask) chMask = (amic == 0u) ? 3u : 1u;
    uint32_t nch = popcount32(chMask);
    if (nch < 1u || nch > 2u) nch = (amic == 0u) ? 2u : 1u;
    __atomic_store_n(&gMicCap.numCh, nch, __ATOMIC_RELEASE);

    sm8845_usbcon_printf("\r\n[s6] === Stage-6b WCD9378 Stock-Truth Mic Capture (amic=%u[%s] intf=%u/%u mask=0x%x ch=%u flags=0x%x %s) ===\r\n",
                         amic, amic == 0u ? "DUAL:AMIC4+AMIC1" : "MONO",
                         intfType, intfIdx, chMask, nch, flags, liveContinuous ? "LIVE" : "2s test");
    if (opd2515_adsp_trigger_boot() != 0) {
        sm8845_usbcon_printf("[s6] mic cap REFUSED: ADSP not up\r\n");
        return;
    }
    if (opd2515_adsp_get_audio_dma(&gMicCap.dmaVa, &gMicCap.dspAddr, &gMicCap.mapHandle) != 0) {
        sm8845_usbcon_printf("[s6] mic cap REFUSED: AudioReach CB7 DMA not active (start speakers first)\r\n");
        return;
    }
    if (opd2515_rpmh_vrm_vote("L15B_E0", 1800u, 5u, 1) != 0 ||
        opd2515_rpmh_vrm_vote("L1F_E0",  1200u, 5u, 1) != 0 ||
        opd2515_rpmh_vrm_vote("B1B_E0",     0u, 7u, 1) != 0) {
        sm8845_usbcon_printf("[s6] mic cap REFUSED: RPMh rail vote failed\r\n");
        return;
    }
    Window rstW, va, txm, swr, lpi;
    if (!rstW.open(kTlmmPhys + 186ULL * 0x1000ULL, 0x1000) ||
        !va.open(kVaMacroPhys, 0x4000) || !txm.open(kTxMacroPhys, 0x4000) ||
        !swr.open(kSwr2Phys, 0x10000) || !lpi.open(kLpiTlmmPhys, 0x10000)) {
        rstW.close(); va.close(); txm.close(); swr.close(); lpi.close();
        return;
    }

    if (!micPrmVoteAll(true)) {
        rstW.close(); va.close(); txm.close(); swr.close(); lpi.close();
        return;
    }

    uint32_t wcdDev = gMicCap.lastWcdDev;
    bool skipHwInit = (flags & 1u) != 0u;
    if (!skipHwInit) {
        // 1. Pulse WCD9378 reset GPIO 186 (fresh reset required for SDCA FUNC_ACT 0->1 activation edge)
        uint32_t rstCtl = (mmioRd32(rstW.va, 0x00u) & ~0x3ffu) | (1u << 6) | (1u << 9);
        if (rstCtl & (1u << 11)) rstCtl |= (1u << 12);
        mmioWr32(rstW.va, 0x04u, 0u);
        mmioWr32(rstW.va, 0x00u, rstCtl);
        IOSleep(10);
        mmioWr32(rstW.va, 0x04u, 2u);
        IOSleep(15);

        // 2. LPI SoundWire pins 0,1,2,14 + exact live.dts qcom,fs-gen-sequence on VA_MACRO(0x7660000) + TX_MACRO(0x6ae0000)
        static const uint32_t kLpiPins[4] = { 0u, 1u, 2u, 14u };
        static const uint32_t kLpiPull[4] = { 0u, 2u, 2u, 2u };
        for (unsigned i = 0; i < 4u; ++i) {
            uint32_t v = (mmioRd32(lpi.va, kLpiPins[i] * 0x1000u) & ~(0x3ffu | (3u << 11))) | kLpiPull[i] | (1u << 2) | (1u << 11);
            mmioWr32(lpi.va, kLpiPins[i] * 0x1000u, v);
        }
        // live.dts qcom,fs-gen-sequence = <0x3000 0x01 0x01  0x3004 0x03 0x03  0x3004 0x03 0x01  0x3080 0x02 0x02>
        mmioWr32(va.va, 0x00u, (mmioRd32(va.va, 0x00u) & ~1u) | 1u);
        mmioWr32(va.va, 0x04u, (mmioRd32(va.va, 0x04u) & ~3u) | 3u);
        mmioWr32(va.va, 0x04u, (mmioRd32(va.va, 0x04u) & ~3u) | 1u);
        mmioWr32(va.va, 0x08u, (mmioRd32(va.va, 0x08u) & ~3u) | 1u);
        mmioWr32(va.va, 0x80u, (mmioRd32(va.va, 0x80u) & ~2u) | 2u);
        // Stock Android lpass-cdc.txt: VA_MACRO SWR_MIC_CTL0/1/2 (0x30d0/0x30d4/0x30d8) = 0xcc (DIV1; reset=0xee!)
        mmioWr32(va.va, 0xd0u, 0xccu);
        mmioWr32(va.va, 0xd4u, 0xccu);
        mmioWr32(va.va, 0xd8u, 0xccu);
        // TX_MACRO clocks (stock diff-lpass-cdc: 0x00=01, 0x04=01; KEEP 0x0d0/0x0d4 at hardware 0x0e, DO NOT zero!)
        mmioWr32(txm.va, 0x00u, 1u);
        mmioWr32(txm.va, 0x04u, 1u);
        mmioWr32(txm.va, 0x42cu, (mmioRd32(txm.va, 0x42cu) & ~0x3fu) | 0x0au);
        IODelay(500);

        // 3. va_swr_ctrl(0x7630000) master init with stock frame ctrl 0x0005000f (row=5, col=15) & master port en 0x00100001
        mmioWr32(swr.va, 0x0008u, 1u); IOSleep(1);
        mmioWr32(swr.va, 0x101cu, 0x0005000fu);
        mmioWr32(swr.va, 0x105cu, 0x0005000fu);
        mmioWr32(swr.va, 0x0500u, 1u);
        mmioWr32(swr.va, 0x1048u, 0x03bfff00u);
        mmioWr32(swr.va, 0x0018u, 1u);
        mmioWr32(swr.va, 0x5060u, 1u);
        mmioWr32(swr.va, 0x0314u, 7u | (1u << 31));
        mmioWr32(swr.va, 0x0004u, 1u); mmioWr32(swr.va, 0x0004u, 2u);
        mmioWr32(swr.va, 0x5008u, 0xffffffffu); mmioWr32(swr.va, 0x5004u, 0x001dfdfdu);
        mmioWr32(swr.va, 0x0004u, 3u);
        for (unsigned i = 0; i < 100u && !(mmioRd32(swr.va, 0x5064u) & 1u); ++i) IOSleep(1);

        wcdDev = 0;
        for (unsigned ms = 0; ms < 50u && !wcdDev; ++ms) {
            uint32_t slv = mmioRd32(swr.va, 0x1090u);
            for (unsigned m = 1u; m <= 11u; ++m) {
                if (((slv >> (2u * m)) & 3u) == 0u) continue;
                uint32_t id1 = mmioRd32(swr.va, 0x0530u + 8u * m);
                uint32_t id2 = mmioRd32(swr.va, 0x0534u + 8u * m);
                uint32_t mfg  = ((id1 >> 16) & 0xffu) | (((id1 >> 8) & 0xffu) << 8);
                uint32_t part = (id2 & 0xffu) | (((id1 >> 24) & 0xffu) << 8);
                if (mfg == 0x0217u && part == 0x0110u) { wcdDev = m; break; }
            }
            if (!wcdDev) IOSleep(10);
        }
        if (!wcdDev) {
            sm8845_usbcon_printf("[s6] mic cap FAILED: WCD9378 not enumerated on swr2\r\n");
            rstW.close(); va.close(); txm.close(); swr.close(); lpi.close();
            return;
        }
        gMicCap.lastWcdDev = wcdDev;
    }

    uint8_t pkt[GPR_MAX_PACKET];
    uint32_t tok = 800u, st = 0, op = 0;
    const ArFormat fmt = { 48000u, 16u, static_cast<uint16_t>(nch) };
    uint32_t n = ar_open_mic_device(pkt, sizeof(pkt), kMicCapPort, ++tok);
    bool ok = (opd2515_adsp_send_gpr_sync(pkt, n, "OPEN(mic)", &st, &op) == 0);
    n = ar_open_capture_stream(pkt, sizeof(pkt), kMicCapPort, ++tok);
    ok = ok && (opd2515_adsp_send_gpr_sync(pkt, n, "OPEN(cap)", &st, &op) == 0);

    if (!skipHwInit && ok) {
        SwrPager pg;
        int32_t m0 = swrSdcaRead8(swr.va, wcdDev, 0x40100060u, pg);
        int32_t m1 = swrSdcaRead8(swr.va, wcdDev, 0x40100061u, pg);
        int32_t p0 = swrSdcaRead8(swr.va, wcdDev, 0x40100068u, pg);
        int32_t p1 = swrSdcaRead8(swr.va, wcdDev, 0x40100069u, pg);
        sm8845_usbcon_printf("[s6] WCD9378 SDCA ID (dev=%u): manu=%02x%02x part=%02x%02x\r\n",
                             wcdDev, m0 & 0xff, m1 & 0xff, p0 & 0xff, p1 & 0xff);

        // 4. WCD9378 io_init + class_load (SDCA paged registers)
        int32_t efuse16 = swrSdcaRead8(swr.va, wcdDev, 0x401804c0u, pg);
        ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x40180058u, 0x03u, (efuse16 == 0) ? 0x03u : 0x01u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180103u, 0x0eu, 0x0eu, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180103u, 0x80u, 0x80u, pg);
        IOSleep(1);
        ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x40180103u, 0x40u, 0x40u, pg);
        IOSleep(1);
        ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x40180029u, 0xf0u, 0xb0u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180001u, 0x80u, 0x80u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180001u, 0x40u, 0x40u, pg);
        IOSleep(10);
        ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x40180001u, 0x40u, 0x00u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180417u, 0x01u, 0x01u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x4018007bu, 0x80u, 0x80u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180465u, 0x18u, 0x10u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180466u, 0x18u, 0x10u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x4018006cu, 0x07u, 0x01u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x4018006fu, 0x07u, 0x01u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180072u, 0x07u, 0x01u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x401805b0u, 0x03u, 0x01u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x401805b1u, 0x03u, 0x02u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x401805b2u, 0x03u, 0x03u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180501u, 0x0fu, 0x00u, pg);

        // FUNC_ACT 0->1 for SmartAMP, SmartJACK, SmartMIC0(AMIC1)/1(AMIC3)/2(AMIC4)
        ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x40880008u, 0x00u, pg) &&
                   swrSdcaWrite8(swr.va, wcdDev, 0x40880008u, 0x01u, pg);
        IOSleep(20);
        ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x40880000u, 0xffu, pg) &&
                   swrSdcaWrite8(swr.va, wcdDev, 0x40c80008u, 0x00u, pg) &&
                   swrSdcaWrite8(swr.va, wcdDev, 0x40c80008u, 0x01u, pg);
        IOSleep(30);
        ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x40c00008u, 0xffu, 0x02u, pg) &&
                   swrSdcaWrite8(swr.va, wcdDev, 0x40c80000u, 0xffu, pg);
        for (uint32_t fi = 0; fi < 3u && ok; ++fi) {
            uint32_t fbase = 0x41000000u + fi * 0x400000u;
            ok = swrSdcaWrite8(swr.va, wcdDev, fbase + 0x80008u, 0x00u, pg) &&
                 swrSdcaWrite8(swr.va, wcdDev, fbase + 0x80008u, 0x01u, pg);
            IOSleep(5);
            ok = ok && swrSdcaWrite8(swr.va, wcdDev, fbase + 0x80000u, 0xffu, pg);
        }

        // 5. Stock OPD2515 WCD9378 recording diff (diff-wcd9378-codec.txt.patch):
        //    AMIC1 -> ADC1(DP1, SmartMIC0 0x41000000, lane 0): 0x4018012e=0x01, 0x41000098=0xf1, 0x410000a0=0x01, 0x410003a0=0x01, 0x41000108=0x00
        //    AMIC4 -> ADC3(DP3, SmartMIC2 0x41800000, lane 1): 0x4018012f=0x23, 0x418000a0=0x01, 0x418003a0=0x01, 0x41800108=0x00
        bool useAmic1 = (amic == 0u || amic == 1u);
        bool useAmic4 = (amic == 0u || amic == 4u);
        bool useAmic2 = (amic == 2u);
        bool useAmic3 = (amic == 3u);

        if (useAmic1) ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x4018012eu, 0x01u, pg);
        if (useAmic4) ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x4018012fu, 0x23u, pg);
        if (useAmic2) ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x4018012eu, 0x38u, 0x10u, pg);
        if (useAmic3) ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x4018012eu, 0x38u, 0x18u, pg);

        // Always enable MICBIAS1 (0x41000098 = 0xf1, powers both AMIC1 & AMIC4 on OPD2515!)
        ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x41000098u, 0xf1u, pg) &&
                   swrSdcaUpdate8(swr.va, wcdDev, 0x40180501u, 0x0fu, useAmic2 ? 0x01u : 0x00u, pg);
        if (useAmic1) {
            ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x410000a0u, 0x01u, pg) && // ADC_HIFI (stock=0x01!)
                       swrSdcaWrite8(swr.va, wcdDev, 0x410003a0u, 0x01u, pg) &&
                       swrSdcaWrite8(swr.va, wcdDev, 0x41000108u, 0x00u, pg);   // PDE PS0
        }
        if (useAmic4) {
            ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x418000a0u, 0x01u, pg) &&
                       swrSdcaWrite8(swr.va, wcdDev, 0x418003a0u, 0x01u, pg) &&
                       swrSdcaWrite8(swr.va, wcdDev, 0x41800108u, 0x00u, pg);   // PDE PS0
        }
        if (useAmic3) {
            ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x41400098u, 0xf1u, pg) &&
                       swrSdcaWrite8(swr.va, wcdDev, 0x414000a0u, 0x01u, pg) &&
                       swrSdcaWrite8(swr.va, wcdDev, 0x414003a0u, 0x01u, pg) &&
                       swrSdcaWrite8(swr.va, wcdDev, 0x41400108u, 0x00u, pg);
        }
        if (useAmic2) {
            ok = ok && swrSdcaWrite8(swr.va, wcdDev, 0x40c00798u, 0xf1u, pg) &&
                       swrSdcaWrite8(swr.va, wcdDev, 0x40c007a0u, 0x01u, pg) &&
                       swrSdcaWrite8(swr.va, wcdDev, 0x40c00808u, 0x00u, pg);
        }
        IODelay(800);
        // Raw SCP clock + SDW_SCP_COMMIT (0x4C)
        ok = ok && swrFifoWrite8(swr.va, wcdDev, 0xe0u, 0x01u, pg.cmdId) &&
                   swrFifoWrite8(swr.va, wcdDev, 0xf0u, 0x01u, pg.cmdId) &&
                   swrFifoWrite8(swr.va, wcdDev, 0x4du, 0x01u, pg.cmdId) &&
                   swrFifoWrite8(swr.va, wcdDev, 0x62u, 0x02u, pg.cmdId) &&
                   swrFifoWrite8(swr.va, wcdDev, 0x72u, 0x02u, pg.cmdId) &&
                   swrFifoWrite8(swr.va, wcdDev, 0x4cu, 0x02u, pg.cmdId);
        // +18 dB analog gain (0x0e=ADC1, 0x0f=ADC2, 0x10=ADC3; stock default=0x20=0dB, bump slightly if needed via swr w)
        if (useAmic1) ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x4018000eu, 0x1fu, 12u, pg);
        if (useAmic4) ok = ok && swrSdcaUpdate8(swr.va, wcdDev, 0x40180010u, 0x1fu, 12u, pg);

        int32_t ps0 = -1, ps2 = -1;
        for (unsigned r = 0; r < 25u; ++r) {
            if (useAmic1) ps0 = swrSdcaRead8(swr.va, wcdDev, 0x41080100u, pg);
            if (useAmic4) ps2 = swrSdcaRead8(swr.va, wcdDev, 0x41880100u, pg);
            if ((!useAmic1 || ps0 == 0) && (!useAmic4 || ps2 == 0)) break;
            IODelay(500);
        }
        sm8845_usbcon_printf("[s6] WCD9378 SDCA PS0: smic0=0x%02x smic2=0x%02x seqTx=%02x/%02x/%02x mux12=0x%02x mux3=0x%02x\r\n",
                             ps0 & 0xff, ps2 & 0xff,
                             swrSdcaRead8(swr.va, wcdDev, 0x40180592u, pg) & 0xff,
                             swrSdcaRead8(swr.va, wcdDev, 0x40180593u, pg) & 0xff,
                             swrSdcaRead8(swr.va, wcdDev, 0x40180594u, pg) & 0xff,
                             swrSdcaRead8(swr.va, wcdDev, 0x4018012eu, pg) & 0xff,
                             swrSdcaRead8(swr.va, wcdDev, 0x4018012fu, pg) & 0xff);

        // 6. Exact stock va_swr_ctrl + wcd9378-slave-223 DP1 (lane 0) & DP3 (lane 1) setup (diff-va_swr_ctrl + diff-wcd9378-slave-223!)
        auto swrBankSwitch = [&](uint32_t targetBank, const char *why) -> bool {
            uint32_t fcOff = 0x101cu + 0x40u * targetBank;
            mmioWr32(swr.va, fcOff, 0x0005000fu); // exact stock Android frame_ctrl (row=5, col=15)
            uint32_t scpFc = 0x60u + 0x10u * targetBank;
            mmioWr32(swr.va, 0x5020u, scpFc | (0xfu << 16) | (15u << 20) | (0x0fu << 24));
            for (unsigned i = 0; i < 30u && ((mmioRd32(swr.va, 0x5050u) >> 8) & 0x1fu); ++i) IODelay(200);
            uint32_t cur = mmioRd32(swr.va, 0x104cu) & 1u;
            for (unsigned i = 0; i < 200u && cur != targetBank; ++i) {
                IODelay(250);
                cur = mmioRd32(swr.va, 0x104cu) & 1u;
                if (mmioRd32(swr.va, 0x5000u) & (1u << 10)) break;
            }
            if (mmioRd32(swr.va, 0x5000u) & (1u << 10)) mmioWr32(swr.va, 0x5008u, 1u << 10);
            cur = mmioRd32(swr.va, 0x104cu) & 1u;
            sm8845_usbcon_printf("[s6] swr2 bank switch (%s): cur=%u want=%u (%s)\r\n",
                                 why, cur, targetBank, (cur == targetBank) ? "OK" : "MISS");
            return cur == targetBank;
        };

        uint32_t curBank = mmioRd32(swr.va, 0x104cu) & 1u;
        uint32_t b1 = curBank ^ 1u;
        uint32_t b2 = curBank;
        mmioWr32(swr.va, 0x0014u, 0x00100001u); // exact stock master port enable!

        for (uint32_t bk = 0; bk < 2u && ok; ++bk) {
            uint16_t sb = static_cast<uint16_t>(bk * 0x10u);
            ok = swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0xe0u + sb), 1u, pg.cmdId);
            if (useAmic1) {
                // DP1 (AMIC1): slave 0x120=1, 0x122=1, 0x124=1, 0x128=0(lane 0); master 0x1224=0x01000101, 0x1228=0, 0x1234=0xf0
                ok = ok && swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x122u + sb), 0x01u, pg.cmdId) &&
                           swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x124u + sb), 0x01u, pg.cmdId) &&
                           swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x128u + sb), 0x00u, pg.cmdId);
                mmioWr32(swr.va, 0x1224u + 0x40u * bk, 0x01000101u);
                mmioWr32(swr.va, 0x1228u + 0x40u * bk, 0x00u);
                mmioWr32(swr.va, 0x1234u + 0x40u * bk, 0xf0u);
            }
            if (useAmic4) {
                // DP3 (AMIC4): slave 0x320=1, 0x322=1, 0x324=0, 0x328=1(lane 1); master 0x1424=0x01000001, 0x1428=1, 0x1434=0xf0
                ok = ok && swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x322u + sb), 0x01u, pg.cmdId) &&
                           swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x324u + sb), 0x00u, pg.cmdId) &&
                           swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x328u + sb), 0x01u, pg.cmdId);
                mmioWr32(swr.va, 0x1424u + 0x40u * bk, 0x01000001u);
                mmioWr32(swr.va, 0x1428u + 0x40u * bk, 0x01u);
                mmioWr32(swr.va, 0x1434u + 0x40u * bk, 0xf0u);
            }
            if (useAmic2 || useAmic3) {
                ok = ok && swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x222u + sb), 0x01u, pg.cmdId) &&
                           swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x224u + sb), 0x00u, pg.cmdId) &&
                           swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x228u + sb), 0x00u, pg.cmdId);
                mmioWr32(swr.va, 0x1324u + 0x40u * bk, 0x01000001u);
                mmioWr32(swr.va, 0x1328u + 0x40u * bk, 0x00u);
                mmioWr32(swr.va, 0x1334u + 0x40u * bk, 0xf0u);
            }
        }
        mmioWr32(swr.va, 0x102cu, 0xffffffffu);
        ok = ok && swrBankSwitch(b1, "prepare");
        for (uint32_t bk = 0; bk < 2u && ok; ++bk) {
            uint16_t sb = static_cast<uint16_t>(bk * 0x10u);
            if (useAmic1) ok = ok && swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x120u + sb), 0x01u, pg.cmdId);
            if (useAmic4) ok = ok && swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x320u + sb), 0x01u, pg.cmdId);
            if (useAmic2 || useAmic3) ok = ok && swrFifoWrite8(swr.va, wcdDev, static_cast<uint16_t>(0x220u + sb), 0x01u, pg.cmdId);
        }
        ok = ok && swrBankSwitch(b2, "enable");
    }

    // 7. Back-end CFG + PREP(AR_SG_MIC) (flags bit1=24-bit HW EP matching backend_conf.xml, MFC outputs 16-bit to macOS)
    const ArFormat hwFmt = { 48000u, static_cast<uint16_t>((flags & 2u) ? 24u : 16u), static_cast<uint16_t>(nch) };
    n = ar_config_mic_device_ex(pkt, sizeof(pkt), kMicCapPort, ++tok, &hwFmt, intfType, intfIdx, chMask);
    ok = ok && (opd2515_adsp_send_gpr_sync(pkt, n, "CFG(mic)", &st, &op) == 0);
    n = ar_graph_command(pkt, sizeof(pkt), kMicCapPort, ++tok, AR_OP_GRAPH_PREPARE, AR_SG_MIC);
    ok = ok && (opd2515_adsp_send_gpr_sync(pkt, n, "PREP(mic)", &st, &op) == 0);

    // 8. Exact stock TX_MACRO(0x6ae0000) recording setup (diff-lpass-cdc.txt.patch!)
    if (!skipHwInit && ok) {
        auto configTxDec = [&](uint32_t decIdx) {
            uint32_t base = 0x400u + decIdx * 0x80u;
            uint32_t adpt = 0x800u + decIdx * 0x80u;
            mmioWr32(txm.va, base + 0x04u, 0x00u); // stock=0x00 (was 0x10 in idle!)
            mmioWr32(txm.va, base + 0x0cu, 0x00u); // VOL_CTL = 0 dB
            mmioWr32(txm.va, base + 0x30u, 0x01u); // stock=0x01 (was 0x03 in idle!)
            // live.dts adapt-tuning-reg-values + diff-lpass-cdc
            mmioWr32(txm.va, adpt + 0x00u, 0x41u); // stock=0x41 (was 0x51 in idle!)
            mmioWr32(txm.va, adpt + 0x10u, 0x4cu);
            mmioWr32(txm.va, adpt + 0x14u, 0x1du);
            mmioWr32(txm.va, adpt + 0x18u, 0x7cu);
            mmioWr32(txm.va, adpt + 0x1cu, 0x3cu);
            mmioWr32(txm.va, adpt + 0x20u, 0x67u);
            mmioWr32(txm.va, adpt + 0x24u, 0x16u);
            mmioWr32(txm.va, adpt + 0x28u, 0x03u);
            mmioWr32(txm.va, adpt + 0x34u, 0x59u);
            mmioWr32(txm.va, adpt + 0x38u, 0x06u);
            mmioWr32(txm.va, base + 0x00u, 0x24u); // 48kHz + CLK_EN=1, unmuted!
        };
        if (amic == 0u) {
            // Exact stock Android 2-mic stereo: DEC0=SWR_MIC8(AMIC4), DEC1=SWR_MIC0(AMIC1)
            mmioWr32(txm.va, 0x100u, 0x09u);
            mmioWr32(txm.va, 0x104u, 0x01u);
            mmioWr32(txm.va, 0x108u, 0x01u);
            mmioWr32(txm.va, 0x10cu, 0x01u);
            configTxDec(0u);
            configTxDec(1u);
        } else {
            uint32_t smicVal = (amic == 4u) ? 0x09u : ((amic == 1u) ? 0x01u : 0x05u);
            mmioWr32(txm.va, 0x100u, smicVal);
            mmioWr32(txm.va, 0x108u, 0x01u);
            configTxDec(0u);
        }
    }

    // 9. Front-end CFG (MFC / CNV / ENC) + PREP + START(AR_SG_CAPTURE), submit 4x7680B ar_read, THEN START(AR_SG_MIC)
    n = ar_config_capture_mfc(pkt, sizeof(pkt), kMicCapPort, ++tok, &fmt);
    ok = ok && (opd2515_adsp_send_gpr_sync(pkt, n, "CFG(cap_mfc)", &st, &op) == 0);
    n = ar_config_capture_cnv(pkt, sizeof(pkt), kMicCapPort, ++tok, &fmt);
    ok = ok && (opd2515_adsp_send_gpr_sync(pkt, n, "CFG(cap_cnv)", &st, &op) == 0);
    n = ar_config_capture_enc(pkt, sizeof(pkt), kMicCapPort, ++tok, &fmt);
    ok = ok && (opd2515_adsp_send_gpr_sync(pkt, n, "CFG(cap_enc)", &st, &op) == 0);
    n = ar_graph_command(pkt, sizeof(pkt), kMicCapPort, ++tok, AR_OP_GRAPH_PREPARE, AR_SG_CAPTURE);
    ok = ok && (opd2515_adsp_send_gpr_sync(pkt, n, "PREP(cap)", &st, &op) == 0);
    n = ar_graph_command(pkt, sizeof(pkt), kMicCapPort, ++tok, AR_OP_GRAPH_START, AR_SG_CAPTURE);
    ok = ok && (opd2515_adsp_send_gpr_sync(pkt, n, "START(cap)", &st, &op) == 0);
    if (!ok) {
        sm8845_usbcon_printf("[s6] mic cap FAILED during WCD9378/AudioReach setup\r\n");
        rstW.close(); va.close(); txm.close(); swr.close(); lpi.close();
        return;
    }

    gMicCap.donePeriods = 0; gMicCap.askedPeriods = 0; gMicCap.errCount = 0;
    gMicCap.peak = 0; gMicCap.peakCh0 = 0; gMicCap.peakCh1 = 0;
    gMicCap.absSum = 0; gMicCap.sampleCount = 0; gMicCap.nonZero = 0;
    gMicCap.maxPeriods = 25u;
    __atomic_store_n(&gMicCap.stopReq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gMicCap.liveMode, liveContinuous ? 1u : 0u, __ATOMIC_RELEASE);
    opd2515_adsp_set_read_done_cb(micCapReadDoneCb);
    __atomic_store_n(&gMicCap.active, 1u, __ATOMIC_RELEASE);

    for (uint32_t slot = 0; slot < kMicCapSlots; ++slot) {
        bzero(gMicCap.dmaVa + kMicCapOffset + slot * kMicCapStride, kMicCapBytes);
        invDcacheRange(gMicCap.dmaVa + kMicCapOffset + slot * kMicCapStride, kMicCapBytes);
        uint32_t rtok = __atomic_fetch_add(&gMicCap.askedPeriods, 1u, __ATOMIC_RELAXED);
        n = ar_read(pkt, sizeof(pkt), kMicCapPort, rtok,
                    gMicCap.dspAddr + kMicCapOffset + static_cast<uint64_t>(slot) * kMicCapStride,
                    gMicCap.mapHandle, kMicCapBytes);
        (void)opd2515_adsp_send_gpr_raw(pkt, n);
    }
    n = ar_graph_command(pkt, sizeof(pkt), kMicCapPort, ++tok, AR_OP_GRAPH_START, AR_SG_MIC);
    (void)opd2515_adsp_send_gpr_sync(pkt, n, "START(mic)", &st, &op);
    sm8845_usbcon_printf("[s6] mic diag: cb7_fsr=0x%x swr(14/101c/1224/1424)=%x/%x/%x/%x txm(00/04/100..10c/400/404/430)=%x/%x/%x,%x,%x,%x/%x/%x/%x va(00/04/08/80)=%x/%x/%x/%x\r\n",
                         opd2515_adsp_get_cb7_fsr(),
                         mmioRd32(swr.va, 0x0014u), mmioRd32(swr.va, 0x101cu),
                         mmioRd32(swr.va, 0x1224u), mmioRd32(swr.va, 0x1424u),
                         mmioRd32(txm.va, 0x00u), mmioRd32(txm.va, 0x04u),
                         mmioRd32(txm.va, 0x100u), mmioRd32(txm.va, 0x104u),
                         mmioRd32(txm.va, 0x108u), mmioRd32(txm.va, 0x10cu),
                         mmioRd32(txm.va, 0x400u), mmioRd32(txm.va, 0x404u), mmioRd32(txm.va, 0x430u),
                         mmioRd32(va.va, 0x00u), mmioRd32(va.va, 0x04u), mmioRd32(va.va, 0x08u), mmioRd32(va.va, 0x80u));

    if (liveContinuous) {
        sm8845_usbcon_printf("[s6] WCD9378 LIVE -> streaming into macOS \"Mic\" (use `s6 mic stop` to halt)\r\n");
        while (!__atomic_load_n(&gMicCap.stopReq, __ATOMIC_ACQUIRE)) {
            IOSleep(100);
        }
    } else {
        for (unsigned w = 0; w < 300u && __atomic_load_n(&gMicCap.donePeriods, __ATOMIC_ACQUIRE) < gMicCap.maxPeriods; ++w) {
            IOSleep(10);
        }
    }

    // 10. Clean stop (BE AR_SG_MIC first, then FE AR_SG_CAPTURE)
    __atomic_store_n(&gMicCap.active, 0u, __ATOMIC_RELEASE);
    opd2515_adsp_set_read_done_cb(nullptr);
    IOSleep(40);
    static const uint32_t kDown[2] = { AR_SG_MIC, AR_SG_CAPTURE };
    for (uint32_t sg : kDown) {
        n = ar_graph_command(pkt, sizeof(pkt), kMicCapPort, ++tok, AR_OP_GRAPH_STOP, sg);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "STOP(mic)", &st, &op);
        n = ar_graph_command(pkt, sizeof(pkt), kMicCapPort, ++tok, AR_OP_GRAPH_CLOSE, sg);
        (void)opd2515_adsp_send_gpr_sync(pkt, n, "CLOSE(mic)", &st, &op);
    }
    uint64_t mean = gMicCap.sampleCount ? (gMicCap.absSum / gMicCap.sampleCount) : 0ULL;
    sm8845_usbcon_printf("[s6] WCD9378 mic capture done: periods=%u/%u errs=%u samples=%llu peak=%d (ch0=%d ch1=%d) mean=%llu nonZero=%llu\r\n",
                         gMicCap.donePeriods, gMicCap.askedPeriods, gMicCap.errCount,
                         (unsigned long long)gMicCap.sampleCount, gMicCap.peak,
                         gMicCap.peakCh0, gMicCap.peakCh1,
                         (unsigned long long)mean, (unsigned long long)gMicCap.nonZero);
    rstW.close(); va.close(); txm.close(); swr.close(); lpi.close();
}

// ============================================================================
// PART 4: WHITELISTED HOT-DEBUG REGISTER PRIMITIVES (`swr`, `txm`, `vam`, `swrm`)
// Read-only first; strict offset whitelists; PRM clock guard before LPASS MMIO!
// ============================================================================
struct RegDebugReq {
    uint32_t kind;   // 1=swr, 2=txm, 3=vam, 4=swrm
    uint32_t op;     // 0=dump, 1=read, 2=write
    uint32_t dev;
    uint32_t reg;
    uint32_t val;
};
RegDebugReq gRegDbgReq = {};

void runRegDebugCmd() {
    RegDebugReq r = gRegDbgReq;
    if (opd2515_adsp_trigger_boot() != 0) {
        sm8845_usbcon_printf("[dbg] REFUSED: ADSP not up (cannot touch LPASS/SWR MMIO safely)\r\n");
        return;
    }
    if (!micPrmVoteAll(true)) {
        sm8845_usbcon_printf("[dbg] REFUSED: PRM clock vote failed\r\n");
        return;
    }
    if (r.kind == 2u) { // txm @ 0x06AE0000 (whitelisted <= 0x0bbc, 4B aligned)
        Window w;
        if (!w.open(kTxMacroPhys, 0x4000, r.op != 2u)) { sm8845_usbcon_printf("[txm] map failed\r\n"); return; }
        if (r.op == 0u) {
            static const uint32_t kOffs[] = {
                0x00,0x04,0x08,0x88,0xa4,0xc0,0xc4,0xc8,0xcc,0xd0,0xd4,
                0x100,0x104,0x108,0x10c,
                0x400,0x404,0x408,0x40c,0x418,0x42c,0x430,
                0x480,0x484,0x488,0x48c,0x498,0x4b0,
                0x800,0x810,0x814,0x818,0x81c,0x820,0x824,0x828,0x834,0x838,
                0x880,0x890,0x894,0x898,0x89c,0x8a0,0x8a4,0x8a8,0x8b4,0x8b8
            };
            sm8845_usbcon_printf("[txm] tx-macro(0x6ae0000) dump:\r\n");
            for (unsigned i = 0; i < sizeof(kOffs)/sizeof(kOffs[0]); ++i) {
                sm8845_usbcon_printf("%s0x%03x=%02x", (i % 8u == 0u) ? "[txm]  " : " ", kOffs[i], mmioRd32(w.va, kOffs[i]) & 0xffu);
                if (i % 8u == 7u || i + 1u == sizeof(kOffs)/sizeof(kOffs[0])) sm8845_usbcon_printf("\r\n");
            }
        } else if ((r.reg & 3u) || r.reg > 0x0bbcu) {
            sm8845_usbcon_printf("[txm] REFUSED: off 0x%x out of whitelist (0..0xbbc, 4B aligned)\r\n", r.reg);
        } else if (r.op == 1u) {
            sm8845_usbcon_printf("[txm] r 0x%03x -> 0x%08x\r\n", r.reg, mmioRd32(w.va, r.reg));
        } else {
            uint32_t old = mmioRd32(w.va, r.reg);
            mmioWr32(w.va, r.reg, r.val);
            sm8845_usbcon_printf("[txm] w 0x%03x: 0x%08x -> 0x%08x (rb=0x%08x)\r\n", r.reg, old, r.val, mmioRd32(w.va, r.reg));
        }
        w.close();
    } else if (r.kind == 3u) { // vam @ 0x07660000 (whitelisted <= 0x05a8, 4B aligned)
        Window w;
        if (!w.open(kVaMacroPhys, 0x4000, r.op != 2u)) { sm8845_usbcon_printf("[vam] map failed\r\n"); return; }
        if (r.op == 0u) {
            static const uint32_t kOffs[] = { 0x00,0x04,0x08,0x80,0x84,0x88,0xd0,0xd4,0xd8,0x100,0x104,0x108,0x400,0x404,0x430 };
            sm8845_usbcon_printf("[vam] va-macro(0x7660000) dump:");
            for (unsigned i = 0; i < sizeof(kOffs)/sizeof(kOffs[0]); ++i) {
                sm8845_usbcon_printf(" %03x=%02x", kOffs[i], mmioRd32(w.va, kOffs[i]) & 0xffu);
            }
            sm8845_usbcon_printf("\r\n");
        } else if ((r.reg & 3u) || r.reg > 0x05a8u) {
            sm8845_usbcon_printf("[vam] REFUSED: off 0x%x out of whitelist (0..0x5a8, 4B aligned)\r\n", r.reg);
        } else if (r.op == 1u) {
            sm8845_usbcon_printf("[vam] r 0x%03x -> 0x%08x\r\n", r.reg, mmioRd32(w.va, r.reg));
        } else {
            uint32_t old = mmioRd32(w.va, r.reg);
            mmioWr32(w.va, r.reg, r.val);
            sm8845_usbcon_printf("[vam] w 0x%03x: 0x%08x -> 0x%08x (rb=0x%08x)\r\n", r.reg, old, r.val, mmioRd32(w.va, r.reg));
        }
        w.close();
    } else if (r.kind == 4u) { // swrm @ 0x07630000 (whitelisted <= 0x5100, 4B aligned)
        Window w;
        if (!w.open(kSwr2Phys, 0x10000, r.op != 2u)) { sm8845_usbcon_printf("[swrm] map failed\r\n"); return; }
        if (r.op == 0u) {
            static const uint32_t kOffs[] = {
                0x000,0x004,0x010,0x014,0x018,0x100,0x500,
                0x101c,0x1048,0x104c,0x105c,0x1090,
                0x1224,0x1228,0x1234,0x1264,0x1268,0x1274,
                0x1424,0x1428,0x1434,0x1464,0x1468,0x1474,
                0x5000,0x5004,0x5050,0x5054,0x5060,0x5064
            };
            sm8845_usbcon_printf("[swrm] va_swr_ctrl(0x7630000) dump:\r\n");
            for (unsigned i = 0; i < sizeof(kOffs)/sizeof(kOffs[0]); ++i) {
                sm8845_usbcon_printf("%s0x%04x=%08x", (i % 4u == 0u) ? "[swrm]  " : " ", kOffs[i], mmioRd32(w.va, kOffs[i]));
                if (i % 4u == 3u || i + 1u == sizeof(kOffs)/sizeof(kOffs[0])) sm8845_usbcon_printf("\r\n");
            }
        } else if ((r.reg & 3u) || r.reg > 0x5100u) {
            sm8845_usbcon_printf("[swrm] REFUSED: off 0x%x out of whitelist (0..0x5100, 4B aligned)\r\n", r.reg);
        } else if (r.op == 1u) {
            sm8845_usbcon_printf("[swrm] r 0x%04x -> 0x%08x\r\n", r.reg, mmioRd32(w.va, r.reg));
        } else {
            uint32_t old = mmioRd32(w.va, r.reg);
            mmioWr32(w.va, r.reg, r.val);
            sm8845_usbcon_printf("[swrm] w 0x%04x: 0x%08x -> 0x%08x (rb=0x%08x)\r\n", r.reg, old, r.val, mmioRd32(w.va, r.reg));
        }
        w.close();
    } else if (r.kind == 1u) { // swr (WCD9378 SCP/SDCA via swr2 FIFO)
        Window swr;
        if (!swr.open(kSwr2Phys, 0x10000)) { sm8845_usbcon_printf("[swr] map failed\r\n"); return; }
        uint32_t dev = r.dev ? r.dev : gMicCap.lastWcdDev;
        if (dev < 1u || dev > 11u) { sm8845_usbcon_printf("[swr] REFUSED: dev=%u out of 1..11\r\n", dev); swr.close(); return; }
        SwrPager pg;
        if (r.op == 0u) {
            static const uint32_t kRegs[] = {
                0x0050,0x0051,0x0052,0x0053,0x00e0,0x00f0,
                0x0120,0x0122,0x0124,0x0128,0x0130,0x0132,0x0134,0x0138,
                0x0320,0x0322,0x0324,0x0328,0x0330,0x0332,0x0334,0x0338,
                0x4018000eu,0x40180010u,0x4018012eu,0x4018012fu,0x40180501u,0x40180592u,0x40180593u,0x40180594u,
                0x41000098u,0x410000a0u,0x41000108u,0x410003a0u,0x41080100u,
                0x418000a0u,0x41800108u,0x418003a0u,0x41880100u
            };
            sm8845_usbcon_printf("[swr] WCD9378 dev=%u dump:\r\n", dev);
            for (unsigned i = 0; i < sizeof(kRegs)/sizeof(kRegs[0]); ++i) {
                int32_t v = swrSdcaRead8(swr.va, dev, kRegs[i], pg);
                sm8845_usbcon_printf("%s0x%08x=%02x", (i % 4u == 0u) ? "[swr]  " : " ", kRegs[i], v >= 0 ? (v & 0xff) : 0xee);
                if (i % 4u == 3u || i + 1u == sizeof(kRegs)/sizeof(kRegs[0])) sm8845_usbcon_printf("\r\n");
            }
        } else if (r.op == 1u) {
            int32_t v = swrSdcaRead8(swr.va, dev, r.reg, pg);
            sm8845_usbcon_printf("[swr] r dev=%u 0x%08x -> %s0x%02x (raw=%d)\r\n", dev, r.reg, v < 0 ? "ERR " : "", v & 0xff, v);
        } else {
            int32_t old = swrSdcaRead8(swr.va, dev, r.reg, pg);
            bool ok = swrSdcaWrite8(swr.va, dev, r.reg, static_cast<uint8_t>(r.val & 0xffu), pg);
            int32_t rb = swrSdcaRead8(swr.va, dev, r.reg, pg);
            sm8845_usbcon_printf("[swr] w dev=%u 0x%08x: 0x%02x -> 0x%02x (ok=%u rb=0x%02x)\r\n",
                                 dev, r.reg, old & 0xff, r.val & 0xffu, ok ? 1u : 0u, rb & 0xff);
        }
        swr.close();
    }
}

void runMicSwrEnumProbe() {
    sm8845_usbcon_printf("\r\n[s6] === Stage-E Mic SoundWire (swr2@0x7630000) + WCD9378 Enumeration Probe ===\r\n");
    if (opd2515_adsp_trigger_boot() != 0) {
        sm8845_usbcon_printf("[s6] mic swr REFUSED: ADSP not up\r\n");
        return;
    }
    // 1. Vote WCD9378 rails (L15B_E0 1.8V, L1F_E0 1.2V, B1B_E0 BOB1) — kept on release
    if (opd2515_rpmh_vrm_vote("L15B_E0", 1800u, 5u, 1) != 0 ||
        opd2515_rpmh_vrm_vote("L1F_E0",  1200u, 5u, 1) != 0 ||
        opd2515_rpmh_vrm_vote("B1B_E0",     0u, 7u, 1) != 0) {
        sm8845_usbcon_printf("[s6] mic swr REFUSED: codec RPMh rail vote failed\r\n");
        return;
    }
    // 2. Release/pulse WCD9378 reset GPIO 186
    Window rstW;
    uint32_t rstOldCtl = 0, rstOldIo = 0;
    if (!rstW.open(kTlmmPhys + 186ULL * 0x1000ULL, 0x1000)) return;
    rstOldCtl = mmioRd32(rstW.va, 0x00u);
    rstOldIo  = mmioRd32(rstW.va, 0x04u);
    uint32_t rstCtl = (rstOldCtl & ~0x3ffu) | (1u << 6) | (1u << 9); // func=0, 4mA, bias=none, OE=1
    if (rstCtl & (1u << 11)) rstCtl |= (1u << 12);
    mmioWr32(rstW.va, 0x04u, 0u);
    mmioWr32(rstW.va, 0x00u, rstCtl);
    IODelay(50);
    mmioWr32(rstW.va, 0x04u, 2u); // HIGH (out of reset)
    IODelay(1000);
    sm8845_usbcon_printf("[s6] mic gpio186 pulsed -> ctl=0x%08x io=0x%08x (in=%u)\r\n",
                         mmioRd32(rstW.va, 0x00u), mmioRd32(rstW.va, 0x04u), mmioRd32(rstW.va, 0x04u) & 1u);

    // 3. PRM votes + VA fsgen + TX macro SWR clock
    if (!micPrmVoteAll(true)) {
        mmioWr32(rstW.va, 0x00u, rstOldCtl); mmioWr32(rstW.va, 0x04u, rstOldIo & 2u); rstW.close();
        micPrmVoteAll(false);
        return;
    }
    Window va, txm, swr, lpi;
    if (!va.open(kVaMacroPhys, 0x4000) || !txm.open(kTxMacroPhys, 0x4000) ||
        !swr.open(kSwr2Phys, 0x10000) || !lpi.open(kLpiTlmmPhys, 0x10000)) {
        va.close(); txm.close(); swr.close(); lpi.close();
        mmioWr32(rstW.va, 0x00u, rstOldCtl); mmioWr32(rstW.va, 0x04u, rstOldIo & 2u); rstW.close();
        micPrmVoteAll(false);
        return;
    }
    uint32_t fVa[4]  = { mmioRd32(va.va, 0x00u), mmioRd32(va.va, 0x04u), mmioRd32(va.va, 0x08u), mmioRd32(va.va, 0x80u) };
    uint32_t fTxm[3] = { mmioRd32(txm.va, 0x00u), mmioRd32(txm.va, 0x04u), mmioRd32(txm.va, 0x08u) };

    // VA macro fsgen + SWR clock (live.dts qcom,fs-gen-sequence)
    mmioWr32(va.va, 0x00u, fVa[0] | 1u);
    mmioWr32(va.va, 0x04u, 3u);
    mmioWr32(va.va, 0x04u, 1u);
    mmioWr32(va.va, 0x80u, fVa[3] | 2u);
    mmioWr32(va.va, 0x08u, fVa[2] | 2u);
    mmioWr32(va.va, 0x08u, fVa[2] | 3u);
    mmioWr32(va.va, 0x08u, (fVa[2] | 1u) & ~2u);

    // TX macro SWR clock
    mmioWr32(txm.va, 0x08u, fTxm[2] | 2u);
    mmioWr32(txm.va, 0x08u, fTxm[2] | 3u);
    mmioWr32(txm.va, 0x08u, (fTxm[2] | 1u) & ~2u);
    mmioWr32(txm.va, 0x90u, 1u);
    mmioWr32(txm.va, 0x00u, fTxm[0] | 1u);
    mmioWr32(txm.va, 0x04u, fTxm[1] | 1u);
    IODelay(500);

    uint32_t swrVer = mmioRd32(swr.va, 0x0000u);
    sm8845_usbcon_printf("[s6] swr2(0x7630000) COMP_HW_VERSION=0x%08x\r\n", swrVer);

    static const uint32_t kLpiPins[4] = { 0u, 1u, 2u, 14u };
    static const uint32_t kLpiPull[4] = { 0u, 2u, 2u, 2u }; // clk=none, data=bus-hold(2)
    uint32_t fLpi[4] = {};
    bool pinsSet = false, swrInited = false;
    uint32_t fFrame = 0, fMcpCfg = 0, fCompCfg = 0;

    if ((swrVer >> 24) == 0x02u) {
        bool usable = true;
        for (unsigned i = 0; i < 4u; ++i) {
            fLpi[i] = mmioRd32(lpi.va, kLpiPins[i] * 0x1000u);
            uint32_t fn = (fLpi[i] >> 2) & 0xfu;
            usable &= (fn == 0u || fn == 1u);
        }
        if (usable) {
            for (unsigned i = 0; i < 4u; ++i) {
                uint32_t v = (fLpi[i] & ~(0x3ffu | (3u << 11))) | kLpiPull[i] | (1u << 2) | (1u << 11);
                mmioWr32(lpi.va, kLpiPins[i] * 0x1000u, v);
            }
            pinsSet = true;
        }
        fFrame   = mmioRd32(swr.va, 0x101cu);
        fMcpCfg  = mmioRd32(swr.va, 0x1048u);
        fCompCfg = mmioRd32(swr.va, 0x0004u);

        mmioWr32(swr.va, 0x101cu, (1u << 3) | 7u); // 50 rows x 16 cols
        mmioWr32(swr.va, 0x0500u, 1u);             // auto enum
        mmioWr32(swr.va, 0x1048u, (fMcpCfg & ~(0x1fu << 17)) | (0x1fu << 17));
        mmioWr32(swr.va, 0x0018u, 1u);             // LINK_MANAGER_EE = CPU
        mmioWr32(swr.va, 0x5060u, 1u);             // V2 CLK_CTRL start
        mmioWr32(swr.va, 0x0314u, 7u | (1u << 31));// CMD_FIFO_CFG
        mmioWr32(swr.va, 0x0004u, 1u);
        mmioWr32(swr.va, 0x0004u, 2u);
        mmioWr32(swr.va, 0x5008u, 0xffffffffu);
        mmioWr32(swr.va, 0x0004u, 3u);
        swrInited = true;

        bool frames = false;
        for (unsigned i = 0; i < 100u && !frames; ++i) {
            frames = (mmioRd32(swr.va, 0x5064u) & 1u) != 0u;
            if (!frames) IODelay(500);
        }
        sm8845_usbcon_printf("[s6] swr2 frameGen=%u LINK_STATUS=0x%x COMP_PARAMS=0x%x MCP_STATUS=0x%x\r\n",
                             frames ? 1u : 0u, mmioRd32(swr.va, 0x5064u),
                             mmioRd32(swr.va, 0x0100u), mmioRd32(swr.va, 0x104cu));

        // Poll MCP_SLV_STATUS for 500 ms and decode any enumerated slaves
        uint32_t seen = 0, wcdDev = 0;
        for (unsigned ms = 0; ms < 50u; ++ms) {
            uint32_t slv = mmioRd32(swr.va, 0x1090u);
            for (unsigned m = 1u; m <= 11u; ++m) {
                uint32_t st = (slv >> (2u * m)) & 3u;
                if (st == 0u || (seen & (1u << m))) continue;
                seen |= (1u << m);
                uint32_t id1 = mmioRd32(swr.va, 0x0530u + 8u * m);
                uint32_t id2 = mmioRd32(swr.va, 0x0534u + 8u * m);
                uint64_t addr = static_cast<uint64_t>((id2 >> 8) & 0xffu) |
                                (static_cast<uint64_t>(id2 & 0xffu) << 8) |
                                (static_cast<uint64_t>((id1 >> 24) & 0xffu) << 16) |
                                (static_cast<uint64_t>((id1 >> 16) & 0xffu) << 24) |
                                (static_cast<uint64_t>((id1 >> 8) & 0xffu) << 32) |
                                (static_cast<uint64_t>(id1 & 0xffu) << 40);
                uint32_t sver = static_cast<uint32_t>((addr >> 44) & 0xfu);
                uint32_t uniq = static_cast<uint32_t>((addr >> 40) & 0xfu);
                uint32_t mfg  = static_cast<uint32_t>((addr >> 24) & 0xffffu);
                uint32_t part = static_cast<uint32_t>((addr >> 8) & 0xffffu);
                uint32_t cls  = static_cast<uint32_t>(addr & 0xffu);
                sm8845_usbcon_printf("[s6] swr2 SLAVE dev=%u st=%u: ver=%u mfg=0x%04x part=0x%04x uniq=%u cls=0x%02x %s\r\n",
                                     m, st, sver, mfg, part, uniq, cls,
                                     (mfg == 0x0217u && part == 0x0110u) ? "(WCD9378!)" : "");
                if (mfg == 0x0217u && part == 0x0110u) wcdDev = m;
            }
            if (wcdDev) break;
            IOSleep(10);
        }
        if (wcdDev) {
            uint32_t cid = 0;
            sm8845_usbcon_printf("[s6] WCD9378 (dev=%u) RO SCP DevID(0x50..0x55):", wcdDev);
            for (uint16_t r = 0x50u; r <= 0x55u; ++r) {
                int32_t v = swrFifoRead8(swr.va, wcdDev, r, cid);
                if (v >= 0) sm8845_usbcon_printf(" %02x", v & 0xff);
                else        sm8845_usbcon_printf(" ER(%d)", v);
            }
            sm8845_usbcon_printf("\r\n");
        } else {
            sm8845_usbcon_printf("[s6] swr2: no WCD9378 slave seen (MCP_SLV_STATUS=0x%x INT=0x%x)\r\n",
                                 mmioRd32(swr.va, 0x1090u), mmioRd32(swr.va, 0x5000u));
        }
    }

    // 4. Clean reversible teardown (keep RPMh votes)
    if (swrInited) {
        mmioWr32(swr.va, 0x0004u, fCompCfg);
        mmioWr32(swr.va, 0x5060u, 0u);
        mmioWr32(swr.va, 0x1048u, fMcpCfg);
        mmioWr32(swr.va, 0x101cu, fFrame);
    }
    if (pinsSet) {
        for (unsigned i = 0; i < 4u; ++i) mmioWr32(lpi.va, kLpiPins[i] * 0x1000u, fLpi[i]);
    }
    mmioWr32(txm.va, 0x08u, fTxm[2]); mmioWr32(txm.va, 0x04u, fTxm[1]); mmioWr32(txm.va, 0x00u, fTxm[0]);
    mmioWr32(va.va, 0x08u, fVa[2]); mmioWr32(va.va, 0x00u, fVa[0]); mmioWr32(va.va, 0x04u, fVa[1]); mmioWr32(va.va, 0x80u, fVa[3]);
    va.close(); txm.close(); swr.close(); lpi.close();
    mmioWr32(rstW.va, 0x00u, rstOldCtl); mmioWr32(rstW.va, 0x04u, rstOldIo & 2u); rstW.close();
    micPrmVoteAll(false);
    sm8845_usbcon_printf("[s6] mic swr probe complete (cleanly restored)\r\n");
}

// ============================================================================
// Worker Thread & `s6` Serial Console Dispatcher
// ============================================================================
enum S6Cmd : uint32_t {
    kS6None        = 0,
    kS6All         = 1,
    kS6WifiSurvey  = 2,
    kS6WifiProbe   = 3,
    kS6WifiMission = 4,
    kS6WpssStop    = 5,
    kS6BtSurvey    = 6,
    kS6BtProbe     = 7,
    kS6MicSurvey   = 8,
    kS6MicSwr      = 9,
    kS6MicCapture  = 10,
    kS6MicLive     = 11,
    kS6WifiM3      = 12,
    kS6WifiMode    = 13,
    kS6WifiStep    = 14,
    kS6RegDbg      = 15,
    kS6WifiDatapath = 16,
};
char gWifiDpArg[160] = {};
volatile uint32_t gS6Cmd = kS6None;
volatile uint32_t gS6Busy = 0;
volatile uint32_t gMicLiveBusy = 0;

void micLiveWorker(void *, wait_result_t) {
    runMicCapture(true);
    __atomic_store_n(&gMicLiveBusy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

bool launchMicLive() {
    if (__atomic_exchange_n(&gMicLiveBusy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        sm8845_usbcon_printf("\r\n[s6] mic live already running (use `s6 mic stop`)\r\n");
        return false;
    }
    thread_t th = nullptr;
    if (kernel_thread_start(micLiveWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
        return true;
    }
    __atomic_store_n(&gMicLiveBusy, 0u, __ATOMIC_RELEASE);
    return false;
}

void s6Worker(void *, wait_result_t) {
    uint32_t c = __atomic_load_n(&gS6Cmd, __ATOMIC_ACQUIRE);
    switch (c) {
    case kS6All:
        runWifiSurveyReadOnly();
        runBtSurveyReadOnly();
        runMicSurveyReadOnly();
        break;
    case kS6WifiSurvey:  runWifiSurveyReadOnly(); break;
    case kS6WifiProbe:   runWifiQmiProbe(); break;
    case kS6WifiMission: runWifiMissionProbe(); break;
    case kS6WpssStop:    (void)opd2515_wpss_trigger_stop(); break;
    case kS6BtSurvey:    runBtSurveyReadOnly(); break;
    case kS6BtProbe:     runBtStageAProbe(); break;
    case kS6MicSurvey:   runMicSurveyReadOnly(); break;
    case kS6MicSwr:      runMicSwrEnumProbe(); break;
    case kS6MicCapture:  runMicCapture(false); break;
    case kS6MicLive:     runMicCapture(true); break;
    case kS6WifiM3:      runWifiM3Only(); break;
    case kS6WifiMode:    runWifiModeOnly(); break;
    case kS6WifiStep:    runWifiStepCmd(); break;
    case kS6RegDbg:      runRegDebugCmd(); break;
    case kS6WifiDatapath: opd2515_wifi_run_cmd(gWifiDpArg); break;
    default: break;
    }
    __atomic_store_n(&gS6Busy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

bool launchS6Cmd(uint32_t cmd) {
    if (__atomic_exchange_n(&gS6Busy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        sm8845_usbcon_printf("\r\n[s6] worker busy\r\n");
        return false;
    }
    __atomic_store_n(&gS6Cmd, cmd, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(s6Worker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
        return true;
    }
    __atomic_store_n(&gS6Busy, 0u, __ATOMIC_RELEASE);
    return false;
}

bool parseHex(const char **pp, uint32_t *out) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t') p++;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint32_t v = 0; bool any = false;
    while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
        uint32_t d = (*p <= '9') ? static_cast<uint32_t>(*p - '0')
                   : ((*p <= 'F') ? static_cast<uint32_t>(*p - 'A' + 10) : static_cast<uint32_t>(*p - 'a' + 10));
        v = (v << 4) | d; p++; any = true;
    }
    *pp = p;
    if (any) *out = v;
    return any;
}

int cmdHotDbg(const char *line) {
    if (!line) return 0;
    uint32_t kind = 0;
    const char *arg = nullptr;
    if (strncmp(line, "swr", 3) == 0 && (line[3] == '\0' || line[3] == ' ')) { kind = 1u; arg = line + 3; }
    else if (strncmp(line, "txm", 3) == 0 && (line[3] == '\0' || line[3] == ' ')) { kind = 2u; arg = line + 3; }
    else if (strncmp(line, "vam", 3) == 0 && (line[3] == '\0' || line[3] == ' ')) { kind = 3u; arg = line + 3; }
    else if (strncmp(line, "swrm", 4) == 0 && (line[4] == '\0' || line[4] == ' ')) { kind = 4u; arg = line + 4; }
    else return 0;

    while (*arg == ' ') arg++;
    RegDebugReq req = { kind, 0u, gMicCap.lastWcdDev, 0u, 0u };
    if (!*arg || strcmp(arg, "dump") == 0 || strncmp(arg, "dump ", 5) == 0) {
        req.op = 0u;
        if (kind == 1u && strncmp(arg, "dump ", 5) == 0) {
            const char *p = arg + 5;
            (void)parseDecStep(&p, &req.dev);
        }
    } else if (strncmp(arg, "r ", 2) == 0) {
        req.op = 1u;
        const char *p = arg + 2;
        if (kind == 1u) {
            if (!parseDecStep(&p, &req.dev) || !parseHex(&p, &req.reg)) {
                sm8845_usbcon_printf("\r\n[swr] usage: swr r <dev> <reg32_hex> | swr w <dev> <reg32_hex> <val8_hex> | swr dump [dev]\r\n");
                return 1;
            }
        } else if (!parseHex(&p, &req.reg)) {
            sm8845_usbcon_printf("\r\n[dbg] usage: <txm|vam|swrm> dump | r <off_hex> | w <off_hex> <val_hex>\r\n");
            return 1;
        }
    } else if (strncmp(arg, "w ", 2) == 0) {
        req.op = 2u;
        const char *p = arg + 2;
        if (kind == 1u) {
            if (!parseDecStep(&p, &req.dev) || !parseHex(&p, &req.reg) || !parseHex(&p, &req.val)) {
                sm8845_usbcon_printf("\r\n[swr] usage: swr w <dev> <reg32_hex> <val8_hex>\r\n");
                return 1;
            }
        } else if (!parseHex(&p, &req.reg) || !parseHex(&p, &req.val)) {
            sm8845_usbcon_printf("\r\n[dbg] usage: <txm|vam|swrm> w <off_hex> <val_hex>\r\n");
            return 1;
        }
    } else {
        sm8845_usbcon_printf("\r\n[dbg] usage: swr|txm|vam|swrm dump | r ... | w ...\r\n");
        return 1;
    }
    gRegDbgReq = req;
    (void)launchS6Cmd(kS6RegDbg);
    return 1;
}

int cmdS6(const char *line) {
    if (!line || strncmp(line, "s6", 2) != 0 || (line[2] != '\0' && line[2] != ' ')) return 0;
    const char *arg = line + 2;
    while (*arg == ' ') arg++;
    uint32_t cmd = kS6None;
    if (!*arg || strcmp(arg, "help") == 0) {
        sm8845_usbcon_printf(
            "\r\n[s6] Stage-6 parallel bring-up + hot-debug commands:\r\n"
            "  s6 all                                  - run all 3 read-only surveys (Wi-Fi + BT + Mic)\r\n"
            "  s6 wifi survey|probe|mission [elf|bin|nocal] - WCN7750 RO survey | QMI | full stock seq\r\n"
            "  s6 wifi ce [direct|shadow|both|dump] | htc [noflow|flow] | wmi [pdev] | scan | rescan\r\n"
            "  s6 wifi step <smmu|power|restart|ind|hcap|cap|qmp|devinfo|bdf|m3|aux|cal|ini|cfg|mode|bar|drain>\r\n"
            "  s6 wpss stop                            - clean WPSS stop (or `rproc wpss restart`)\r\n"
            "  s6 bt survey|probe                      - WCN7750 Orne RO survey | Stage-A probe\r\n"
            "  s6 mic survey|swr|stop                  - WCD9378 RO survey | swr2 enum | stop live\r\n"
            "  s6 mic capture|live [0=dual|1-4]        - WCD9378 stock dual/mono capture\r\n"
            "  s6 mic cap <type> <idx> <mask> [amic] [flags] - parameterized CODEC_DMA_TX test\r\n"
            "  swr|txm|vam|swrm dump|r|w ...           - whitelisted live register debug\r\n");
        return 1;
    } else if (strcmp(arg, "all") == 0)         cmd = kS6All;
    else if (strcmp(arg, "wifi survey") == 0)   cmd = kS6WifiSurvey;
    else if (strcmp(arg, "wifi probe") == 0)    cmd = kS6WifiProbe;
    else if (strcmp(arg, "wifi m3") == 0)       cmd = kS6WifiM3;
    else if (strncmp(arg, "wifi step ", 10) == 0) {
        size_t len = strlen(arg + 10);
        if (len >= sizeof(gWifiStepArg)) len = sizeof(gWifiStepArg) - 1u;
        memcpy(gWifiStepArg, arg + 10, len);
        gWifiStepArg[len] = '\0';
        cmd = kS6WifiStep;
    } else if (strncmp(arg, "wifi mode ", 10) == 0) {
        const char *p = arg + 10;
        uint32_t m = 0;
        (void)parseHex(&p, &m);
        __atomic_store_n(&gWifiManualMode, m, __ATOMIC_RELEASE);
        cmd = kS6WifiMode;
    } else if (strcmp(arg, "wifi scan") == 0 || strncmp(arg, "wifi scan ", 10) == 0 ||
               strcmp(arg, "wifi pscan") == 0 || strncmp(arg, "wifi pscan ", 11) == 0 ||
               strcmp(arg, "wifi rescan") == 0 ||
               strcmp(arg, "wifi ce") == 0 || strncmp(arg, "wifi ce ", 8) == 0 ||
               strcmp(arg, "wifi htc") == 0 || strncmp(arg, "wifi htc ", 9) == 0 ||
               strcmp(arg, "wifi wmi") == 0 || strncmp(arg, "wifi wmi ", 9) == 0 ||
               strcmp(arg, "wifi dp") == 0 || strncmp(arg, "wifi dp ", 8) == 0 ||
               strcmp(arg, "wifi trace") == 0 || strncmp(arg, "wifi trace ", 11) == 0 ||
               strcmp(arg, "wifi diag") == 0 || strncmp(arg, "wifi diag ", 10) == 0 ||
               strcmp(arg, "wifi ps") == 0 || strncmp(arg, "wifi ps ", 8) == 0 ||
               strncmp(arg, "wifi keepalive ", 15) == 0 ||
               strcmp(arg, "wifi recover") == 0 ||
               strncmp(arg, "wifi pdev ", 10) == 0 || strncmp(arg, "wifi vdev ", 10) == 0 ||
               strncmp(arg, "wifi reg ", 9) == 0 || strncmp(arg, "wifi country ", 13) == 0 ||
               strncmp(arg, "wifi hwmode ", 12) == 0 || strncmp(arg, "wifi ant ", 9) == 0 ||
               strcmp(arg, "wifi wakeup") == 0 || strcmp(arg, "wifi regcc") == 0 ||
               strcmp(arg, "wifi temp") == 0 || strcmp(arg, "wifi stats") == 0 ||
               strcmp(arg, "wifi tsf") == 0 || strncmp(arg, "wifi tsf ", 9) == 0 ||
               strcmp(arg, "wifi awdl") == 0 || strncmp(arg, "wifi awdl ", 10) == 0 ||
               strncmp(arg, "wifi stats ", 11) == 0 || strncmp(arg, "wifi coex ", 10) == 0 ||
               strcmp(arg, "wifi clear") == 0 ||
               strcmp(arg, "wifi ba") == 0 || strncmp(arg, "wifi ba ", 8) == 0 ||
               strcmp(arg, "wifi qstats") == 0 || strncmp(arg, "wifi qstats ", 12) == 0 ||
               strcmp(arg, "wifi he") == 0 || strncmp(arg, "wifi he ", 8) == 0 ||
               strcmp(arg, "wifi sae") == 0 || strncmp(arg, "wifi sae ", 9) == 0 ||
               strncmp(arg, "wifi join ", 10) == 0 ||
               strcmp(arg, "wifi leave") == 0 || strcmp(arg, "wifi status") == 0) {
        size_t len = strlen(arg + 5);
        if (len >= sizeof(gWifiDpArg)) len = sizeof(gWifiDpArg) - 1u;
        memcpy(gWifiDpArg, arg + 5, len);
        gWifiDpArg[len] = '\0';
        cmd = kS6WifiDatapath;
    } else if (strcmp(arg, "wifi mission") == 0 || strncmp(arg, "wifi mission ", 13) == 0) {
        uint32_t m = 0u;
        if (arg[12] == ' ') {
            if (strcmp(arg + 13, "bin") == 0) m = 1u;
            else if (strcmp(arg + 13, "nocal") == 0) m = 2u;
        }
        __atomic_store_n(&gWifiMissionMode, m, __ATOMIC_RELEASE);
        cmd = kS6WifiMission;
    }
    else if (strcmp(arg, "wpss stop") == 0)     cmd = kS6WpssStop;
    else if (strcmp(arg, "bt survey") == 0)     cmd = kS6BtSurvey;
    else if (strcmp(arg, "bt probe") == 0 || strncmp(arg, "bt probe ", 9) == 0) {
        uint32_t cbcr = 0, bit = 10u;
        if (arg[8] == ' ') {
            const char *p = arg + 9;
            (void)parseHex(&p, &cbcr);
            (void)parseHex(&p, &bit);
        }
        __atomic_store_n(&gBtArgCbcr, cbcr, __ATOMIC_RELEASE);
        __atomic_store_n(&gBtArgVoteBit, bit, __ATOMIC_RELEASE);
        cmd = kS6BtProbe;
    }
    else if (strcmp(arg, "mic survey") == 0)    cmd = kS6MicSurvey;
    else if (strcmp(arg, "mic swr") == 0)       cmd = kS6MicSwr;
    else if (strcmp(arg, "mic stop") == 0) {
        __atomic_store_n(&gMicCap.stopReq, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[s6] mic live stop signaled\r\n");
        return 1;
    } else if (strncmp(arg, "mic cap ", 8) == 0) {
        const char *p = arg + 8;
        uint32_t it = 1u, ix = 4u, mk = 3u, am = 0u, fl = 0u;
        (void)parseDecStep(&p, &it);
        (void)parseDecStep(&p, &ix);
        (void)parseHex(&p, &mk);
        (void)parseDecStep(&p, &am);
        (void)parseHex(&p, &fl);
        __atomic_store_n(&gMicCap.intfType, it, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.intfIdx,  ix, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.chMask,   mk, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.amicSel,  am, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.capFlags, fl, __ATOMIC_RELEASE);
        cmd = kS6MicCapture;
    } else if (strcmp(arg, "mic capture") == 0 || strncmp(arg, "mic capture ", 12) == 0) {
        uint32_t a = 0u;
        if (arg[11] == ' ' && arg[12] >= '0' && arg[12] <= '4') a = static_cast<uint32_t>(arg[12] - '0');
        __atomic_store_n(&gMicCap.intfType, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.intfIdx,  4u, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.chMask,   a == 0u ? 3u : 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.amicSel,  a, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.capFlags, 2u, __ATOMIC_RELEASE); // 24-bit HW EP (stock backend_conf.xml)
        cmd = kS6MicCapture;
    } else if (strcmp(arg, "mic live") == 0 || strncmp(arg, "mic live ", 9) == 0) {
        uint32_t a = 0u;
        if (arg[8] == ' ' && arg[9] >= '0' && arg[9] <= '4') a = static_cast<uint32_t>(arg[9] - '0');
        __atomic_store_n(&gMicCap.intfType, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.intfIdx,  4u, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.chMask,   a == 0u ? 3u : 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.amicSel,  a, __ATOMIC_RELEASE);
        __atomic_store_n(&gMicCap.capFlags, 2u, __ATOMIC_RELEASE); // 24-bit HW EP (stock backend_conf.xml)
        (void)launchMicLive();
        return 1;
    } else if (opd2515_stage7_handle_s6_cmd(arg)) {
        return 1;
    } else if (opd2515_sensors_handle_s6_cmd(arg)) {
        return 1;
    } else if (opd2515_fastchg_handle_s6_cmd(arg)) {
        return 1;
    } else if (opd2515_penchg_handle_s6_cmd(arg)) {
        return 1;
    }
    else { sm8845_usbcon_printf("\r\n[s6] unknown subcommand; try 's6 help'\r\n"); return 1; }

    (void)launchS6Cmd(cmd);
    return 1;
}

} // namespace

extern "C" bool opd2515_wifi_get_hw(struct Opd2515WifiHwInfo *out) {
    if (!out) return false;
    out->barPhys   = gWifiBarAddr;
    out->barSize   = gWifiBarSize;
    out->dmaVa     = gWifiSmmu.dmaVa;
    out->dmaIova   = kWifiIovaBase;
    out->dmaSize   = gWifiSmmu.live ? kWifiDmaSize : 0u;
    out->inMission = gWifiInMission;
    return gWifiSmmu.live && gWifiInMission && gWifiBarAddr != 0u;
}

// Serialize runtime recovery with manual Stage 6 firmware operations.
extern "C" bool opd2515_wifi_claim_recovery(void) {
    return __atomic_exchange_n(&gS6Busy, 1u, __ATOMIC_ACQ_REL) == 0u;
}

extern "C" void opd2515_wifi_release_recovery(void) {
    __atomic_store_n(&gS6Busy, 0u, __ATOMIC_RELEASE);
}

extern "C" bool opd2515_wifi_ensure_mission(void) {
    if (gWifiMissionLock) IOLockLock(gWifiMissionLock);
    bool ok = (gWifiInMission && gWifiSmmu.live && gWifiBarAddr != 0u);
    if (!ok) {
        __atomic_store_n(&gWifiMissionMode, 0u, __ATOMIC_RELEASE);
        runWifiMissionProbe();
        ok = (gWifiInMission && gWifiSmmu.live && gWifiBarAddr != 0u);
    }
    if (gWifiMissionLock) IOLockUnlock(gWifiMissionLock);
    return ok;
}

extern "C" void opd2515_wifi_invalidate_mission(void) {
    if (gWifiMissionLock) IOLockLock(gWifiMissionLock);
    gWifiInMission = false;
    if (gWifiMissionLock) IOLockUnlock(gWifiMissionLock);
}

extern "C" void opd2515_stage6_get_wifi_diag(void *outDiag) {
    if (!outDiag) return;
    OpdStage6WifiDiag d = gWifiS6Diag;
    d.qmiDropCnt = __atomic_load_n(&gQmiDropCnt, __ATOMIC_RELAXED);
    d.qmiTruncCnt = __atomic_load_n(&gQmiTruncCnt, __ATOMIC_RELAXED);
    d.qmiStaleTxnCnt = __atomic_load_n(&gQmiStaleTxnCnt, __ATOMIC_RELAXED);
    memcpy(outDiag, &d, sizeof(d));
}

extern "C" uint32_t opd2515_wifi_get_cb_fsr(void) {
    if (!gWifiSmmu.live || !gWifiSmmu.smmu.va) return 0xffffffffu;
    return mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x58u);
}

extern "C" uint32_t opd2515_apps_smmu_read_cb_fsr(uint32_t bank) {
    if (!gWifiSmmu.live || !gWifiSmmu.smmu.va || !gWifiSmmu.smmu.map) return 0xffffffffu;
    if (gWifiSmmu.page == 0u || bank >= gWifiSmmu.ncb) return 0xffffffffu;
    const uint64_t off = static_cast<uint64_t>(gWifiSmmu.npage + bank) * gWifiSmmu.page + 0x58u;
    if (off + 4u > static_cast<uint64_t>(gWifiSmmu.smmu.map->getLength())) return 0xffffffffu;
    return mmioRd32(gWifiSmmu.smmu.va, off);
}

extern "C" void opd2515_wifi_dump_smmu_status(const char *tag) {
    if (!gWifiSmmu.live || !gWifiSmmu.smmu.va) return;
    uint32_t fsr  = mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x58u);
    uint64_t far  = static_cast<uint64_t>(mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x60u)) |
                    (static_cast<uint64_t>(mmioRd32(gWifiSmmu.smmu.va, gWifiSmmu.cbOff + 0x64u)) << 32);
    uint32_t gfsr = mmioRd32(gWifiSmmu.smmu.va, 0x48u);
    uint32_t gfsyn = mmioRd32(gWifiSmmu.smmu.va, 0x50u);
    sm8845_usbcon_printf("[s6] wifi smmu [%s]: CB%u FSR=0x%x FAR=0x%llx GFSR=0x%x GFSYNR0=0x%x\r\n",
                         tag ? tag : "-", gWifiSmmu.bank, fsr, (unsigned long long)far, gfsr, gfsyn);
}

extern "C" void opd2515_stage6_autostart_mic(void) {
    sm8845_usbcon_printf("[s6] auto-starting built-in WCD9378 dual mic (Stage 6c)...\r\n");
    (void)launchMicLive();
}

extern "C" void opd2515_stage6_init(void) {
    static bool sInit = false;
    if (sInit) return;
    sInit = true;
    gQmiLock = IOSimpleLockAlloc();
    gWifiMissionLock = IOLockAlloc();
    sm8845_usbcon_register_cmd(cmdS6);
    sm8845_usbcon_register_cmd(cmdHotDbg);
    opd2515_fastchg_init();
    opd2515_penchg_init();
    opd2515_flash_init();
    opd2515_camera_init();
}
