// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P "alor"): Zero-kernel-dependency Iris 4 (1-pipe / vpu40_1v)
// hardware register tables, HFI Gen2 queue & system packet encoder/decoder.
// Compiled BOTH into XNU kernel driver (Opd2515VideoProbe.cpp) and Gate C Mac host unit test
// (tests/video_host_test.cpp).
//
// All offsets and values are verified from stock OPD2515 live.dts, msm_video.ko (alor_data +
// iris4_ops), videocc-canoe.ko (qcom,alor-videocc), and gcc-alor.ko.
#ifndef OPD2515_VIDEO_PROTO_H
#define OPD2515_VIDEO_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace opd2515_video {

// ============================================================================
// 1. Platform Physical Addresses, IRQ, PAS & SMMU Ground Truth (capture/live.dts)
// ============================================================================
constexpr uint64_t kGccBase          = 0x00100000ULL;
constexpr uint64_t kGccSize          = 0x00200000ULL;
constexpr uint64_t kVpuBase          = 0x02000000ULL;
constexpr uint64_t kVpuSize          = 0x000f0000ULL;
constexpr uint64_t kVideoCcBase      = 0x020f0000ULL;
constexpr uint64_t kVideoCcSize      = 0x00010000ULL;
constexpr uint64_t kAppsSmmuBase     = 0x15000000ULL;
constexpr uint64_t kAppsSmmuSize     = 0x00200000ULL;
constexpr uint64_t kCarveoutPhys     = 0x9c800000ULL; // /reserved-memory/video_region@9c800000
constexpr uint64_t kCarveoutSize     = 0x00800000ULL; // 8 MiB (vpu40_1v.mbn span = 0x7ff020)

constexpr uint32_t kVpuSpi           = 174u;          // 0xae
constexpr uint32_t kVpuIntId         = 32u + kVpuSpi; // INTID 206, level-high
constexpr uint32_t kVpuPasId         = 9u;            // QCOM_IRIS_PAS_ID
constexpr uint32_t kVpuNumPipes      = 1u;            // alor = PROD_IRIS4_1P

// Non-secure VPU SIDs on apps-smmu@15000000 (all ACTLR=0x103, dma-coherent)
constexpr uint16_t kVpuNsSids[4]     = { 0x1940u, 0x1943u, 0x1944u, 0x1a20u };
constexpr uint32_t kVpuSmmuActlr     = 0x00000103u;
constexpr uint32_t kVpuIovaBase      = 0x25800000u;   // non_secure_cb [0x25800000, 0xffc00000)

// TZ SCM mem_protect_video_regions_v2 (SVC_MP=0x0c, CMD=0x08, 4 u32 args: cp_id, 0, start, size)
constexpr uint32_t kScmSvcBoot            = 0x01u;
constexpr uint32_t kScmBootSetRemoteState = 0x0au;
constexpr uint32_t kScmSvcMp              = 0x0cu;
constexpr uint32_t kScmMpVideoVar         = 0x08u;

struct MemProtectRegion {
    uint32_t cpId;
    uint32_t cpStart;
    uint32_t start;
    uint32_t size;
};
constexpr MemProtectRegion kAlorProtectRegions[2] = {
    { 1u, 0u, 0x01000000u, 0x24800000u }, // cb-sec-non-pxl
    { 5u, 0u, 0x25800000u, 0xda400000u }, // cb-ns [0x25800000, 0xffc00000)
};

// ============================================================================
// 2. GCC Video Clocks & Resets (gcc-alor.ko, base 0x00100000)
// ============================================================================
constexpr uint32_t kGccVideoAhbCbcr  = 0x32004u; // keep-on BIT(0)
constexpr uint32_t kGccVideoAxi0Cbcr = 0x32018u; // BIT(0) enable, BIT(1) hwcg, BIT(2) ARES
constexpr uint32_t kGccVideoAxi1Cbcr = 0x3202cu; // BIT(0) enable, BIT(1) hwcg, BIT(2) ARES
constexpr uint32_t kGccVideoXoCbcr   = 0x32040u; // keep-on BIT(0), BIT(2) ARES

