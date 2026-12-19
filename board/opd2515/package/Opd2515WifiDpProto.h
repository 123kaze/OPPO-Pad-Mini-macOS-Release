// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ (zero XNU dependency) WCN7750 SNOC Data Path (DP) & HTT wire codec.
//
// 100% aligned to stock OPD2515 qca_cld3_wcn7750.ko ground truth:
// - hal_get_window_address_7750 (0x42fdd0)
// - hw_srng_table_7750 (.data+0x120e8)
// - hal_tx_populate_bank_register_be (0x434578)
// - dp_tx_hw_enqueue_be (0x3ae6a0) & dp_tx_comp_handler_be (0x3af618)
// - hal_reo_setup_generic_be (0x420b44) & hal_reo_config_7750 (0x4334e8)
// - hal_rxdma_buff_addr_info_set_be (0x422724) & dp_rx_process_be (0x3a94b4)
// - hal_rx_get_tlv_size_generic_be (0x433e08: 0x78 = 120 B)
// - htt_srng_setup (0x3b1270) & htt_h2t_rx_ring_cfg (0x3b1b5c)
//
// Compiled identically into both kernel driver and Mac host unit tests.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_dp {

// 0 disables STA aggregation. Keep the advertised and programmed windows equal.
inline uint16_t rxBaWindow(uint16_t requested, uint16_t limit) {
    if (limit < 2u || requested == 1u) return 0u;
    if (limit > 256u) limit = 256u;
    return requested && requested < limit ? requested : limit;
}

// Non-overlapping REO RX queue descriptor slot pool for STA TIDs 0..15 + TID 16 (non-QoS).
// Never overwrites a slot still bound to any active TID and rotates monotonically across
// the full pool so retired descriptors age through at least (capacity - 17) allocations.
struct ReoQdescPool {
    static constexpr uint32_t kNumTids     = 17u;
    static constexpr uint16_t kInvalidSlot = 0xffffu;

    uint32_t baseOffset = 0u;
    uint32_t stride     = 512u;
    uint32_t capacity   = 0u;
    uint32_t cursor     = 0u;
    uint16_t activeSlot[kNumTids] = {
        kInvalidSlot, kInvalidSlot, kInvalidSlot, kInvalidSlot,
        kInvalidSlot, kInvalidSlot, kInvalidSlot, kInvalidSlot,
        kInvalidSlot, kInvalidSlot, kInvalidSlot, kInvalidSlot,
        kInvalidSlot, kInvalidSlot, kInvalidSlot, kInvalidSlot,
        kInvalidSlot,
    };

    void init(uint32_t baseOff, uint32_t slotStride, uint32_t numSlots) {
        baseOffset = baseOff;
        stride     = slotStride;
        capacity   = numSlots;
        cursor     = 0u;
        releaseAll();
    }

    // Clear active bindings after WMI_PEER_DELETE completes, preserving cursor rotation.
    void releaseAll() {
        for (uint32_t i = 0u; i < kNumTids; ++i) activeSlot[i] = kInvalidSlot;
    }

    // Full reset on WPSS restart (all target REO cache cleared).
    void reset() {
        cursor = 0u;
        releaseAll();
    }

    bool isSlotActive(uint32_t slot) const {
        for (uint32_t i = 0u; i < kNumTids; ++i) {
            if (activeSlot[i] == slot) return true;
        }
        return false;
    }

    uint32_t activeCount() const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kNumTids; ++i) {
            if (activeSlot[i] != kInvalidSlot) ++n;
        }
        return n;
    }

    // Allocate a fresh unused slot for `tid` (0..16), skipping every active slot
    // (including the previous slot of `tid`). Returns DMA byte offset, or 0 on error.
    uint32_t allocForTid(uint32_t tid) {
        if (tid >= kNumTids || capacity <= kNumTids || stride == 0u) return 0u;
        for (uint32_t probe = 0u; probe < capacity; ++probe) {
            uint32_t cand = (cursor + probe) % capacity;
            if (!isSlotActive(cand)) {
                activeSlot[tid] = static_cast<uint16_t>(cand);
                cursor = (cand + 1u) % capacity;
                return baseOffset + cand * stride;
            }
        }
        return 0u;
    }

    uint32_t offsetForTid(uint32_t tid) const {
        if (tid >= kNumTids || activeSlot[tid] == kInvalidSlot) return 0u;
        return baseOffset + static_cast<uint32_t>(activeSlot[tid]) * stride;
    }
};

// SRNG pointers are word offsets. An unreachable head would replay the ring.
inline bool validRingOffset(uint32_t offset, uint32_t words, uint32_t stride) {
    return stride != 0 && offset < words && offset % stride == 0;
}

inline bool readRingHead(uint32_t dma, uint32_t reg, uint32_t tail,
                         uint32_t words, uint32_t stride, uint32_t &head) {
    if (!validRingOffset(reg, words, stride) || !validRingOffset(dma, words, stride) ||
        !validRingOffset(tail, words, stride)) return false;
    head = dma != tail ? dma : reg;
    return true;
}

// ---- Static 3-window BAR address translator (hal_get_window_address_7750 @ 0x42fdd0) ----
inline uint32_t socToBar7750(uint32_t socAddr) {
    uint32_t win = (socAddr >> 19) & 0x3fu;
    uint32_t off = socAddr & 0x7ffffu;
    if (win == 0x14u) return 0x080000u + off; // WBM / REO / TCL (0x00a00000..0x00a7ffff)
    if (win == 0x37u) return 0x100000u + off; // CE0..11         (0x01b80000..0x01bfffff)
    if (win == 0x02u) return 0x180000u + off; // CMEM / UMAC     (0x00100000..0x0017ffff)
    return socAddr;
}