// ============================================================================
// 3. VideoCC Registers (videocc-canoe.ko qcom,alor-videocc, base 0x020f0000)
// ============================================================================
// Taycan EKO_T / Lucid Evo PLLs (active on alor: PLL0, PLL1, PLL2; PLL3 unused)
constexpr uint32_t kVccPll0          = 0x0000u; // -> mvs0c_clk_src (init 360 MHz: L=18, alpha=0xc000)
constexpr uint32_t kVccPll1          = 0x1000u; // -> mvs0_clk_src  (init 480 MHz: L=25, alpha=0)
constexpr uint32_t kVccPll2          = 0x2000u; // -> mvs0b_clk_src (init 480 MHz: L=25, alpha=0)

constexpr uint32_t kPllMode          = 0x00u;
constexpr uint32_t kPllOpmode        = 0x04u;
constexpr uint32_t kPllState         = 0x08u;
constexpr uint32_t kPllStatus        = 0x0cu;
constexpr uint32_t kPllL             = 0x10u;
constexpr uint32_t kPllAlpha         = 0x14u;
constexpr uint32_t kPllUserCtl       = 0x18u;
constexpr uint32_t kPllUserCtlU      = 0x1cu;
constexpr uint32_t kPllConfigCtl     = 0x20u;
constexpr uint32_t kPllConfigCtlU    = 0x24u;
constexpr uint32_t kPllConfigCtlU1   = 0x28u;
constexpr uint32_t kPllTestCtl       = 0x2cu;
constexpr uint32_t kPllTestCtlU      = 0x30u;

constexpr uint32_t kPllCalL          = 0x48u;
constexpr uint32_t kPllCfgCtl        = 0x25c400e7u;
constexpr uint32_t kPllCfgCtlU       = 0x0a8062e0u;
constexpr uint32_t kPllCfgCtlU1      = 0xf51dea20u;
constexpr uint32_t kPllUsrCtl        = 0x00000008u;
constexpr uint32_t kPllUsrCtlU       = 0x00000002u;

// RCGs (CMD_RCGR; CFG_RCGR = CMD + 0x04; PLL mux cfg = 1 << 8, HW_CLK_CTRL = 1 << 20)
constexpr uint32_t kVccMvs0bRcgr     = 0x8018u; // PLL2, div 2 (hid=3)
constexpr uint32_t kVccMvs0Rcgr      = 0x8030u; // PLL1, div 2 (hid=3)
constexpr uint32_t kVccMvs0cRcgr     = 0x8048u; // PLL0, div 1 (hid=1)
constexpr uint32_t kVccAhbRcgr       = 0x8060u; // bi_tcxo_ao, div 1 (hid=1)
constexpr uint32_t kVccXoRcgr        = 0x8194u; // bi_tcxo_ao, div 1 (hid=1)

// GDSCs (gdscr, cfg = +0x04, cfg3 = +0x0c |= 0x03e00000)
constexpr uint32_t kVccMvs0Gdscr     = 0x80a8u; // vcodec (parent=mvs0c), wait=2/2/6, HW_CTRL_TRIGGER
constexpr uint32_t kVccVpp1Gdscr     = 0x80f4u; // unused on alor, probe still writes CFG3 0x8100
constexpr uint32_t kVccVpp0Gdscr     = 0x8120u; // vpp0, wait=2/2/0xf, HW_CTRL_TRIGGER
constexpr uint32_t kVccMvs0cGdscr    = 0x814cu; // iris-ctl, wait=2/2/6
constexpr uint32_t kGdscCfg3AccuMask = 0x03e00000u;