// ---- Verified WCN7750 DP SRNG BAR offsets (hw_srng_table_7750) ----
constexpr uint32_t kBarReo2Sw1R0       = 0x0b8500u; // type 0, ring_id=1,  esz=8, DST, sh=0
constexpr uint32_t kBarReo2Sw1R2       = 0x0bb048u;
constexpr uint32_t kBarReoExcR0        = 0x0b88c0u; // type 1, ring_id=0,  esz=8, DST, sh=8
constexpr uint32_t kBarReoExcR2        = 0x0bb088u;
constexpr uint32_t kBarReoReinjectR0   = 0x0b8320u; // type 2, ring_id=16, esz=8, SRC, sh=9
constexpr uint32_t kBarReoReinjectR2   = 0x0bb028u;
constexpr uint32_t kBarReoCmdR0        = 0x0b82a8u; // type 3, ring_id=20, esz=10, SRC, sh=10
constexpr uint32_t kBarReoCmdR2        = 0x0bb020u;
constexpr uint32_t kBarReoStatusR0     = 0x0b8aa0u; // type 4, ring_id=21, esz=28, DST, sh=11
constexpr uint32_t kBarReoStatusR2     = 0x0bb0a8u;
constexpr uint32_t kBarTclData0R0      = 0x0c4918u; // type 5, ring_id=24, esz=8, SRC, sh=12
constexpr uint32_t kBarTclData0R2      = 0x0c6000u;
constexpr uint32_t kBarWbmIdleLinkR0   = 0x0b4d3cu; // type 11, ring_id=120(0x78), esz=2, SRC(MISC=0x43), sh=17
constexpr uint32_t kBarWbmIdleLinkR2   = 0x0b70b8u;
constexpr uint32_t kBarSw2WbmRelR0     = 0x0b437cu; // type 12, ring_id=121(0x79), esz=8, SRC, sh=18
constexpr uint32_t kBarSw2WbmRelR2     = 0x0b7010u;
constexpr uint32_t kBarWbm2Sw0R0       = 0x0b4e08u; // type 13[0], ring_id=128, esz=8, DST, sh=19 (TX comp, rbm=5)
constexpr uint32_t kBarWbm2Sw0R2       = 0x0b70c8u;
constexpr uint32_t kBarWbm2Sw3R0       = 0x0b4f70u; // type 13[3], ring_id=131, esz=8, DST, sh=22 (RX rel, rbm=8)
constexpr uint32_t kBarWbm2Sw3R2       = 0x0b70e0u;

// ---- WBM Global / Active-Ring Enable / Status registers (wpss_seg06.elf @ 0xc0138a5c, 0xc0139244) ----
constexpr uint32_t kBarWbmGlobalCtrl       = 0x0b4000u; // |= 0x87d in FW WMI_INIT
constexpr uint32_t kBarWbmIdleLinkCtrl     = 0x0b4004u; // bit 0 cleared in FTM contiguous init
constexpr uint32_t kBarWbmInRelEn          = 0x0b4014u; // bit 3 = SW2WBM_RELEASE (latched in FW WMI_INIT)
constexpr uint32_t kBarWbmLinkEn           = 0x0b4020u; // bit 4 = WBM2RXDMA_LINK (latched in FW WMI_INIT)
constexpr uint32_t kBarWbmOutRelEn         = 0x0b4030u; // bit 1 = WBM2SW0 (TX comp), bit 4 = WBM2SW3 (RX rel)
constexpr uint32_t kBarWbmIdleStatus       = 0x0b405cu; // whal_wbm_control.c IDLE_STATUS

// ---- WBM Idle Link Scatter List registers (unused on WCN7750: dp_max_alloc_size=2MiB > 256KiB -> contiguous SRNG) ----
constexpr uint32_t kBarWbmScatterSize      = 0x0b4240u;
constexpr uint32_t kBarWbmScatterTotalSize = 0x0b4244u;
constexpr uint32_t kBarWbmScatterHeadLo    = 0x0b4250u;
constexpr uint32_t kBarWbmScatterHeadHi    = 0x0b4254u;
constexpr uint32_t kBarWbmScatterEndLo     = 0x0b4260u;
constexpr uint32_t kBarWbmScatterEndHi     = 0x0b4264u;
constexpr uint32_t kBarWbmScatterTailLo    = 0x0b4270u;
constexpr uint32_t kBarWbmScatterTailHi    = 0x0b4274u;
constexpr uint32_t kBarWbmScatterCount     = 0x0b427cu;
constexpr uint32_t kBarWbmIdleListCtrl     = 0x0b4d4cu;
constexpr uint32_t kWbmLinkDescSize        = 128u; // hal_get_link_desc_size_7750 @ 0x430c78
constexpr uint32_t kWbmIdleBufBmId         = 1u;   // hal_get_idle_link_bm_id_7750 @ 0x4340a4

// ---- TCL Bank 0 (STA Eth) & Bank 1 (AWDL RAW) & RBM IDs (hal_tx_populate_bank_register_be @ 0x434578) ----
constexpr uint32_t kBarTclBank0            = 0x0c408cu;
constexpr uint32_t kBarTclBank1            = 0x0c4090u;
// Bank 0: encap_type=ETHERNET(2<<1=0x4) | addrx_en(1<<10) | addry_en(1<<11) = 0x00000c04
constexpr uint32_t kTclBank0StaEthVal      = 0x00000c04u;
// Bank 1: encap_type=RAW(0<<1=0x0) | addrx_en(1<<10) | addry_en(1<<11) = 0x00000c00
constexpr uint32_t kTclBank1AwdlRawVal     = 0x00000c00u;
constexpr uint32_t kRbmTxSw0               = 5u; // WBM2SW_RELEASE[0]
constexpr uint32_t kRbmRxSw3               = 8u; // WBM2SW_RELEASE[3]

// ---- REO Configuration registers (hal_reo_setup_generic_be @ 0x420b44, hal_reo_config_7750 @ 0x4334e8) ----
constexpr uint32_t kBarReoGeneralEnable    = 0x0b8000u; // RMW |= 0x0c
constexpr uint32_t kBarReoDstCtrlIx0       = 0x0b8004u;
constexpr uint32_t kBarReoDstCtrlIx1       = 0x0b8008u;
constexpr uint32_t kBarReoDstCtrlIx2       = 0x0b800cu; // 0x11111111 -> all to REO2SW1
constexpr uint32_t kBarReoDstCtrlIx3       = 0x0b8010u; // 0x11111111 -> all to REO2SW1
constexpr uint32_t kBarReoErrDstMapIx0     = 0x0b8038u; // 0x00000000 -> REO_EXCEPTION
constexpr uint32_t kBarReoErrDstMapIx1     = 0x0b803cu;
constexpr uint32_t kBarReoEnablePnInDest   = 0x0b8068u; // 1 (hal_reo_enable_pn_in_dest_7750 @ 0x42ff3c)
constexpr uint32_t kBarReoAgingThres0      = 0x0b8b2cu; // 0x186a0
constexpr uint32_t kBarReoAgingThres1      = 0x0b8b30u; // 0x186a0
constexpr uint32_t kBarReoAgingThres2      = 0x0b8b34u; // 0x186a0
constexpr uint32_t kBarReoAgingThres3      = 0x0b8b38u; // 0x09c40
constexpr uint32_t kBarReoMiscCtl          = 0x0b8ba0u;

// ---- HTT H2T/T2H message types ----
constexpr uint8_t kHttH2tVersionReq        = 0x00u;
constexpr uint8_t kHttH2tSringSetup        = 0x0bu;
constexpr uint8_t kHttH2tRxRingCfg         = 0x0cu;
constexpr uint8_t kHttT2hVersionConf       = 0x00u;
constexpr uint8_t kHttT2hRxAddba           = 0x05u; // dp_htt_t2h_msg_handler @ 0x3b4054
constexpr uint8_t kHttT2hRxDelba           = 0x06u;
constexpr uint8_t kHttT2hPeerMapV2         = 30u;   // dp_htt_t2h_msg_handler @ 0x3b4150
constexpr uint8_t kHttT2hPeerUnmapV2       = 31u;   // dp_htt_t2h_msg_handler @ 0x3b4340
constexpr uint8_t kHttT2hPeerMapV3         = 43u;   // dp_htt_t2h_msg_handler @ 0x3b41e4
constexpr uint8_t kHttT2hRxAddbaV2         = 49u;   // dp_htt_t2h_msg_handler @ 0x3b43e0

constexpr uint8_t kHttRxdmaMacBufRingId       = 0u;    // HTT_SRING_SETUP (0x0b): pdev->rx_mac_buf_ring[0] (0xb9 -> htt_ring_id=0, SW_TO_HW, pdev_id=1)
constexpr uint8_t kHttRxdmaHostBufRingId      = 5u;    // HTT_SRING_SETUP (0x0b): soc->rx_refill_buf_ring[0] (0xb8 -> htt_ring_id=5, SW_TO_SW, pdev_id=0)
constexpr uint8_t kHttMgmtRxBufRingId         = 0x0fu; // HTT_SRING_SETUP (0x0b): dp_send_htt_mgmt_rx_buf_refil_srng_setup @ 0x3baa7c
constexpr uint8_t kHttRxRingCfgHostBufRingId  = 0u;    // HTT_RX_RING_CFG (0x0c): htt_h2t_rx_ring_cfg @ 0x3b1c90
constexpr uint8_t kHttRxRingCfgPdevId         = 1u;    // HTT_RX_RING_CFG (0x0c): htt_h2t_rx_ring_cfg @ 0x3b1de8 (pdev 0 + 1)
constexpr uint8_t kHttRingTypeSwToHwActual    = 1u;    // HTT_SW_TO_HW_RING (local_cc=0x1000000 in htt_srng_setup)
constexpr uint8_t kHttRingTypeSwToHw          = 2u;    // HTT_SW_TO_SW_RING (local_cc=0x2000000 in htt_srng_setup)

// ---- WCN7750 MGMT_RX_SRNG constants (wlan_mgmt_rx_srng_pdev_create_notification @ 0x5f87d8) ----
constexpr uint32_t kMgmtRxSrngEntries         = 128u;  // 0x80 entries * 2 dwords = 256 dwords (1024 B)
constexpr uint32_t kMgmtRxSrngBufSize         = 3520u; // 0xdc0 bytes (wlan_mgmt_rx_srng_alloc_buf @ 0x5f86d8)
constexpr uint32_t kWmiPdevParamMgmtRxReapThr = 0xf6u; // 246 (target_if_mgmt_rx_srng_send_reap_event_threshold @ 0x5f959c)

// ---- WCN7750 rx_pkt_tlvs constants (hal_rx_get_tlv_size_generic_be @ 0x433e08) ----
constexpr uint32_t kRxPktTlvSize           = 0x78u; // 120 B (msdu_end @ 0x00 [64B], mpdu_start @ 0x40 [56B])
constexpr uint32_t kRxMsduEndOff           = 0x00u;
constexpr uint32_t kRxMpduStartOff         = 0x40u;
// Word-mask subscription (dp_rx_word_mask_subscribe_be @ 0x3ab518, hal_rx_*_wmask_get_be @ 0x433068/0x433074)
constexpr uint32_t kHttRxWordMaskEnable    = 0x00800000u;
constexpr uint32_t kHalRxMpduStartWmaskBe  = 0x000007b8u;
constexpr uint32_t kHalRxMsduEndWmaskBe    = 0x000115cau;

// ---- HTT H2T Message Builders ----
inline uint32_t buildHttVersionReq(uint32_t out[1]) {
    out[0] = 0u;
    return 4u;
}