// CBCRs (BIT(0) enable, BIT(31) CLK_OFF, BIT(2) ARES on freerun/xo)
constexpr uint32_t kVccMvs0bCbcr         = 0x80bcu;
constexpr uint32_t kVccMvs0Cbcr          = 0x80d0u;
constexpr uint32_t kVccMvs0FreerunCbcr   = 0x80e0u; // clk_branch2_mem_ops!
constexpr uint32_t kVccMvs0FreerunMem    = 0x80e4u; // mem_en=BIT(3) inverted(0=on), ack=0x0c00
constexpr uint32_t kVccMvs0Vpp0Cbcr      = 0x8134u;
constexpr uint32_t kVccMvs0cCbcr         = 0x8164u;
constexpr uint32_t kVccMvs0cFreerunCbcr  = 0x8174u;
constexpr uint32_t kVccAhbCbcr           = 0x817cu;
constexpr uint32_t kVccXoCbcr            = 0x81acu;
constexpr uint32_t kVccTsXoCbcr          = 0x81b0u;
constexpr uint32_t kVccMvs0ShiftCbcr     = 0x81b4u;
constexpr uint32_t kVccMvs0cShiftCbcr    = 0x81b8u;
constexpr uint32_t kVccSleepCbcr         = 0x81bcu;
constexpr uint32_t kVccMiscKeepOn        = 0x9f24u; // probe |= 1

// ============================================================================
// 4. Iris 4 VPU Registers (msm_video.ko iris4_ops + alor_reg_preset_table)
// ============================================================================
constexpr uint32_t kVpuIdleStatus0       = 0x00070u; // alor 1-pipe mask/val = 0x7101
constexpr uint32_t kVpuIdleMaskAlor      = 0x00007101u;
constexpr uint32_t kVpuNocResetReq       = 0x1f000u; // alor 1-pipe = 0x50003
constexpr uint32_t kVpuNocResetAck       = 0x1f004u;
constexpr uint32_t kVpuNocSyncReset      = 0x1f008u; // alor: write 0x50003 -> 0
constexpr uint32_t kVpuNocMaskAlor       = 0x00050003u;

constexpr uint32_t kVpuA2hSoftIntClr     = 0xa001cu;
constexpr uint32_t kVpuCtrlInit          = 0xa0048u;
constexpr uint32_t kVpuCtrlStatus        = 0xa004cu; // err=(s & 0x0e)!=0, done=(s & 1)!=0, pc_ready=0x100
constexpr uint32_t kVpuQtblInfo          = 0xa0050u;
constexpr uint32_t kVpuQtblAddr          = 0xa0054u;
constexpr uint32_t kVpuSfrAddr           = 0xa005cu; // sfr_iova + 1
constexpr uint32_t kVpuMmapAddr          = 0xa0060u; // NEW in Iris4: 4KiB page with u32[0]=1
constexpr uint32_t kVpuUcRegionAddr      = 0xa0064u;
constexpr uint32_t kVpuUcRegionSize      = 0xa0068u; // 0x300000 (3 MiB)
constexpr uint32_t kVpuH2xSoftIntEn      = 0xa0148u;
constexpr uint32_t kVpuSoftInt           = 0xa0150u; // doorbell = 1
constexpr uint32_t kVpuAhbBridgeReset    = 0xa0160u; // 3 -> 2 -> 0
constexpr uint32_t kVpuX2Rpmh            = 0xa0168u; // 0 active, 3 power-off

constexpr uint32_t kVpuWrapHwStatus      = 0xb0008u;
constexpr uint32_t kVpuWrapIntrStatus    = 0xb000cu; // mask 0x4000000c (bit2=A2H, bit3=WD, bit30=IDLE)
constexpr uint32_t kVpuWrapIntrMask      = 0xb0010u; // clear bits 2|3 (~0xc)
constexpr uint32_t kVpuDbgBridgeLpiCtl   = 0xb0054u;
constexpr uint32_t kVpuDbgBridgeLpiSt    = 0xb0058u;
constexpr uint32_t kVpuCpuNocLpiCtl      = 0xb005cu;
constexpr uint32_t kVpuCpuNocLpiSt       = 0xb0060u;
constexpr uint32_t kVpuCanoeV2Flag       = 0xb0078u; // 0 on qcom,alor-vidc
constexpr uint32_t kVpuCorePwrStatus     = 0xb0080u; // bit 1 = HW power ON
constexpr uint32_t kVpuCoreClkCfg        = 0xb0088u; // 0 = CORE_CLK_RUN