inline uint32_t buildHttSringSetupRxdmaBuf(uint32_t out[14],
                                           uint64_t ringBaseIova,
                                           uint32_t numEntries,
                                           uint64_t hpRemoteIova,
                                           uint64_t tpRemoteIova,
                                           uint16_t maxBufSize) {
    memset(out, 0, 56u);
    // word[0]: msg_type=0x0b | pdev_id=0<<8 | ring_id=5<<16 | ring_type=2<<24 = 0x0205000b
    out[0]  = static_cast<uint32_t>(kHttH2tSringSetup) |
              (0u << 8) |
              (static_cast<uint32_t>(kHttRxdmaHostBufRingId) << 16) |
              (static_cast<uint32_t>(kHttRingTypeSwToHw) << 24);
    out[1]  = static_cast<uint32_t>(ringBaseIova);
    out[2]  = static_cast<uint32_t>(ringBaseIova >> 32);
    // word[3]: ring_size_words[15:0] | entry_size_words(2)<<16
    out[3]  = ((numEntries * 2u) & 0xffffu) | (2u << 16);
    out[4]  = static_cast<uint32_t>(hpRemoteIova);
    out[5]  = static_cast<uint32_t>(hpRemoteIova >> 32);
    out[6]  = static_cast<uint32_t>(tpRemoteIova);
    out[7]  = static_cast<uint32_t>(tpRemoteIova >> 32);
    out[8]  = 0u; // MSI lo (polling)
    out[9]  = 0u; // MSI hi
    out[10] = 0u; // MSI data
    out[11] = 0u; // intr_info
    out[12] = 0u; // low_threshold (htt_srng_setup @ 0x3b1858, NOT maxBufSize)
    (void)maxBufSize;
    out[13] = 0u;
    return 56u;
}

// pdev->rx_mac_buf_ring[0] (HAL_RXDMA_BUF ring_num=1 -> ring_id=0xb9 -> htt_ring_id=0, SW_TO_HW, pdev_id=1).
// Verified from dp_pdev_init_wifi3 @ 0x3c8008 + dp_soc_attach_target_wifi3 @ 0x3c3a10 + htt_srng_setup @ 0x3b1270,
// and WPSS firmware htt_tgt_sring_setup (0xc02589b0) -> rx_src_ring_setup(ring_id=2) (0xc0235f38) which clears
// rx_ctxt+0x2bc bit 2 so rx_ctxt+0x2bc transitions to 0x00200080 and unlocks wal_rx_resume() + PHY_ON.
inline uint32_t buildHttSringSetupRxdmaMacBuf(uint32_t out[14],
                                              uint64_t ringBaseIova,
                                              uint32_t numEntries,
                                              uint64_t hpRemoteIova,
                                              uint64_t tpRemoteIova,
                                              uint8_t  pdevId = kHttRxRingCfgPdevId) {
    memset(out, 0, 56u);
    // word[0]: msg_type=0x0b | pdev_id<<8 (1=mac0) | ring_id=0<<16 | ring_type=1<<24 = 0x0100010b
    out[0] = static_cast<uint32_t>(kHttH2tSringSetup) |
             (static_cast<uint32_t>(pdevId) << 8) |
             (static_cast<uint32_t>(kHttRxdmaMacBufRingId) << 16) |
             (static_cast<uint32_t>(kHttRingTypeSwToHwActual) << 24);
    out[1] = static_cast<uint32_t>(ringBaseIova);
    out[2] = static_cast<uint32_t>(ringBaseIova >> 32);
    // word[3]: ring_size_words[15:0] | entry_size_words(2)<<16 | bit25 (bVar3=true in htt_srng_setup)
    out[3] = ((numEntries * 2u) & 0xffffu) | (2u << 16) | (1u << 25);
    out[4] = static_cast<uint32_t>(hpRemoteIova);
    out[5] = static_cast<uint32_t>(hpRemoteIova >> 32);
    out[6] = static_cast<uint32_t>(tpRemoteIova);
    out[7] = static_cast<uint32_t>(tpRemoteIova >> 32);
    return 56u;
}

inline uint32_t buildHttSringSetupMgmtRxBuf(uint32_t out[14],
                                            uint64_t ringBaseIova,
                                            uint32_t numEntries,
                                            uint64_t hpRemoteIova,
                                            uint64_t tpRemoteIova) {
    memset(out, 0, 56u);
    // Verified from dp_send_htt_mgmt_rx_buf_refil_srng_setup @ 0x3baa7c -> htt_srng_setup @ 0x3b1a78:
    //   word[0]: msg_type=0x0b | pdev_id=0<<8 | htt_ring_id=0x0f<<16 | ring_type=2<<24 = 0x020f000b
    //   word[3]: ring_size_words[15:0]=0x0100 | entry_size_words(2)<<16 = 0x00020100
    out[0] = static_cast<uint32_t>(kHttH2tSringSetup) |
             (0u << 8) |
             (static_cast<uint32_t>(kHttMgmtRxBufRingId) << 16) |
             (static_cast<uint32_t>(kHttRingTypeSwToHw) << 24);
    out[1] = static_cast<uint32_t>(ringBaseIova);
    out[2] = static_cast<uint32_t>(ringBaseIova >> 32);
    out[3] = ((numEntries * 2u) & 0xffffu) | (2u << 16);
    out[4] = static_cast<uint32_t>(hpRemoteIova);
    out[5] = static_cast<uint32_t>(hpRemoteIova >> 32);
    out[6] = static_cast<uint32_t>(tpRemoteIova);
    out[7] = static_cast<uint32_t>(tpRemoteIova >> 32);
    return 56u;
}

// MGMT_RX_SRNG descriptor (hal_rxdma_buff_addr_info_set_be @ 0x422724, rbm = 0 per 0x5f8ac8)
inline void encodeMgmtRxBufDesc(uint32_t desc[2], uint64_t bufIova, uint32_t swCookie) {
    desc[0] = static_cast<uint32_t>(bufIova);
    desc[1] = static_cast<uint32_t>((bufIova >> 32) & 0xffu) |
              ((swCookie & 0xfffffu) << 12);
}