constexpr uint32_t kVpuTzCpuStatus       = 0xc0010u; // bit 0 = WFI

constexpr uint32_t kVpuAonMvpLpiCtl      = 0xe0000u;
constexpr uint32_t kVpuAonMvpLpiSt       = 0xe0004u;
constexpr uint32_t kVpuAonPostCtlOff     = 0xe0010u; // Iris4: |= 1 after iris-ctl GDSC off
constexpr uint32_t kVpuAonCtlNocLpiCtl   = 0xe002cu; // NEW in Iris4
constexpr uint32_t kVpuAonCtlNocLpiSt    = 0xe0030u;

struct RegWrite32 {
    uint32_t offset;
    uint32_t value;
};

constexpr RegWrite32 kAlorPresetRegs[8] = {
    { 0x0b0088u, 0x00000000u },
    { 0x013030u, 0x33332211u },
    { 0x013034u, 0x44444444u },
    { 0x013038u, 0x00001001u },
    { 0x013830u, 0x33332211u },
    { 0x013834u, 0x44444444u },
    { 0x013838u, 0x00001010u },
    { 0x0a013cu, 0x00000099u },
};

// ============================================================================
// 5. HFI Gen2 Queue Table & Packet Structures (100% stock msm_video.ko layout)
// ============================================================================
constexpr uint32_t kHfiNumQueues         = 3u;           // 0=CMD, 1=MSG, 2=DBG
constexpr uint32_t kHfiQueueBytes        = 0x000c8000u;  // 800 KiB per queue (0x32000 dwords)
constexpr uint32_t kHfiQueueDwords       = kHfiQueueBytes / 4u;
constexpr uint32_t kHfiTableHdrBytes     = 456u;         // 0x1c8 (sizeof(HfiQueueTable))
constexpr uint32_t kHfiTableAllocBytes   = 0x00001000u;  // 4 KiB page for queue table header
constexpr uint32_t kHfiQ0Offset          = 0x00001000u;  // CMD queue
constexpr uint32_t kHfiQ1Offset          = kHfiQ0Offset + kHfiQueueBytes;        // 0x0c9000 MSG
constexpr uint32_t kHfiQ2Offset          = kHfiQ1Offset + kHfiQueueBytes;        // 0x191000 DBG
constexpr uint32_t kHfiSfrOffset         = 0x002fe000u;  // 4 KiB SFR inside 3 MiB UC region
constexpr uint32_t kHfiMmapOffset        = 0x002ff000u;  // 4 KiB mmap_buf (u32[0]=1) inside 3 MiB
constexpr uint32_t kHfiUcRegionBytes     = 0x00300000u;  // 3 MiB exact stock UC_REGION_SIZE

static_assert(kHfiQ2Offset + kHfiQueueBytes <= kHfiSfrOffset, "HFI queues must fit before SFR");
static_assert(kHfiMmapOffset + 0x1000u == kHfiUcRegionBytes, "UC region exact 3 MiB");

struct HfiQueueHeader {
    uint32_t status;
    uint32_t start_addr;
    uint32_t type;
    uint32_t q_size;      // in dwords
    uint32_t pkt_size;
    uint32_t pkt_drop_cnt;
    uint32_t rx_wm;
    uint32_t tx_wm;
    uint32_t rx_req;
    uint32_t tx_req;
    uint32_t rx_irq_status;
    uint32_t tx_irq_status;
    uint32_t read_idx;    // in dwords
    uint32_t write_idx;   // in dwords
};
static_assert(sizeof(HfiQueueHeader) == 56u, "HfiQueueHeader must be 56 B");

struct HfiQueueTableHeader {
    uint32_t version;
    uint32_t size;
    uint32_t qhdr0_offset;
    uint32_t qhdr_size;
    uint32_t num_q;
    uint32_t num_active_q;
    uint32_t reserved[66];
};
static_assert(sizeof(HfiQueueTableHeader) == 0x120u, "HfiQueueTableHeader must be 0x120 B");

struct HfiQueueTable {
    HfiQueueTableHeader tbl;
    HfiQueueHeader q[kHfiNumQueues];
};
static_assert(sizeof(HfiQueueTable) == 456u, "HfiQueueTable must be 456 B");

// HFI Gen2 framing
struct HfiHeader {
    uint32_t size;
    uint32_t session_id;
    uint32_t header_id;
    uint32_t reserved[4];
    uint32_t num_packets;
};
static_assert(sizeof(HfiHeader) == 32u, "HfiHeader must be 32 B");

struct HfiPacket {
    uint32_t size;
    uint32_t type;
    uint32_t flags;
    uint32_t payload_info;
    uint32_t port;
    uint32_t packet_id;
    uint32_t reserved[2];
};
static_assert(sizeof(HfiPacket) == 32u, "HfiPacket must be 32 B");

// HFI Gen2 packet types & payload types
constexpr uint32_t kHfiCmdInit               = 0x01000001u;
constexpr uint32_t kHfiCmdPcPrep             = 0x01000002u;
constexpr uint32_t kHfiPropImageVersion      = 0x03000001u;
constexpr uint32_t kHfiPropIfpc              = 0x03000002u;
constexpr uint32_t kHfiPropUbwcMaxChannels   = 0x03000003u;
constexpr uint32_t kHfiPropUbwcMalLength     = 0x03000004u;
constexpr uint32_t kHfiPropUbwcHbb           = 0x03000005u;
constexpr uint32_t kHfiPropUbwcBankSwzl1     = 0x03000006u;
constexpr uint32_t kHfiPropUbwcBankSwzl2     = 0x03000007u;
constexpr uint32_t kHfiPropUbwcBankSwzl3     = 0x03000008u;
constexpr uint32_t kHfiPropUbwcBankSpreading = 0x03000009u;
constexpr uint32_t kHfiPropDebugLogLevel     = 0x0300000au;
constexpr uint32_t kHfiPropDebugLogOut       = 0x0300000bu;
constexpr uint32_t kHfiSysErrorBegin         = 0x04000000u;
constexpr uint32_t kHfiSysErrorEnd           = 0x040000ffu;
constexpr uint32_t kHfiInformationBegin      = 0x04000100u;
constexpr uint32_t kHfiDebugMsg              = 0x04000201u;

constexpr uint32_t kHfiPayloadNone           = 0u;
constexpr uint32_t kHfiPayloadU32            = 1u;
constexpr uint32_t kHfiPayloadU32Enum        = 9u;
constexpr uint32_t kHfiPayloadString         = 14u;

constexpr uint32_t kHfiFlagResponseRequired  = 0x00000001u;
constexpr uint32_t kHfiFlagIntrRequired      = 0x00000002u;
constexpr uint32_t kHfiFlagDepFromPrev       = 0x00000004u;
constexpr uint32_t kHfiFlagOdd               = 0x00000008u;
constexpr uint32_t kHfiFlagIsResponse        = 0x00000010u;

constexpr uint32_t kHfiVideoArchLx           = 1u;

// Alor UBWC 6.0 config (ubwc_config_alor in msm_video.ko)
struct UbwcConfig {
    uint32_t maxChannels;
    uint32_t malLength;
    uint32_t hbb;
    uint32_t swzl1;
    uint32_t swzl2;
    uint32_t swzl3;
    uint32_t bankSpreading;
};
constexpr UbwcConfig kAlorUbwc = { 8u, 32u, 16u, 0u, 1u, 1u, 1u };