// Reap count calculation verified from wlan_mgmt_rx_srng_reap_buf @ 0x5f81ac..0x5f81ec:
//   diff = (tp > hp) ? (tp - hp) : (tp - hp + ringSizeWords); avail = diff / 2; reap = avail - 1 (keep 1 empty slot).
inline uint32_t mgmtRxSrngAvailToReap(uint32_t hpWords, uint32_t tpWords, uint32_t ringSizeWords) {
    if (ringSizeWords < 4u || hpWords >= ringSizeWords || tpWords >= ringSizeWords) return 0u;
    uint32_t diff = (tpWords > hpWords) ? (tpWords - hpWords) : (tpWords + ringSizeWords - hpWords);
    uint32_t availSlots = diff / 2u;
    return (availSlots > 1u) ? (availSlots - 1u) : 0u;
}

inline uint32_t buildHttRxRingSelectionCfg(uint32_t out[29], uint16_t rxBufSize,
                                           uint8_t pdevId = kHttRxRingCfgPdevId) {
    memset(out, 0, 116u);
    // word[0]: msg_type=0x0c | pdev_id<<8 (1=mac0, 2=mac1) | ring_id=0<<16 | offset_valid=1<<26
    // Verified from dp_rxdma_ring_sel_cfg_be @ 0x3a70b4 + htt_h2t_rx_ring_cfg @ 0x3b1c90 & 0x3b1de8
    out[0] = static_cast<uint32_t>(kHttH2tRxRingCfg) |
             (static_cast<uint32_t>(pdevId) << 8) |
             (static_cast<uint32_t>(kHttRxRingCfgHostBufRingId) << 16) |
             (1u << 26);
    out[1] = static_cast<uint32_t>(rxBufSize);
    out[2] = 0u;
    out[3] = 0u;
    out[4] = 0x01000000u; // FP_CTRL (BAR) matching dp_rxdma_ring_sel_cfg_be
    out[5] = 0x01240000u; // FP_DATA: UC(bit21=0x200000) | MCAST(bit18=0x40000) | BCAST(bit24=0x1000000)
    out[6] = 0x0000000du; // TLV enable: mpdu_start(bit0) | msdu_end(bit2) | rx_packet(bit3)
    out[7] = kRxPktTlvSize; // rx_pkt_offset = 0x78 (120), rx_header_offset = 0
    out[8] = (kRxMpduStartOff << 16) | 0u; // mpdu_start_offset = 0x40, msdu_start_offset = 0
    out[9] = kRxMsduEndOff; // msdu_end_offset = 0, mpdu_end_offset = 0
    out[10] = 0u;           // attention_offset = 0
    // Word-mask subscription (dp_rx_word_mask_subscribe_be @ 0x3ab518 -> [x25+0x2c, +0x38, +0x3c]):
    // Required so WCN7750 RXPCU emits compact 120B rx_pkt_tlvs instead of uncompressed 512B+ TLVs!
    out[11] = kHttRxWordMaskEnable;   // +0x2c: bit 23 enable
    out[14] = kHalRxMpduStartWmaskBe; // +0x38: 0x000007b8
    out[15] = kHalRxMsduEndWmaskBe;   // +0x3c: 0x000115ca
    return 116u;
}

// ---- Hardware Descriptor Codecs ----

// TCL_DATA_CMD (8 words / 32B) verified from dp_tx_hw_enqueue_be @ 0x3ae714..0x3ae800
inline void encodeTclDataCmd(uint32_t desc[8],
                             uint64_t bufIova,
                             uint32_t swCookie,
                             uint16_t dataLen,
                             uint8_t  vdevId,
                             uint8_t  bankId,
                             bool     isEapol) {
    desc[0] = static_cast<uint32_t>(bufIova);
    desc[1] = static_cast<uint32_t>((bufIova >> 32) & 0xffu) |
              ((kRbmTxSw0 & 0xfu) << 8) |
              ((swCookie & 0xfffffu) << 12);
    // info0: buf_type=0 (direct MSDU), bank_id[7:2], eapol/special flags
    desc[2] = (static_cast<uint32_t>(bankId & 0x3fu) << 2) | (isEapol ? 0x00000300u : 0u);
    desc[3] = 0u; // info1: meta_data_from_sw
    desc[4] = static_cast<uint32_t>(dataLen); // info2: data_length[15:0] (SW csum)
    // info3: hlos_tid_overwrite(bit0) | eapol_prio(bits 2:1 = 0x6 per dp_tx_hw_enqueue_be @ 0x3ae7f4)
    //        | hlos_tid[7:4] | vdev_id[31:24]
    uint32_t info3 = (static_cast<uint32_t>(vdevId) << 24);
    info3 |= isEapol ? 0x00000067u : 0x00000001u; // hlos_tid_overwrite=1: tid=6+eapol(0x67) or tid=0 BE(0x01)
    desc[5] = info3;
    desc[6] = 0u; // info4: search_index / cache_set_num
    desc[7] = 0u; // info5
}

struct TxCompInfo {
    uint32_t swCookie;
    uint8_t  bufSource;
    uint8_t  releaseReason;
    bool     hwCcDone;
};

// WBM2SW_RELEASE (8 words / 32B) verified from dp_tx_comp_handler_be @ 0x3af78c
inline TxCompInfo decodeWbmTxComp(const uint32_t desc[8]) {
    TxCompInfo info = {};
    info.hwCcDone      = ((desc[2] >> 30) & 1u) != 0u;
    info.bufSource     = static_cast<uint8_t>(desc[2] & 0x7u);
    info.releaseReason = static_cast<uint8_t>((desc[2] >> 13) & 0xfu);
    info.swCookie      = (desc[1] >> 12) & 0xfffffu;
    return info;
}