// Initialize the 3 MiB UC region (queue table + SFR + mmap_buf) at `ucBase` with IOVA `ucIova`.
inline void initUcRegion(uint8_t *ucBase, uint32_t ucIova) {
    memset(ucBase, 0, kHfiTableAllocBytes);
    auto *qt = reinterpret_cast<HfiQueueTable *>(ucBase);
    qt->tbl.version      = 0u;
    qt->tbl.size         = sizeof(HfiQueueTable);
    qt->tbl.qhdr0_offset = sizeof(HfiQueueTableHeader);
    qt->tbl.qhdr_size    = sizeof(HfiQueueHeader);
    qt->tbl.num_q        = kHfiNumQueues;
    qt->tbl.num_active_q = kHfiNumQueues;

    const uint32_t qOffs[kHfiNumQueues] = { kHfiQ0Offset, kHfiQ1Offset, kHfiQ2Offset };
    const uint32_t qIds[kHfiNumQueues]  = { 0u, 1u, 2u };
    for (uint32_t i = 0; i < kHfiNumQueues; ++i) {
        HfiQueueHeader &h = qt->q[i];
        h.status     = 1u; // active
        h.start_addr = ucIova + qOffs[i];
        h.type       = (0x0101u << 16) | qIds[i];
        h.q_size     = kHfiQueueDwords;
        h.pkt_size   = 0u; // variable
        h.rx_wm      = 1u;
        h.tx_wm      = 1u;
        h.rx_req     = (i < 2u) ? 1u : 0u;
        h.tx_req     = 0u;
        h.read_idx   = 0u;
        h.write_idx  = 0u;
    }

    // 4 KiB SFR: first word = 4096
    memset(ucBase + kHfiSfrOffset, 0, 0x1000u);
    uint32_t sfrSize = 0x1000u;
    memcpy(ucBase + kHfiSfrOffset, &sfrSize, sizeof(sfrSize));

    // 4 KiB mmap_buf (Iris4): first word = 1
    memset(ucBase + kHfiMmapOffset, 0, 0x1000u);
    uint32_t mmapInit = 1u;
    memcpy(ucBase + kHfiMmapOffset, &mmapInit, sizeof(mmapInit));
}