// RXDMA_BUF (2 words / 8B) verified from hal_rxdma_buff_addr_info_set_be @ 0x422724
inline void encodeRxdmaBufDesc(uint32_t desc[2], uint64_t bufIova, uint32_t swCookie) {
    desc[0] = static_cast<uint32_t>(bufIova);
    desc[1] = static_cast<uint32_t>((bufIova >> 32) & 0xffu) |
              ((kRbmRxSw3 & 0xfu) << 8) |
              ((swCookie & 0xfffffu) << 12);
}

struct ReoDestInfo {
    uint32_t swCookie;
    uint16_t msduLen;
    uint8_t  pushReason;
    uint8_t  reoErrCode;
    bool     isLinkDesc;
    bool     firstMsdu;
    bool     lastMsdu;
};

// REO_DEST_RING (8 words / 32B) verified from dp_rx_process_be @ 0x3a94b4, 0x3a9758..0x3a97f4
inline ReoDestInfo decodeReoDestDesc(const uint32_t desc[8]) {
    ReoDestInfo info = {};
    info.swCookie   = (desc[1] >> 12) & 0xfffffu;
    info.firstMsdu  = (desc[4] & 1u) != 0u;
    info.lastMsdu   = ((desc[4] >> 2) & 1u) != 0u; // bit 1 = msdu_continuation, bit 2 = last_msdu_in_mpdu
    info.msduLen    = static_cast<uint16_t>((desc[4] >> 3) & 0x3fffu);
    info.isLinkDesc = (desc[7] & 1u) != 0u;
    info.pushReason = static_cast<uint8_t>((desc[7] >> 1) & 0x3u);
    info.reoErrCode = static_cast<uint8_t>((desc[7] >> 3) & 0x1fu);
    return info;
}

// WBM2SW_RELEASE[3] RX error descriptor info (hal_rx_wbm_err_info_get_generic_be @ 0x421bd0,
// hal_rx_msdu_link_desc_set_be @ 0x4225c0):
//   desc[2] bits[2:0]   = release_source_module (0=TQM, 1=RXDMA, 2=REO, 3=FW, 4=SW)
//   desc[2] bits[5:3]   = bm_action (0=PUT_IN_IDLE_LIST, 1=RELEASE_MSDU_LIST)
//   desc[2] bits[8:6]   = buffer_or_desc_type (0=RAW_BUFFER/MSDU, 1=MSDU_LINK_DESC, 2=MPDU_LINK_DESC)
//   desc[2] bits[18:17] = rxdma_push_reason
//   desc[2] bits[23:19] = rxdma_error_code
//   desc[2] bits[25:24] = reo_push_reason
//   desc[2] bits[30:26] = reo_error_code
struct WbmRxErrInfo {
    uint32_t swCookie;
    uint8_t  errSrc;          // 0=TQM, 1=RXDMA, 2=REO, 3=FW, 4=SW
    uint8_t  reoPushReason;
    uint8_t  reoErrCode;      // 0=QUEUE_DESC_ADDR_0, 1=QUEUE_DESC_INVALID/NON_BA
    uint8_t  rxdmaPushReason;
    uint8_t  rxdmaErrCode;
    bool     isLinkDesc;
};

inline WbmRxErrInfo decodeWbmRxErrDesc(const uint32_t desc[8]) {
    WbmRxErrInfo info = {};
    info.swCookie        = (desc[1] >> 12) & 0xfffffu;
    info.errSrc          = static_cast<uint8_t>(desc[2] & 0x7u);
    info.rxdmaPushReason = static_cast<uint8_t>((desc[2] >> 17) & 0x3u);
    info.rxdmaErrCode    = static_cast<uint8_t>((desc[2] >> 19) & 0x1fu);
    info.reoPushReason   = static_cast<uint8_t>((desc[2] >> 24) & 0x3u);
    info.reoErrCode      = static_cast<uint8_t>((desc[2] >> 26) & 0x1fu);
    // buffer_or_desc_type is bits[8:6] (0=RAW_BUFFER/MSDU, 1=MSDU_LINK_DESC); bits[5:3] is bm_action!
    info.isLinkDesc      = ((desc[2] >> 6) & 0x7u) == 1u;
    return info;
}

// REO RX queue descriptor initialization (hal_reo_qdesc_setup_be @ 0x423030):
//   TID 16 (non-QoS) = 128 B (0x80), TID 0..15 (QoS) = 512 B (0x200).
inline uint32_t reoQdescSizeForTid(uint32_t tid) {
    return (tid == 16u) ? 0x80u : 0x200u;
}

inline void encodeReoQdescBe(uint32_t *desc, uint32_t tid, uint32_t baWinSize = 1u, uint32_t startSeq = 0u) {
    const uint32_t sz = reoQdescSizeForTid(tid);
    memset(desc, 0, sz);
    desc[0] = 0xddbeef84u;
    desc[1] = tid;
    uint32_t acBits = 0u;
    if (tid != 0u && tid != 3u) {
        if (tid == 1u || tid == 2u) acBits = 0x20u;
        else if ((tid & ~1u) == 4u) acBits = 0x40u;
        else                        acBits = 0x60u;
    }
    // Match ath12k hal_reo_qdesc_setup: QoS TIDs (0..15) never use win=1 / RETRY=1.
    uint32_t win = (baWinSize < 1u) ? 1u : baWinSize;
    if (win == 1u && tid != 16u) win = 2u;
    uint32_t w2 = acBits | ((win > 1u) ? 0x03u : 0x103u);
    w2 = (w2 & 0xffe007fbu) | ((win - 1u) * 0x800u);
    desc[2] = (w2 & 0xf1dffffbu) | 0x08000000u;
    desc[3] = (startSeq <= 0xfffu) ? (startSeq << 1) : 0u;
    if (tid != 16u) {
        desc[0x20] = 0xadbeefa4u;
        desc[0x40] = 0xbdbeefa4u;
        desc[0x60] = 0xcdbeefa4u;
    }
}

struct RxPktTlvInfo {
    uint16_t msduLen;
    uint8_t  l3Pad;
    uint8_t  decapFmt;   // 2 = ETHERNET
    uint32_t ethOffset;  // 0x78 + l3Pad
    bool     msduDone;
    bool     decryptedOk;
    bool     hasErr;
};

// rx_pkt_tlvs (120B at RX DMA buffer start) verified from hal_rx_*_be @ 0x4331e4..0x433f84
inline RxPktTlvInfo decodeRxPktTlvs(const uint8_t *rxBuf) {
    auto rd32 = [](const uint8_t *p) -> uint32_t {
        uint32_t v;
        memcpy(&v, p, 4u);
        return v;
    };
    uint32_t w10 = rd32(rxBuf + 0x10u);
    uint32_t w28 = rd32(rxBuf + 0x28u);
    uint32_t w2c = rd32(rxBuf + 0x2cu);
    uint32_t w38 = rd32(rxBuf + 0x38u);
    uint32_t w3c = rd32(rxBuf + 0x3cu);

    RxPktTlvInfo t = {};
    t.msduLen     = static_cast<uint16_t>(w28 & 0x3fffu);
    t.l3Pad       = static_cast<uint8_t>((w10 >> 26) & 0x3u);
    t.decapFmt    = static_cast<uint8_t>((w2c >> 8) & 0x3u);
    t.ethOffset   = kRxPktTlvSize + t.l3Pad;
    t.msduDone    = ((w3c >> 31) & 1u) != 0u;
    t.decryptedOk = (w3c & 0x00001c00u) == 0u;
    // Check mpdu_len_err(27), mic_err(28), decrypt_err(29), fcs_err(31)
    t.hasErr      = (w38 & 0xb8000000u) != 0u;
    return t;
}

// WBM Idle Link scatter entry (8B, hal_set_link_desc_addr_be @ 0x421b8c)
inline void encodeWbmLinkDescEntry(uint32_t desc[2], uint64_t linkDescIova, uint32_t cookie) {
    desc[0] = static_cast<uint32_t>(linkDescIova);
    desc[1] = static_cast<uint32_t>((linkDescIova >> 32) & 0xffu) |
              ((kWbmIdleBufBmId & 0xfu) << 8) |
              ((cookie & 0xfffffu) << 12);
}

struct WbmScatterRegs {
    uint32_t regSize;      // 0x0b4240
    uint32_t regTotalSize; // 0x0b4244
    uint32_t regHeadLo;    // 0x0b4250
    uint32_t regHeadHi0;   // 0x0b4254 (initial)
    uint32_t regHeadHi1;   // 0x0b4254 (with | 0x500)
    uint32_t regEndLo;     // 0x0b4260
    uint32_t regEndHi;     // 0x0b4264
    uint32_t regTailLo;    // 0x0b4270
    uint32_t regTailHi;    // 0x0b4274
    uint32_t regCount;     // 0x0b427c (numLinkDescs << 1)
    uint32_t regCtrl;      // 0x0b4d4c (1)
};

// Single-scatter-buffer register values verified from hal_setup_link_idle_list_generic_be @ 0x434198
inline WbmScatterRegs computeWbmScatterRegs(uint64_t scatterBufIova, uint32_t scatterBufSize,
                                            uint32_t numLinkDescs) {
    WbmScatterRegs r = {};
    uint32_t effSize = scatterBufSize - 8u;
    uint32_t lastEndOff = numLinkDescs * 8u;
    uint32_t hi = static_cast<uint32_t>((scatterBufIova >> 32) & 0xffu);
    r.regSize      = ((effSize >> 4) & 0x7fcu) | 0x2u;
    r.regTotalSize = (effSize << 10) & 0xffff0000u;
    r.regHeadLo    = static_cast<uint32_t>(scatterBufIova);
    r.regHeadHi0   = hi;
    r.regHeadHi1   = hi | 0x500u;
    r.regEndLo     = static_cast<uint32_t>(scatterBufIova);
    r.regEndHi     = hi | (((lastEndOff >> 2) & 0x1fffu) << 8);
    r.regTailLo    = static_cast<uint32_t>(scatterBufIova);
    r.regTailHi    = hi;
    r.regCount     = numLinkDescs << 1;
    r.regCtrl      = 1u;
    return r;
}

// SW2WBM_RELEASE link descriptor return (32B, hal_rx_msdu_link_desc_set_be @ 0x4225c0):
//   0x44 = src=SW(4) | buffer_or_desc_type=MSDU_LINK_DESC(1<<6)
//   action=0 (HAL_BM_ACTION_PUT_IN_IDLE_LIST, verified in dp_rx_msdus_drop @ 0x3e6a8c & dp_rx_err_process @ 0x3ea61c) -> w[2] = 0x44
//   action=1 (HAL_BM_ACTION_RELEASE_MSDU_LIST, dp_rx_err_process @ 0x3eafb4) -> w[2] = 0x4c
inline void encodeSw2WbmLinkReturn(uint32_t desc[8], uint32_t addrLo, uint32_t addrHiInfo, uint32_t action = 0u) {
    memset(desc, 0, 32u);
    desc[0] = addrLo;
    desc[1] = addrHiInfo;
    desc[2] = 0x44u | ((action << 3) & 0x638u);
}

// ---- HTT T2H PEER_MAP_V2/V3 & RX_ADDBA/V2 decoders (dp_htt_t2h_msg_handler @ 0x3b4054..0x3b43f4) ----
struct HttPeerMapInfo {
    bool     valid;
    uint8_t  vdevId;
    uint16_t peerId;
    uint8_t  mac[6];
};