// Ring queue write (host -> firmware CMD queue, index 0). Returns true on success.
inline bool hfiQueueWrite(volatile HfiQueueHeader *qh, uint8_t *qData,
                          const void *pkt, uint32_t pktBytes) {
    if (!qh || !qData || !pkt || pktBytes == 0u || (pktBytes & 3u) != 0u) return false;
    const uint32_t qDwords = qh->q_size;
    if (qDwords == 0u || qDwords > kHfiQueueDwords) return false;
    const uint32_t pktDwords = pktBytes / 4u;
    const uint32_t r = qh->read_idx;
    const uint32_t w = qh->write_idx;
    if (r >= qDwords || w >= qDwords) return false;
    const uint32_t emptyDwords = (w >= r) ? (qDwords - (w - r)) : (r - w);
    if (emptyDwords <= pktDwords) return false; // keep 1 dword guard

    const uint8_t *src = static_cast<const uint8_t *>(pkt);
    uint32_t newW = w + pktDwords;
    if (newW < qDwords) {
        memcpy(qData + w * 4u, src, pktBytes);
    } else {
        const uint32_t firstBytes = (qDwords - w) * 4u;
        memcpy(qData + w * 4u, src, firstBytes);
        newW -= qDwords;
        if (newW > 0u) {
            memcpy(qData, src + firstBytes, newW * 4u);
        }
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    qh->write_idx = newW;
    return true;
}

// Ring queue read (firmware -> host MSG/DBG queue, index 1 or 2).
// Returns bytes read (>0), 0 if queue empty, or <0 on framing/corrupt error.
inline int hfiQueueRead(volatile HfiQueueHeader *qh, const uint8_t *qData,
                        uint8_t *dst, uint32_t dstCap) {
    if (!qh || !qData || !dst || dstCap < sizeof(HfiHeader)) return -1;
    const uint32_t qDwords = qh->q_size;
    if (qDwords == 0u || qDwords > kHfiQueueDwords) return -2;
    const uint32_t r = qh->read_idx;
    const uint32_t w = qh->write_idx;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (r == w) return 0;
    if (r >= qDwords || w >= qDwords) return -3;

    const uint32_t availDwords = (w >= r) ? (w - r) : (qDwords - r + w);
    uint32_t pktBytes = 0u;
    memcpy(&pktBytes, qData + r * 4u, sizeof(pktBytes));
    if (pktBytes < sizeof(HfiHeader) || (pktBytes & 3u) != 0u) return -4;
    const uint32_t pktDwords = pktBytes / 4u;
    if (pktDwords > availDwords) return -5;
    if (pktBytes > dstCap) {
        // Advance past oversized packet so queue doesn't wedge, report error
        qh->read_idx = (r + pktDwords) % qDwords;
        return -6;
    }

    uint32_t newR = r + pktDwords;
    if (newR < qDwords) {
        memcpy(dst, qData + r * 4u, pktBytes);
    } else {
        const uint32_t firstBytes = (qDwords - r) * 4u;
        memcpy(dst, qData + r * 4u, firstBytes);
        newR -= qDwords;
        if (newR > 0u) {
            memcpy(dst + firstBytes, qData, newR * 4u);
        }
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    qh->read_idx = newR;
    return static_cast<int>(pktBytes);
}

// Helper to append one HFI Gen2 packet to a buffer starting with HfiHeader.
inline uint32_t appendHfiPktU32(uint8_t *buf, uint32_t cap, uint32_t type,
                                uint32_t flags, uint32_t payloadType,
                                uint32_t pktId, uint32_t val, bool hasPayload) {
    auto *hdr = reinterpret_cast<HfiHeader *>(buf);
    const uint32_t pSz = static_cast<uint32_t>(sizeof(HfiPacket)) + (hasPayload ? 4u : 0u);
    if (hdr->size + pSz > cap) return 0u;
    HfiPacket p = {};
    p.size         = pSz;
    p.type         = type;
    p.flags        = flags;
    p.payload_info = payloadType;
    p.port         = 0u;
    p.packet_id    = pktId;
    memcpy(buf + hdr->size, &p, sizeof(p));
    if (hasPayload) {
        memcpy(buf + hdr->size + sizeof(p), &val, sizeof(val));
    }
    hdr->size += pSz;
    hdr->num_packets += 1u;
    return hdr->size;
}

// Build HFI_CMD_INIT + 7 Alor UBWC properties (exact stock msm_video.ko hfi_packet_sys_init).
inline uint32_t buildSysInitPacket(uint8_t *buf, uint32_t cap, uint32_t hdrId, uint32_t pktIdBase) {
    if (cap < sizeof(HfiHeader) + 8u * 36u) return 0u;
    memset(buf, 0, sizeof(HfiHeader));
    auto *hdr = reinterpret_cast<HfiHeader *>(buf);
    hdr->size       = sizeof(HfiHeader);
    hdr->session_id = 0u;
    hdr->header_id  = hdrId;
    uint32_t pid = pktIdBase;
    appendHfiPktU32(buf, cap, kHfiCmdInit,
                    kHfiFlagResponseRequired | kHfiFlagIntrRequired | kHfiFlagDepFromPrev,
                    kHfiPayloadU32, pid++, kHfiVideoArchLx, true);
    const uint32_t ubwcIds[7] = {
        kHfiPropUbwcMaxChannels, kHfiPropUbwcMalLength, kHfiPropUbwcHbb,
        kHfiPropUbwcBankSwzl1, kHfiPropUbwcBankSwzl2, kHfiPropUbwcBankSwzl3,
        kHfiPropUbwcBankSpreading,
    };
    const uint32_t ubwcVals[7] = {
        kAlorUbwc.maxChannels, kAlorUbwc.malLength, kAlorUbwc.hbb,
        kAlorUbwc.swzl1, kAlorUbwc.swzl2, kAlorUbwc.swzl3, kAlorUbwc.bankSpreading,
    };
    for (uint32_t i = 0; i < 7u; ++i) {
        appendHfiPktU32(buf, cap, ubwcIds[i], 0u, kHfiPayloadU32, pid++, ubwcVals[i], true);
    }
    return hdr->size;
}

// Build HFI_PROP_IMAGE_VERSION query packet (exact stock msm_video.ko flags = 0xb).
inline uint32_t buildImageVersionPacket(uint8_t *buf, uint32_t cap, uint32_t hdrId, uint32_t pktId) {
    if (cap < sizeof(HfiHeader) + sizeof(HfiPacket)) return 0u;
    memset(buf, 0, sizeof(HfiHeader));
    auto *hdr = reinterpret_cast<HfiHeader *>(buf);
    hdr->size       = sizeof(HfiHeader);
    hdr->session_id = 0u;
    hdr->header_id  = hdrId;
    return appendHfiPktU32(buf, cap, kHfiPropImageVersion,
                           kHfiFlagResponseRequired | kHfiFlagIntrRequired | kHfiFlagOdd,
                           kHfiPayloadNone, pktId, 0u, false);
}

// Build HFI_PROP_DEBUG_CONFIG (enable FW error+fatal logs to DbgQ).
inline uint32_t buildDebugConfigPacket(uint8_t *buf, uint32_t cap, uint32_t hdrId,
                                       uint32_t pktIdBase, uint32_t logLevel, uint32_t logOut) {
    if (cap < sizeof(HfiHeader) + 2u * 36u) return 0u;
    memset(buf, 0, sizeof(HfiHeader));
    auto *hdr = reinterpret_cast<HfiHeader *>(buf);
    hdr->size       = sizeof(HfiHeader);
    hdr->session_id = 0u;
    hdr->header_id  = hdrId;
    appendHfiPktU32(buf, cap, kHfiPropDebugLogLevel, 0u, kHfiPayloadU32Enum, pktIdBase, logLevel, true);
    return appendHfiPktU32(buf, cap, kHfiPropDebugLogOut, 0u, kHfiPayloadU32Enum, pktIdBase + 1u, logOut, true);
}

// Parse HFI_CMD_INIT / HFI_PROP_IMAGE_VERSION response container.
struct SysRespSummary {
    bool     gotInitResp;
    bool     gotImgVer;
    uint32_t sysErrType;
    uint32_t totalPackets;
    char     imgVersion[160];
};

inline void parseSysResponse(const uint8_t *buf, uint32_t len, SysRespSummary &out) {
    if (len < sizeof(HfiHeader)) return;
    HfiHeader hdr = {};
    memcpy(&hdr, buf, sizeof(hdr));
    if (hdr.size > len || hdr.size < sizeof(HfiHeader)) return;
    uint32_t off = sizeof(HfiHeader);
    for (uint32_t i = 0; i < hdr.num_packets && off + sizeof(HfiPacket) <= hdr.size; ++i) {
        HfiPacket p = {};
        memcpy(&p, buf + off, sizeof(p));
        if (p.size < sizeof(HfiPacket) || off + p.size > hdr.size) break;
        out.totalPackets++;
        if (p.type == kHfiCmdInit) {
            out.gotInitResp = true;
        } else if (p.type == kHfiPropImageVersion) {
            out.gotImgVer = true;
            const uint32_t plen = p.size - static_cast<uint32_t>(sizeof(HfiPacket));
            if (plen > 0u) {
                const uint32_t take = plen < (sizeof(out.imgVersion) - 1u) ? plen : (sizeof(out.imgVersion) - 1u);
                for (uint32_t k = 0; k < take; ++k) {
                    const uint8_t c = buf[off + sizeof(HfiPacket) + k];
                    out.imgVersion[k] = (c >= 0x20u && c <= 0x7eu) ? static_cast<char>(c) : ' ';
                }
                out.imgVersion[take] = '\0';
            }
        } else if (p.type >= kHfiSysErrorBegin && p.type <= kHfiSysErrorEnd) {
            out.sysErrType = p.type;
        }
        off += p.size;
    }
}

} // namespace opd2515_video

#endif // OPD2515_VIDEO_PROTO_H