inline HttPeerMapInfo decodeHttT2hPeerMap(const uint8_t *htt, uint32_t len) {
    HttPeerMapInfo info = {};
    if (!htt || len < 10u) return info;
    uint8_t msg = htt[0];
    if (msg != kHttT2hPeerMapV2 && msg != kHttT2hPeerMapV3) return info;
    uint32_t w0 = static_cast<uint32_t>(htt[0]) | (static_cast<uint32_t>(htt[1]) << 8) |
                  (static_cast<uint32_t>(htt[2]) << 16) | (static_cast<uint32_t>(htt[3]) << 24);
    info.valid  = true;
    info.vdevId = static_cast<uint8_t>((w0 >> 8) & 0xffu);
    info.peerId = static_cast<uint16_t>((w0 >> 16) & 0xffffu);
    memcpy(info.mac, htt + 4u, 6u);
    return info;
}

struct HttRxAddbaInfo {
    bool     valid;
    uint16_t peerId;
    uint8_t  tid;
    uint16_t winSize;
};

inline HttRxAddbaInfo decodeHttT2hRxAddba(const uint8_t *htt, uint32_t len) {
    HttRxAddbaInfo info = {};
    if (!htt || len < 4u) return info;
    uint32_t w0 = static_cast<uint32_t>(htt[0]) | (static_cast<uint32_t>(htt[1]) << 8) |
                  (static_cast<uint32_t>(htt[2]) << 16) | (static_cast<uint32_t>(htt[3]) << 24);
    uint8_t msg = static_cast<uint8_t>(w0 & 0xffu);
    if (msg == kHttT2hRxAddba) {
        info.valid   = true;
        info.winSize = static_cast<uint16_t>(((w0 >> 8) & 0xffu) + 1u);
        info.tid     = static_cast<uint8_t>((w0 >> 16) & 0xfu);
        info.peerId  = static_cast<uint16_t>((w0 >> 20) & 0xfffu);
        return info;
    }
    if (msg == kHttT2hRxAddbaV2 && len >= 6u) {
        uint16_t w4 = static_cast<uint16_t>(htt[4] | (static_cast<uint16_t>(htt[5]) << 8));
        info.valid   = true;
        info.tid     = static_cast<uint8_t>((w0 >> 16) & 0xfu);
        info.peerId  = static_cast<uint16_t>((w0 >> 20) & 0xfffu);
        info.winSize = static_cast<uint16_t>(w4 & 0x1fffu);
        return info;
    }
    return info;
}

// REO_UPDATE_RX_REO_QUEUE descriptor (40 B = 10 words) on REO_CMD SRNG (ring_id=20, esz=10).
// Use the ath12k Wi-Fi 7 HAL_REO_UPD_RX_QUEUE layout. SVLD is distinct
// from IGNORE_AMPDU, which belongs to INFO1 and is set at queue creation.
//   desc[0] = 0x4953 << 1 = 0x000092a6 (TLV tag=0x53 REO_UPDATE_RX_REO_QUEUE)
//   desc[1] = cmdNum | (statusReq << 16)
//   desc[2] = qdescIova[31:0]
//   desc[3] = qdescIova[39:32] | update_ba_window_size(bit 18) | update_svld(bit 25)
//                              | [update_ssn(bit 26) if ssn <= 0xfff && baWinSize >= 2]
//   desc[4] = 0
//   desc[5] = BA window minus one, SVLD (bit 12), SSN (bits 13..24)
inline void encodeReoCmdUpdateRxQueueBe(uint32_t desc[10], uint16_t cmdNum, uint64_t qdescIova,
                                        uint32_t baWinSize, bool statusReq = true,
                                        uint16_t ssn = 0xffffu, bool setSvld = false) {
    memset(desc, 0, 40u);
    const bool enableBa = (baWinSize >= 2u);
    const bool hasSsn   = enableBa && (ssn <= 0xfffu);
    // Match ath12k hal_reo_cmd_update_rx_queue: QoS BA window is at least 2 (win-1 >= 1), RETRY=0.
    uint32_t win = enableBa ? baWinSize : 2u;
    if (win > 1024u) win = 1024u;
    // Clear RETRY(15), update BA_WINDOW_SIZE(18), and clear stale SEQ_2K_ERR(27)/PN_ERR(28).
    // On ADDBA/DELBA (hasSsn || !enableBa), set UPD_SVLD(25) with SVLD=0 (matching qca-wifi-host-cmn
    // dp_rx_tid_update_wifi3 dp_set_ssn_valid_flag(&params, 0)) so REO learns SSN cleanly without
    // triggering FRAME_2K_JUMP (5) / FRAME_OOR (7).
    uint32_t updFlags = (1u << 15) | (1u << 18) | (1u << 27) | (1u << 28);
    if (hasSsn || !enableBa) updFlags |= (1u << 25);
    if (hasSsn) updFlags |= (1u << 26);
    desc[0] = 0x000092a6u;
    desc[1] = static_cast<uint32_t>(cmdNum) | (statusReq ? 0x00010000u : 0u);
    desc[2] = static_cast<uint32_t>(qdescIova);
    desc[3] = static_cast<uint32_t>((qdescIova >> 32) & 0xffu) | updFlags;
    desc[4] = 0u; // info1: RETRY(bit24)=0
    desc[5] = (win - 1u) | ((hasSsn && setSvld) ? (1u << 12) : 0u); // info2: SVLD(bit12), SEQ_2K_ERR(bit25)=0, PN_ERR(bit26)=0
    if (hasSsn) desc[5] |= (static_cast<uint32_t>(ssn) << 13);
}


inline void encodeReoCmdGetQueueStatsBe(uint32_t desc[10], uint16_t cmdNum, uint64_t qdescIova,
                                        bool clearStats = false) {
    memset(desc, 0, 40u);
    // HAL_REO_GET_QUEUE_STATS (0x119), 36B body -> (0x119 << 1) | (36 << 10) = 0x00009232
    desc[0] = 0x00009232u;
    desc[1] = static_cast<uint32_t>(cmdNum) | 0x00010000u;
    desc[2] = static_cast<uint32_t>(qdescIova);
    desc[3] = static_cast<uint32_t>((qdescIova >> 32) & 0xffu) | (clearStats ? 0x100u : 0u);
}

} // namespace opd2515_dp
