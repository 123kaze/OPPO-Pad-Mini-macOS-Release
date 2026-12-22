// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ (zero XNU dependency) WCN7750 CE / HTC / WMI wire protocol codec.
//
// 100% aligned byte-for-byte to stock OPD2515 qca_cld3_wcn7750.ko ground truth.
// Compiled identically into both kernel (Opd2515Wifi.cpp) and Mac host unit tests
// (tests/wifi_host_test.cpp) per AGENTS.md Iron Rule #4.5.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_wmi {

inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline void wrLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
inline void wrLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}
inline uint32_t makeTlvHdr(uint16_t tag, uint16_t len) {
    return (static_cast<uint32_t>(tag) << 16) | static_cast<uint32_t>(len);
}
inline void wrWmiMac(uint8_t *p, const uint8_t mac[6]) {
    wrLe32(p + 0u, rdLe32(mac));
    wrLe32(p + 4u, rdLe16(mac + 4u));
}

// ---- CE SRNG descriptor codecs ----
// CE_SRC 16B descriptor (ce_send_nolock_srng @ 0x4272fc)
inline void encodeCeSrcDesc(uint32_t desc[4], uint64_t iova, uint16_t len, uint16_t metaInfo) {
    desc[0] = static_cast<uint32_t>(iova);
    desc[1] = static_cast<uint32_t>((iova >> 32) & 0xffu) | (static_cast<uint32_t>(len) << 16);
    desc[2] = static_cast<uint32_t>(metaInfo);
    desc[3] = 0u;
}
// CE_DST 8B descriptor (ce_recv_buf_enqueue_srng @ 0x427894)
inline void encodeCeDstDesc(uint32_t desc[2], uint64_t iova) {
    desc[0] = static_cast<uint32_t>(iova);
    desc[1] = static_cast<uint32_t>((iova >> 32) & 0xffu);
}
// CE_DST_R0 + 0xb0 MAX_BUFFER_LENGTH RMW (hal_srng_setup_idx @ 0x425ea8)
inline uint32_t encodeCeDstMaxBufLen(uint32_t oldReg, uint16_t maxPkt) {
    return (oldReg & 0xffff0000u) | static_cast<uint32_t>(maxPkt);
}

// ---- HTC constants & frame codecs ----
constexpr uint16_t kHtcMsgReady           = 0x0001u;
constexpr uint16_t kHtcMsgConnectSvc      = 0x0002u;
constexpr uint16_t kHtcMsgConnectSvcResp  = 0x0003u;
constexpr uint16_t kHtcMsgSetupCompleteEx = 0x0005u;
constexpr uint16_t kHtcSvcWmiControl      = 0x0100u;
constexpr uint16_t kHtcSvcHttData         = 0x0300u;

inline uint32_t encodeHtcFrame(uint8_t *out, uint32_t cap, uint8_t ep,
                               const uint8_t *payload, uint16_t payloadLen) {
    if (cap < 8u + payloadLen) return 0u;
    out[0] = ep;
    out[1] = 0u;
    wrLe16(out + 2u, payloadLen);
    out[4] = 0u; out[5] = 0u; out[6] = 0u; out[7] = 0u;
    if (payloadLen > 0u && payload) memcpy(out + 8u, payload, payloadLen);
    return 8u + payloadLen;
}

inline uint32_t buildHtcConnectSvc(uint8_t out[8], uint16_t svcId, bool disableFlow, uint8_t creditAlloc) {
    memset(out, 0, 8u);
    wrLe16(out + 0u, kHtcMsgConnectSvc);
    wrLe16(out + 2u, svcId);
    out[4] = disableFlow ? 0x08u : 0x00u;
    out[5] = creditAlloc;
    return 8u;
}

inline uint32_t buildHtcSetupCompleteEx(uint8_t out[12], bool disableFlow) {
    memset(out, 0, 12u);
    wrLe16(out + 0u, kHtcMsgSetupCompleteEx);
    wrLe32(out + 4u, disableFlow ? 0x00000002u : 0x00000000u);
    return 12u;
}

// ---- WMI Command & Event IDs (verified from qca_cld3_wcn7750.ko) ----
constexpr uint32_t kWmiEvtIdMask              = 0x00ffffffu; // wmi_process_fw_event_handler @ 0xe6d10

constexpr uint32_t kWmiCmdInit                = 0x00000001u; // init_cmd_send_tlv @ 0xf4258
constexpr uint32_t kWmiCmdStartScan           = 0x00003001u; // send_scan_start_cmd_tlv @ 0xec524
constexpr uint32_t kWmiCmdStopScan            = 0x00003002u; // send_scan_stop_cmd_tlv
constexpr uint32_t kWmiCmdScanChanList        = 0x00003003u; // send_scan_chan_list_cmd_tlv @ 0xed068
constexpr uint32_t kWmiCmdPdevSetRegdomain    = 0x00004001u; // send_regdomain_info_to_fw_cmd_tlv @ 0xf0d9c
constexpr uint32_t kWmiCmdPdevSetParam        = 0x00004003u; // send_pdev_param_cmd_tlv @ 0xea498
constexpr uint32_t kWmiCmdPdevSetBaseMacaddr  = 0x0000400du; // send_set_base_macaddr_indicate_cmd_tlv @ 0x5dd448
constexpr uint32_t kWmiCmdPdevGetTemp         = 0x00004010u; // send_get_temperature_cmd_tlv @ 0x0edc5c
constexpr uint32_t kWmiCmdPdevSetHwMode       = 0x0000401eu; // send_pdev_set_hw_mode_cmd_tlv @ 0xea6f4
constexpr uint32_t kWmiCmdPdevSetAntennaMode  = 0x00004020u; // wma_send_pdev_set_antenna_mode @ 0x388600
constexpr uint32_t kWmiCmdWowHostWakeup       = 0x00013005u; // send_host_wakeup_ind_to_fw_cmd_tlv @ 0x48ba74
constexpr uint32_t kWmiCmdRequestStats        = 0x00016001u; // send_stats_request_cmd_tlv @ 0x438c54
constexpr uint32_t kWmiCmdCoexConfig          = 0x00029003u; // send_coex_config_cmd_tlv @ 0x0f542c
constexpr uint32_t kWmiCmdVdevCreate          = 0x00005001u; // send_vdev_create_cmd_tlv @ 0xe87d0
constexpr uint32_t kWmiCmdVdevDelete          = 0x00005002u; // send_vdev_delete_cmd_tlv
constexpr uint32_t kWmiCmdVdevStart           = 0x00005003u; // send_vdev_start_cmd_tlv @ 0xe8f1c
constexpr uint32_t kWmiCmdVdevRestart         = 0x00005004u; // send_vdev_start_cmd_tlv (is_restart=1, 0xac B)
constexpr uint32_t kWmiCmdVdevUp              = 0x00005005u; // send_vdev_up_cmd_tlv @ 0xe9b54
constexpr uint32_t kWmiCmdVdevStop            = 0x00005006u; // send_vdev_stop_cmd_tlv @ 0xe8d00
constexpr uint32_t kWmiCmdVdevDown            = 0x00005007u; // send_vdev_down_cmd_tlv @ 0xe8e24
constexpr uint32_t kWmiCmdVdevSetParam        = 0x00005008u; // send_vdev_set_param_cmd_tlv @ 0xeb068
constexpr uint32_t kWmiCmdVdevInstallKey      = 0x00005009u; // send_setup_install_key_cmd_tlv @ 0xee930
constexpr uint32_t kWmiCmdVdevSetWmmParams    = 0x0000500du; // WMI_VDEV_SET_WMM_PARAMS_CMD (stock seq 971)
constexpr uint32_t kWmiCmdVdevTsfTstampAction = 0x00005012u; // send_vdev_tsf_tstamp_action_cmd_tlv @ 0xfedc4
constexpr uint32_t kWmiCmdPeerCreate          = 0x00006001u; // send_peer_create_cmd_tlv @ 0xe9d08
constexpr uint32_t kWmiCmdPeerDelete          = 0x00006002u; // send_peer_delete_cmd_tlv @ 0xe94c8
constexpr uint32_t kWmiCmdPeerSetParam        = 0x00006004u; // send_peer_param_cmd_tlv @ 0xe99a4
constexpr uint32_t kWmiCmdPeerAssoc           = 0x00006005u; // send_peer_assoc_cmd_tlv @ 0xeb9b4
constexpr uint32_t kWmiCmdPeerMultiReoSetup   = 0x00006026u;
constexpr uint32_t kWmiCmdPeerReoSetupSingle  = 0x00006013u; // WMI_PEER_REORDER_QUEUE_SETUP_CMDID
constexpr uint16_t kTlvPeerReoSetupSingle     = 0x0225u; // send_peer_multi_rx_reorder_queue_setup_cmd_tlv @ 0xf7408
constexpr uint32_t kWmiCmdMgmtTxSend          = 0x00007008u; // send_mgmt_cmd_tlv @ 0xed538
constexpr uint32_t kWmiCmdOffchanDataTxSend   = 0x00007009u; // send_offchan_data_tx_cmd_tlv @ 0xed7b0
constexpr uint32_t kWmiCmdStaPowersaveMode    = 0x00009001u; // WMI_STA_POWERSAVE_MODE_CMD (stock seq 1437)
constexpr uint32_t kWmiCmdStaPowersaveParam   = 0x00009002u; // WMI_STA_POWERSAVE_PARAM_CMD (stock seq 1429-1436)
constexpr uint32_t kWmiCmdStaKeepalive        = 0x0001c005u; // send_set_sta_keep_alive_cmd_tlv @ 0x5dc8f4
constexpr uint32_t kWmiCmdDbglogCfg           = 0x0001d003u; // send_dbglog_cmd_tlv @ 0xeaf64
constexpr uint32_t kWmiCmdSetCurrentCountry   = 0x0003a001u; // send_set_country_cmd_tlv @ 0xfb314
constexpr uint32_t kWmiCmdSetInitCountry      = 0x0003a004u; // send_user_country_code_cmd_tlv @ 0xfb5a0

constexpr uint32_t kWmiEvtServiceReady        = 0x00000001u;
constexpr uint32_t kWmiEvtReady               = 0x00000002u;
constexpr uint32_t kWmiEvtServiceAvailable    = 0x00000003u;
constexpr uint32_t kWmiEvtScan                = 0x00003001u;
constexpr uint32_t kWmiEvtPdevTemp            = 0x00004008u; // wmi_tlv_attach @ 0x101d40 (TLV 0x0157, degC @ +0x04)
constexpr uint32_t kWmiEvtServiceReadyExt     = 0x00004009u;
constexpr uint32_t kWmiEvtServiceReadyExt2    = 0x00004022u;
constexpr uint32_t kWmiEvtVdevStartResp       = 0x00005001u;
constexpr uint32_t kWmiEvtVdevStopped         = 0x00005002u;
constexpr uint32_t kWmiEvtVdevInstallKeyComp  = 0x00005003u;
constexpr uint32_t kWmiEvtVdevTsfReport       = 0x00005005u; // extract_vdev_tsf_report_event_tlv @ 0xfeea0 (TLV 0x018b)
constexpr uint32_t kWmiEvtVdevDeleteResp      = 0x00005006u; // extract_vdev_delete_resp_tlv @ 0x103ca8 & wpss 0xc03e5bf0 (TLV 0x01c2)
constexpr uint32_t kWmiEvtPeerStaKickout      = 0x00006001u; // wma_peer_sta_kickout_event_handler @ 0x389d90
constexpr uint32_t kWmiEvtPeerAssocConf       = 0x00006006u; // TLV 0x01b2: +0x10 status
constexpr uint32_t kWmiEvtPeerDeleteResp      = 0x00006007u; // TLV 0x01c3: +0x10 status
constexpr uint32_t kWmiEvtPeerCreateConf      = 0x0000601au; // TLV 0x0364: +0x10 status
constexpr uint32_t kWmiEvtMgmtRx              = 0x00007001u; // wmi_tlv_attach @ 0x101d20!
constexpr uint32_t kWmiEvtMgmtTxComp          = 0x00007006u; // wmi_tlv_attach @ 0x101d5c!
constexpr uint32_t kWmiEvtMgmtTxBundleComp    = 0x00007007u; // WMI_MGMT_TX_BUNDLE_COMPLETION_EVENTID
constexpr uint32_t kWmiEvtOffchanDataTxComp   = 0x00007009u; // FW 0xc0397790 (MSG[10363])
constexpr uint32_t kWmiEvtMgmtSrngReap        = 0x0000700eu; // target_if_mgmt_srng_reap_event_handler @ 0x5f96f8
constexpr uint32_t kWmiEvtRoam                = 0x0000b001u; // wmi_tlv_attach @ 0x101d98 (TLV0 +4 vdev, +8 reason: 1/7=BMISS)
constexpr uint32_t kWmiEvtUpdateStats         = 0x0001d004u; // wmi_tlv_attach @ 0x10244c (TLV 0x0046 fixed + 240B wmi_pdev_stats)
constexpr uint32_t kWmiEvtDiagDataContainer   = 0x0001d00du; // fw_diag_data_event_handler @ 0x45ddc4
constexpr uint32_t kWmiEvtDiagEvent           = 0x0001d011u; // diag_fw_handler @ 0x45de94
constexpr uint32_t kWmiEvtRegChanListCc       = 0x0003a001u; // extract_reg_chan_list_update_event_tlv @ 0x0f9054
constexpr uint32_t kWmiEvtRegChanListCcExt    = 0x0003a003u; // extract_reg_chan_list_ext_update_event_tlv @ 0x0f94e0

// ---- WMI TLV Tags ----
constexpr uint16_t kTlvArrayUint32            = 0x0010u;
constexpr uint16_t kTlvArrayByte              = 0x0011u;
constexpr uint16_t kTlvArrayStruc             = 0x0012u;
constexpr uint16_t kTlvArrayFixedStruc        = 0x0013u;
constexpr uint16_t kTlvInitCmdFixed           = 0x004au;
constexpr uint16_t kTlvResourceConfig         = 0x004bu;
constexpr uint16_t kTlvHostMemChunk           = 0x004cu;
constexpr uint16_t kTlvStartScanFixed         = 0x004du;
constexpr uint16_t kTlvStopScanFixed          = 0x004eu;
constexpr uint16_t kTlvScanChanListFixed      = 0x004fu;
constexpr uint16_t kTlvWmiChannel             = 0x0050u;
constexpr uint16_t kTlvPdevSetRegdomainFixed  = 0x0051u;
constexpr uint16_t kTlvPdevSetParamFixed      = 0x0052u;
constexpr uint16_t kTlvVdevCreateFixed        = 0x0056u;
constexpr uint16_t kTlvVdevDeleteFixed        = 0x0057u;
constexpr uint16_t kTlvVdevStartFixed         = 0x0058u;
constexpr uint16_t kTlvVdevUpFixed            = 0x005cu;
constexpr uint16_t kTlvVdevStopFixed          = 0x005du;
constexpr uint16_t kTlvVdevDownFixed          = 0x005eu;
constexpr uint16_t kTlvVdevSetParamFixed      = 0x005fu;
constexpr uint16_t kTlvVdevInstallKeyFixed    = 0x0060u;
constexpr uint16_t kTlvPeerCreateFixed        = 0x0061u;
constexpr uint16_t kTlvPeerDeleteFixed        = 0x0062u;
constexpr uint16_t kTlvPeerSetParamFixed      = 0x0064u;
constexpr uint16_t kTlvPeerAssocFixed         = 0x0065u;
constexpr uint16_t kTlvVhtRateSet             = 0x0066u;
constexpr uint16_t kTlvStaPsModeFixed         = 0x006cu;
constexpr uint16_t kTlvStaPsParamFixed        = 0x006du;
constexpr uint16_t kTlvWowHostWakeupFixed     = 0x0078u;
constexpr uint16_t kTlvStaKeepaliveFixed      = 0x007fu;
constexpr uint16_t kTlvStaKeepaliveArpResp    = 0x0080u;
constexpr uint16_t kTlvRequestStatsFixed      = 0x008fu;
constexpr uint16_t kTlvPdevSetBaseMacaddrFixed= 0x00acu;
constexpr uint16_t kTlvDbglogCfgFixed         = 0x00beu;
constexpr uint16_t kTlvWmmParams              = 0x00c7u;
constexpr uint16_t kTlvPdevGetTempFixed       = 0x0156u;
constexpr uint16_t kTlvVdevTsfTstampActionFixed = 0x018au;
constexpr uint16_t kTlvVdevTsfReportFixed     = 0x018bu;
constexpr uint16_t kTlvVdevTxRxStreams        = 0x019bu;
constexpr uint16_t kTlvMgmtTxSendFixed        = 0x01a6u;
constexpr uint16_t kTlvPdevSetHwModeFixed     = 0x0203u;
constexpr uint16_t kTlvPdevSetAntennaModeFixed= 0x0205u;
constexpr uint16_t kTlvCoexConfigFixed        = 0x020au;
constexpr uint16_t kTlvSetCurrentCountryFixed = 0x025fu;
constexpr uint16_t kTlvOffchanDataTxFixed     = 0x0283u;
constexpr uint16_t kTlvTxSendParams           = 0x0284u;
constexpr uint16_t kTlvHeRateSet              = 0x0285u; // WMI_TAG_HE_RATE_SET (stock seq 861)
constexpr uint16_t kTlvSetInitCountryFixed    = 0x0287u;
constexpr uint16_t kTlvMloPeerAssocParams     = 0x03d0u;
constexpr uint16_t kTlvMloPeerCreateParams    = 0x03d5u;
constexpr uint16_t kTlvMloVdevStartParams     = 0x03d6u;
constexpr uint16_t kTlvPeerMultiReoFixed      = 0x04c5u;
constexpr uint16_t kTlvPeerMultiReoEntry      = 0x04c6u;

// ---- WMI VDEV/PEER parameter IDs & key constants ----
constexpr uint32_t kVdevParamRtsThres         = 0x01u;
constexpr uint32_t kVdevParamFragThres        = 0x02u;
constexpr uint32_t kVdevParamEnableRtsCts     = 0x2cu;
constexpr uint32_t kVdevParamDropUnencry      = 0x2fu;
constexpr uint32_t kVdevParamNss              = 0x22u;
constexpr uint32_t kVdevParamTxEncapType      = 0x30u; // 2 = ETHERNET
constexpr uint32_t kVdevParamRxDecapType      = 0x5bu; // 2 = ETHERNET
constexpr uint32_t kVdevParamRsnCap           = 0xa0u; // WMI_VDEV_PARAM_RSN_CAP (cm_csr_connect_done_ind @ 0x34cdb4, trace seq 910)
constexpr uint32_t kWmiPdevParamPmfQos        = 0x22u; // WMI_PDEV_PARAM_PMF_QOS (wma_send_peer_assoc_req @ 0x370174, trace seq 862)
constexpr uint32_t kWmiAuthWpa2Psk            = 0x0bu; // cm_crypto_authmode_to_wmi_authmode @ 0x190df4
constexpr uint32_t kWmiAuthWpa2PskSha256      = 0x0eu;
constexpr uint32_t kWmiAuthWpa3Sae            = 0x0fu;

constexpr uint32_t kPeerParamAuthorize        = 0x03u; // WMI_PEER_AUTHORIZE (sme_set_peer_authorized @ 0x339f54, trace seq 1179)
constexpr uint32_t kPeerParamDefaultRouting   = 0x13u; // WMI_PEER_PARAM_DEFAULT_ROUTING (19): hash_en(bit0) | (reo_dest_ring<<1)
constexpr uint32_t kPeerDefaultRoutingSw1Hash = 0x03u; // rx_hash_enable=1 | reo_dest_ring=1 (REO2SW1)

constexpr uint32_t kWmiKeyPairwise            = 0x00u; // bit 0 = 0 (target_if_crypto_set_key @ 0x40638)
constexpr uint32_t kWmiKeyGroup               = 0x01u; // bit 0 = 1
constexpr uint32_t kWmiCipherNone             = 0u;
constexpr uint32_t kWmiCipherTkip             = 2u;    // wlan_crypto_cipher_to_wmi_cipher[1] = 2 (.rodata+0x1a7c9c)
constexpr uint32_t kWmiCipherAesCcm           = 4u;    // wlan_crypto_cipher_to_wmi_cipher[3] = 4 (.rodata+0x1a7c9c)
constexpr uint32_t kWmiCipherAesCmac          = 7u;    // BIP-CMAC-128 IGTK (stock seq 1135)

// ---- WMI Peer Flags ----
constexpr uint32_t kPeerFlagAuth              = 0x00000001u;
constexpr uint32_t kPeerFlagQos               = 0x00000002u;
constexpr uint32_t kPeerFlagNeedPtk4Way       = 0x00000004u;
constexpr uint32_t kPeerFlagNeedGtk2Way       = 0x00000010u;
constexpr uint32_t kPeerFlagHe                = 0x00000400u; // 802.11ax WMI_PEER_HE (bit 10)
constexpr uint32_t kPeerFlagHt                = 0x00001000u;
constexpr uint32_t kPeerFlag40Mhz             = 0x00002000u;
constexpr uint32_t kPeerFlagLdpc              = 0x00008000u;
constexpr uint32_t kPeerFlagDynMimops         = 0x00010000u;
constexpr uint32_t kPeerFlagVht               = 0x00200000u;
constexpr uint32_t kPeerFlag80Mhz             = 0x00400000u;
constexpr uint32_t kPeerFlagVhtExt            = 0x02000000u; // stock trace seq 954 (0x0621b016)
constexpr uint32_t kPeerFlag80MhzVht          = 0x04000000u; // send_peer_assoc_cmd_tlv @ 0xebf18
constexpr uint32_t kPeerFlagPmf               = 0x08000000u; // 802.11w WMI_PEER_PMF (bit 27)
constexpr uint32_t kPeerFlag160Mhz            = 0x40000000u; // 160 MHz (stock seq 861)

constexpr uint32_t kWmiPhyMode11acVht80       = 10u; // stock trace seq 736 & 954 (MODE_11AC_VHT80)
constexpr uint32_t kWmiPhyMode11axHe20        = 16u; // MODE_11AX_HE20 (5G/6G ONLY; FW 0xc075f730 bit16=1)
constexpr uint32_t kWmiPhyMode11axHe40        = 17u; // MODE_11AX_HE40 (5G/6G)
constexpr uint32_t kWmiPhyMode11axHe80        = 18u; // MODE_11AX_HE80 (5G/6G; 19 = HE80_80!)
constexpr uint32_t kWmiPhyMode11axHe160       = 20u; // MODE_11AX_HE160 (stock seq 584 & 861)
constexpr uint32_t kWmiPhyMode11axHe20_2g     = 21u; // MODE_11AX_HE20_2G (wmi_host_to_fw_phymode[22], FW bit21=0)
constexpr uint32_t kWmiPhyMode11axHe40_2g     = 22u; // MODE_11AX_HE40_2G (wmi_host_to_fw_phymode[24], FW bit22=0)

// Returns 5 GHz 160 MHz center frequency (MHz) for primary 20 MHz channel, or 0 if not in a 160 MHz block.
inline uint32_t he160CenterFreqMhz(uint32_t primaryMhz) {
    if (primaryMhz >= 5180u && primaryMhz <= 5320u) return 5250u; // ch 36..64
    if (primaryMhz >= 5500u && primaryMhz <= 5640u) return 5570u; // ch 100..128
    return 0u;
}

// Returns 5 GHz 80 MHz center frequency (MHz) for primary 20 MHz channel, or 0 if not in an 80 MHz block.
inline uint32_t vht80CenterFreqMhz(uint32_t primaryMhz) {
    if (primaryMhz >= 5180u && primaryMhz <= 5240u) return 5210u; // ch 36..48
    if (primaryMhz >= 5260u && primaryMhz <= 5320u) return 5290u; // ch 52..64
    if (primaryMhz >= 5500u && primaryMhz <= 5560u) return 5530u; // ch 100..112
    if (primaryMhz >= 5580u && primaryMhz <= 5640u) return 5610u; // ch 116..128
    if (primaryMhz >= 5660u && primaryMhz <= 5720u) return 5690u; // ch 132..144
    if (primaryMhz >= 5745u && primaryMhz <= 5805u) return 5775u; // ch 149..161 (CN social ch 149)
    return 0u;
}

// ---- WMI Host Mem Chunk ----
struct HostMemChunk {
    uint32_t reqId;
    uint64_t iova;
    uint32_t size;
};

// ---- Helper: encode 28B wmi_channel (used by SCAN_CHAN_LIST & VDEV_START) ----
inline void encodeWmiChannel(uint8_t out[28], uint32_t mhz, uint32_t cfreq1,
                             uint32_t phyMode, uint32_t chanFlags, uint8_t maxPowerDbm,
                             bool includeBwIdx = true, uint32_t cfreq2 = 0u) {
    memset(out, 0, 28u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvWmiChannel, 0x18u)); // 0x00500018
    wrLe32(out + 0x04u, mhz);
    wrLe32(out + 0x08u, cfreq1 ? cfreq1 : mhz);
    wrLe32(out + 0x0cu, cfreq2); // band_center_freq2 (160 MHz center for HE160)
    wrLe32(out + 0x10u, (phyMode & 0x3fu) | (chanFlags & ~0x3fu));
    // reg_info_1: min_pwr[7:0]=0 | max_pwr[15:8] | max_reg_pwr[23:16] | reg_class[31:24]
    uint8_t regClass = (mhz >= 5000u) ? 115u : 81u;
    uint32_t reg1 = (static_cast<uint32_t>(maxPowerDbm) << 8) |
                    (static_cast<uint32_t>(maxPowerDbm) << 16) |
                    (static_cast<uint32_t>(regClass) << 24);
    // reg_info_2: ant_max[7:0]=0 | max_tx_pwr[15:8] | max_bw_idx[23:16] (0 for VDEV_START per send_vdev_start_cmd_tlv @ 0xe8fa4)
    uint32_t reg2 = (static_cast<uint32_t>(maxPowerDbm) << 8) | (includeBwIdx ? (1u << 16) : 0u);
    wrLe32(out + 0x14u, reg1);
    wrLe32(out + 0x18u, reg2);
}

// ---- 1. WMI_INIT_CMDID (0x0001) ----
inline uint32_t buildWmiInitCmd(uint8_t *tlv, uint32_t cap,
                                const uint8_t abiVer[24], bool hasAbiVer,
                                uint32_t numVdevs, uint32_t numPeers,
                                uint32_t rxDecapMode,
                                const HostMemChunk *chunks, uint32_t numChunks) {
    const uint32_t total = 0x184u + numChunks * 20u;
    if (cap < total) return 0u;
    memset(tlv, 0, total);
    wrLe32(tlv + 0x000u, makeTlvHdr(kTlvInitCmdFixed, 0x1cu));
    if (hasAbiVer && abiVer) {
        memcpy(tlv + 0x004u, abiVer, 24u);
    } else {
        wrLe32(tlv + 0x004u, 0x01000000u);
        wrLe32(tlv + 0x008u, 0x00000699u);
        wrLe32(tlv + 0x00cu, 0x5f414351u); // "QCA_"
        wrLe32(tlv + 0x010u, 0x00004c4du); // "ML\0\0"
    }
    wrLe32(tlv + 0x01cu, numChunks);

    // Wire offsets directly from WMI_INIT_CMD start (matching [x28, #off] in init_cmd_send_tlv):
    //   TLV1 wmi_resource_config starts at tlv + 0x020 (header 0x004b015c, ends at 0x180).
    wrLe32(tlv + 0x020u, makeTlvHdr(kTlvResourceConfig, 0x15cu));
    wrLe32(tlv + 0x024u, numVdevs);
    wrLe32(tlv + 0x028u, numPeers);
    wrLe32(tlv + 0x02cu, 4u);    // num_offload_peers
    wrLe32(tlv + 0x030u, 4u);    // num_offload_reorder_buffs
    wrLe32(tlv + 0x034u, 2u);    // num_peer_keys
    wrLe32(tlv + 0x038u, 32u);   // num_tids
    wrLe32(tlv + 0x03cu, 16u);   // ast_skid_limit
    wrLe32(tlv + 0x040u, 0x03u); // tx_chain_mask (2x2)
    wrLe32(tlv + 0x044u, 0x03u); // rx_chain_mask (2x2)
    wrLe32(tlv + 0x048u, 40u);   // rx_timeout_pri[0]
    wrLe32(tlv + 0x04cu, 40u);   // rx_timeout_pri[1]
    wrLe32(tlv + 0x050u, 40u);   // rx_timeout_pri[2]
    wrLe32(tlv + 0x054u, 40u);   // rx_timeout_pri[3]
    wrLe32(tlv + 0x058u, rxDecapMode); // 2 = ETHERNET2_DIX
    wrLe32(tlv + 0x05cu, 4u);    // scan_max_pending_req
    wrLe32(tlv + 0x060u, 3u);
    wrLe32(tlv + 0x064u, 3u);
    wrLe32(tlv + 0x068u, 8u);
    wrLe32(tlv + 0x078u, 1024u);
    wrLe32(tlv + 0x07cu, 16u);
    wrLe32(tlv + 0x090u, 2u);
    wrLe32(tlv + 0x094u, 0x420u);      // num_msdu_desc = 1056 (stock wma_open @ 0x37ec3c)
    wrLe32(tlv + 0x098u, 2u);
    wrLe32(tlv + 0x09cu, 1u);          // num_tdls_vdevs (stock init_deinit @ 0x41a24)
    wrLe32(tlv + 0x0a4u, 2u);
    wrLe32(tlv + 0x0a8u, 5u);
    wrLe32(tlv + 0x0acu, 16u);
    wrLe32(tlv + 0x0b0u, 6u);
    // Stock init_cmd_send_tlv + wma_open mandatory WCN7750 resource_config fields & flags:
    wrLe32(tlv + 0x0ccu, 2u);          // max_bssid_rx_filters = 2 (stock wma_open @ 0x37ecf8)
    wrLe32(tlv + 0x0d0u, 0x00040600u); // flag1 ([x28, #0xd0] @ 0xf4510/0xf45f0/0xf4918): 0x200|0x400|0x40000
    wrLe32(tlv + 0x0d4u, 1u);          // [x28, #0xd4]
    wrLe32(tlv + 0x110u, 0x20u);       // cfg+0x10c = 32 (stock wma_open @ 0x37ed3c)
    wrLe32(tlv + 0x130u, 0x00804020u); // flag2 ([x28, #0x130] @ 0xf4848/0xf4954): stock WCN7750 default
    wrLe32(tlv + 0x134u, 0x00104022u); // flag3 ([x28, #0x134] @ 0xf4744/0xf47f8/0xf4984/0xf49c0; NO 0x8000 SMEM_MAILBOX)
    wrLe32(tlv + 0x138u, 0x00000010u); // [x28, #0x138] @ 0xf4498: stock constant 16
    wrLe32(tlv + 0x164u, 4u);          // max_conc_cxns = 4 (stock wma_open @ 0x37ed84)
    wrLe32(tlv + 0x168u, 2u);          // sta_mlo_conn_max_num = 2 (stock wma_open @ 0x37ed94)

    wrLe32(tlv + 0x180u, makeTlvHdr(kTlvArrayStruc, static_cast<uint16_t>(numChunks * 20u)));
    uint32_t pos = 0x184u;
    for (uint32_t i = 0; i < numChunks; ++i) {
        wrLe32(tlv + pos + 0x00u, makeTlvHdr(kTlvHostMemChunk, 0x10u));
        wrLe32(tlv + pos + 0x04u, chunks[i].reqId);
        wrLe32(tlv + pos + 0x08u, static_cast<uint32_t>(chunks[i].iova));
        wrLe32(tlv + pos + 0x0cu, chunks[i].size);
        wrLe32(tlv + pos + 0x10u, static_cast<uint32_t>(chunks[i].iova >> 32));
        pos += 20u;
    }
    return pos;
}

// ---- 2. WMI_SCAN_CHAN_LIST_CMDID (0x3003, send_scan_chan_list_cmd_tlv @ 0x0ed068) ----
inline uint32_t buildWmiScanChanListCmd(uint8_t *out, uint32_t cap,
                                        const uint32_t *freqs, uint32_t numFreqs,
                                        uint32_t pdevId = 0u, bool append = false) {
    if (numFreqs == 0u || numFreqs > 58u) return 0u;
    const uint32_t total = 0x14u + 28u * numFreqs;
    if (cap < total) return 0u;
    memset(out, 0, total);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvScanChanListFixed, 0x0cu)); // 0x004f000c
    wrLe32(out + 0x04u, numFreqs);
    wrLe32(out + 0x08u, (append ? 0x1u : 0x0u) | 0x2u); // bit 1: all_cc_chans / country update
    wrLe32(out + 0x0cu, pdevId);                        // legacy pdev_id = 0
    wrLe32(out + 0x10u, makeTlvHdr(kTlvArrayStruc, static_cast<uint16_t>(28u * numFreqs)));
    for (uint32_t i = 0; i < numFreqs; ++i) {
        uint32_t mhz = freqs[i];
        uint32_t mode = (mhz > 2999u) ? 0u : 1u; // 0=11A (5G), 1=11G (2.4G) per wma_update_channel_list
        // Allow HT | VHT | HE on both bands (and passive only on DFS 5260..5720)
        uint32_t flags = 0x00021800u; // ALLOW_HT(0x800) | ALLOW_VHT(0x1000) | ALLOW_HE(0x20000)
        if (mhz >= 5260u && mhz <= 5720u) flags |= 0x00000480u; // PASSIVE | DFS
        encodeWmiChannel(out + 0x14u + i * 28u, mhz, mhz, mode, flags, 20u);
    }
    return total;
}

// ---- 3. WMI_VDEV_CREATE_CMDID (0x5001, send_vdev_create_cmd_tlv @ 0x0e87d0, 0x5c B) ----
// Supported vdevType on WCN7750 WPSS (0xc03ee950/0xc068da2c): AP(1), STA(2), IBSS(3), MONITOR(4), NAN(5), NDI(7).
// FORBIDDEN: OCB(6) and >=8 trigger hard FW assertion @ 0xc03ee9f8!
inline uint32_t buildWmiVdevCreateCmd(uint8_t *out, uint32_t cap,
                                      uint32_t vdevId, const uint8_t mac[6],
                                      uint32_t pdevId = 0u,
                                      uint32_t vdevType = 2u, uint32_t vdevSubtype = 0u) {
    if (cap < 0x5cu) return 0u;
    if (vdevType == 0u || vdevType == 6u || vdevType >= 8u) return 0u; // HARD GUARD against OCB(6)
    memset(out, 0, 0x5cu);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevCreateFixed, 0x30u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, vdevType);
    wrLe32(out + 0x0cu, vdevSubtype);
    wrWmiMac(out + 0x10u, mac);
    wrLe32(out + 0x18u, 2u); // num_cfg_txrx_streams
    wrLe32(out + 0x1cu, pdevId);
    wrLe32(out + 0x34u, makeTlvHdr(kTlvArrayStruc, 0x20u));
    wrLe32(out + 0x38u, makeTlvHdr(kTlvVdevTxRxStreams, 0x0cu));
    wrLe32(out + 0x3cu, 0u); wrLe32(out + 0x40u, 2u); wrLe32(out + 0x44u, 2u);
    wrLe32(out + 0x48u, makeTlvHdr(kTlvVdevTxRxStreams, 0x0cu));
    wrLe32(out + 0x4cu, 1u); wrLe32(out + 0x50u, 2u); wrLe32(out + 0x54u, 2u);
    // TLV2: empty MLO params (vdev_create_add_mlo_params @ 0x563ec4)
    wrLe32(out + 0x58u, makeTlvHdr(kTlvArrayStruc, 0u));
    return 0x5cu;
}

inline uint32_t buildWmiVdevDeleteCmd(uint8_t out[8], uint32_t vdevId) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevDeleteFixed, 0x04u));
    wrLe32(out + 0x04u, vdevId);
    return 8u;
}

// ---- 4. WMI_VDEV_SET_PARAM_CMDID (0x5008, 0x10 B) ----
inline uint32_t buildWmiVdevSetParamCmd(uint8_t out[16], uint32_t vdevId, uint32_t paramId, uint32_t val) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevSetParamFixed, 0x0cu));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, paramId);
    wrLe32(out + 0x0cu, val);
    return 16u;
}

// ---- 5. WMI_START_SCAN_CMDID (0x3001, send_scan_start_cmd_tlv @ 0x0ec524) ----
inline uint32_t buildWmiStartScanCmdMulti(uint8_t *out, uint32_t cap,
                                          uint32_t scanId, uint32_t vdevId,
                                          const uint32_t *freqs, uint32_t numFreqs,
                                          const uint8_t (*ssids)[32], const uint8_t *ssidLens,
                                          uint32_t rawNumSsids, bool wildcard = true,
                                          bool passive = false, bool connected = false) {
    uint32_t validIdx[10] = {};
    uint32_t numSsids = 0u;
    if (ssids && ssidLens) {
        const uint32_t lim = rawNumSsids < 10u ? rawNumSsids : 10u;
        for (uint32_t i = 0; i < lim; ++i) {
            if (ssidLens[i] > 0u && ssidLens[i] <= 32u) {
                validIdx[numSsids++] = i;
            }
        }
    }
    const uint32_t total = 0xccu + numFreqs * 4u + numSsids * 36u + 8u;
    if (cap < total) return 0u;
    memset(out, 0, total);
    const bool connActive = connected && !passive;
    const bool targetedConn = connActive && numFreqs > 0u && numFreqs <= 3u;
    // Stock wifi_live_state.txt: cold active=60/80(2G), passive=110; connected broad seq 2224: active=40, rest=50..100.
    // Targeted connected scans (1..3 channels, e.g. Instant Hotspot ch 149 bi=300ms where airportd asks dwellTimeOverride=110ms)
    // use 110ms active dwell so hidden/300ms-BI Personal Hotspots are discovered on the first sweep.
    const uint32_t dwell5g = passive ? 200u : (targetedConn ? 110u : (connActive ? 40u : 60u));
    const uint32_t dwell2g = passive ? 200u : (targetedConn ? 110u : (connActive ? 40u : 80u));
    wrLe32(out + 0x00u, makeTlvHdr(kTlvStartScanFixed, 0xa8u));
    wrLe32(out + 0x04u, scanId);
    wrLe32(out + 0x08u, 1u);
    wrLe32(out + 0x0cu, vdevId);
    wrLe32(out + 0x10u, connActive ? 1u : 2u); // stock seq 2224: prio=1 when connected, 2 (HIGH) cold
    wrLe32(out + 0x14u, 0x01ffu); // notify all scan events
    wrLe32(out + 0x18u, dwell5g);                                    // dwell_time_active
    wrLe32(out + 0x1cu, passive ? 200u : 110u);                      // dwell_time_passive
    wrLe32(out + 0x20u, connActive ? 50u : 25u);                     // min_rest_time
    wrLe32(out + 0x24u, connActive ? 100u : 50u);                    // max_rest_time
    wrLe32(out + 0x28u, passive ? 0u : 20u);                         // repeat_probe_time
    wrLe32(out + 0x30u, 25u);                                        // idle_time
    wrLe32(out + 0x34u, connActive ? 30000u : 12000u);               // max_scan_time
    // Stock send_scan_start_cmd_tlv @ 0xec640..0xeca30 (verified at 4 .ko sites):
    //   bit 0 (0x0001) = WMI_SCAN_FLAG_PASSIVE (0xec644: and w8, w8, #0x1)
    //   bit 1 (0x0002) = BCAST_PROBE_REQ, bit 2 (0x0004) = CCK, bit 3 (0x0008) = OFDM,
    //   bit 5 (0x0020) = FILTER_PROBE_REQ, bit 10 (0x0400) = TPC_IE, bit 11 (0x0800) = DS_IE,
    //   bits 23:21 (0x00800000 = 4<<21) = adaptive_dwell_config STATIC (seq 2224: 0x00800c2e)
    const bool sendBcast = (numSsids == 0u) || wildcard;
    uint32_t ctrlFlags = passive ? 0x00000001u : (sendBcast ? 0x00000c2eu : 0x00000c2cu);
    if (connActive) ctrlFlags |= 0x00800000u;
    wrLe32(out + 0x3cu, ctrlFlags);
    wrLe32(out + 0x44u, numFreqs);
    wrLe32(out + 0x48u, 1u);      // num_bssid (broadcast)
    wrLe32(out + 0x4cu, numSsids);
    wrLe32(out + 0x54u, passive ? 0u : 2u); // n_probes
    wrLe32(out + 0x90u, dwell2g);                                    // dwell_time_active_2g (send_scan_start_cmd_tlv @ 0xec6e0)
    wrLe32(out + 0xa0u, passive ? 200u : 110u);                      // dwell_time_passive_2g (send_scan_start_cmd_tlv @ 0xec6f0)

    uint32_t pos = 0xacu;
    // TLV1: chan_list
    wrLe32(out + pos, makeTlvHdr(kTlvArrayUint32, static_cast<uint16_t>(numFreqs * 4u))); pos += 4u;
    for (uint32_t i = 0; i < numFreqs; ++i) { wrLe32(out + pos, freqs[i]); pos += 4u; }
    // TLV2: ssid_list (36B/entry per send_scan_start_cmd_tlv @ 0xec54c)
    wrLe32(out + pos, makeTlvHdr(kTlvArrayFixedStruc, static_cast<uint16_t>(numSsids * 36u))); pos += 4u;
    for (uint32_t i = 0; i < numSsids; ++i) {
        const uint32_t idx = validIdx[i];
        const uint8_t slen = ssidLens[idx];
        wrLe32(out + pos, slen);
        memcpy(out + pos + 4u, ssids[idx], slen);
        pos += 36u;
    }
    // TLV3: bssid_list (broadcast)
    wrLe32(out + pos, makeTlvHdr(kTlvArrayFixedStruc, 8u)); pos += 4u;
    wrLe32(out + pos, 0xffffffffu); pos += 4u;
    wrLe32(out + pos, 0x0000ffffu); pos += 4u;
    // TLV4..8: empty ie_data, scan_ctrl_flags_ext, phymode, bssid_hint, mld_list
    wrLe32(out + pos, makeTlvHdr(kTlvArrayByte, 0u)); pos += 4u;
    wrLe32(out + pos, makeTlvHdr(kTlvArrayStruc, 0u)); pos += 4u;
    wrLe32(out + pos, makeTlvHdr(kTlvArrayByte, 0u)); pos += 4u;
    wrLe32(out + pos, makeTlvHdr(kTlvArrayFixedStruc, 0u)); pos += 4u;
    wrLe32(out + pos, makeTlvHdr(kTlvArrayFixedStruc, 0u)); pos += 4u;
    return pos;
}

inline uint32_t buildWmiStartScanCmd(uint8_t *out, uint32_t cap,
                                     uint32_t scanId, uint32_t vdevId,
                                     const uint32_t *freqs, uint32_t numFreqs,
                                     const uint8_t *targetSsid = nullptr, uint8_t targetSsidLen = 0u,
                                     bool passive = false, bool connected = false) {
    uint8_t oneSsid[1][32] = {};
    uint8_t oneLen[1] = {};
    uint32_t n = 0u;
    if (targetSsid && targetSsidLen > 0u && targetSsidLen <= 32u) {
        memcpy(oneSsid[0], targetSsid, targetSsidLen);
        oneLen[0] = targetSsidLen;
        n = 1u;
    }
    return buildWmiStartScanCmdMulti(out, cap, scanId, vdevId, freqs, numFreqs,
                                     n ? oneSsid : nullptr, n ? oneLen : nullptr, n,
                                     n == 0u, passive, connected);
}

// ---- 6. WMI_PEER_CREATE_CMDID (0x6001, send_peer_create_cmd_tlv @ 0x0e9d08, 0x2c B) ----
inline uint32_t buildWmiPeerCreateCmd(uint8_t out[0x2c], uint32_t vdevId, const uint8_t bssid[6], uint32_t peerType = 0u) {
    memset(out, 0, 0x2cu);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPeerCreateFixed, 0x1cu));
    wrLe32(out + 0x04u, vdevId);
    wrWmiMac(out + 0x08u, bssid);
    wrLe32(out + 0x10u, peerType);
    // TLV1: mandatory MLO params (peer_create_add_mlo_params @ 0x56429c)
    wrLe32(out + 0x20u, makeTlvHdr(kTlvArrayStruc, 0x08u));
    wrLe32(out + 0x24u, makeTlvHdr(kTlvMloPeerCreateParams, 0x04u));
    wrLe32(out + 0x28u, 0u);
    return 0x2cu;
}

// ---- 7. WMI_VDEV_START_REQUEST_CMDID (0x5003, send_vdev_start_cmd_tlv @ 0x0e8f1c, 0xc0 B) ----
inline uint32_t buildWmiVdevStartCmd(uint8_t out[0xc0], uint32_t vdevId,
                                     uint32_t mhz, uint32_t phyMode,
                                     const uint8_t *ssid, uint8_t ssidLen,
                                     uint32_t beaconInt = 100u, uint32_t dtimPeriod = 0u,
                                     uint32_t cfreq1 = 0u, uint32_t cfreq2 = 0u,
                                     uint32_t heOps = 0u, bool pmf = false) {
    memset(out, 0, 0xc0u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevStartFixed, 0x88u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x0cu, beaconInt ? beaconInt : 100u);
    wrLe32(out + 0x10u, dtimPeriod); // 0 for STA per stock trace -02 seq 736
    wrLe32(out + 0x14u, 0x00000008u | (pmf ? 0x00000002u : 0u)); // LDPC_RX_ENABLED | PMF_ENABLED
    if (ssid && ssidLen > 0u && ssidLen <= 32u) {
        wrLe32(out + 0x18u, ssidLen);
        memcpy(out + 0x1cu, ssid, ssidLen);
    }
    // Verified from send_vdev_start_cmd_tlv @ 0xe9104..0xe9110, 0xe9244 & FW 0xc03ed4c8..0xc03ed590:
    //   +0x4c/+0x50 = preferred_tx/rx_streams, +0x54 = he_ops
    //   +0x5c = 4 (stock trace seq 736), +0x64/+0x68 = 0 (mbssid_flags / mbssid_tx_vdev_id)
    //   +0x70 = 0xffffffff (~0 = puncture bitmap, all 20MHz subchannels active)
    wrLe32(out + 0x4cu, 2u);
    wrLe32(out + 0x50u, 2u);
    if (heOps) wrLe32(out + 0x54u, heOps);
    wrLe32(out + 0x5cu, 4u);
    wrLe32(out + 0x70u, 0xffffffffu);
    // WPSS FW phyrf_caldb_v3.c:6365 (0xc033d89c) asserts if a 5G/6G phymode (bit set in 0x7f1fc751)
    // is paired with freq <= 4000 MHz; normalize 2.4 GHz modes defensively here as well as in callers.
    if (mhz > 0u && mhz < 4000u) {
        if (phyMode == kWmiPhyMode11axHe20) phyMode = kWmiPhyMode11axHe20_2g;
        else if (phyMode == kWmiPhyMode11axHe40) phyMode = kWmiPhyMode11axHe40_2g;
        else if (phyMode == 4u) phyMode = 5u;
    }
    uint32_t chanFlags = 0u;
    if (phyMode >= 4u) chanFlags |= (1u << 11);                     // ALLOW_HT
    if (phyMode >= 8u && mhz >= 4900u) chanFlags |= (1u << 12);     // ALLOW_VHT (5 GHz only)
    if (phyMode >= 16u) chanFlags |= (1u << 17);                    // ALLOW_HE
    // TLV1 @ +0x8c: wmi_channel (28B, reg_info_2[31:16]=0 per send_vdev_start_cmd_tlv @ 0xe8fa4)
    encodeWmiChannel(out + 0x8cu, mhz, cfreq1 ? cfreq1 : mhz, phyMode, chanFlags, 20u, false, cfreq2);
    // TLV2 @ +0xa8: empty NoA array
    wrLe32(out + 0xa8u, makeTlvHdr(kTlvArrayStruc, 0u));
    // TLV3 @ +0xac: mandatory MLO params (vdev_start_add_mlo_params @ 0x563f1c)
    wrLe32(out + 0xacu, makeTlvHdr(kTlvArrayStruc, 0x0cu));
    wrLe32(out + 0xb0u, makeTlvHdr(kTlvMloVdevStartParams, 0x08u));
    wrLe32(out + 0xb4u, 0u);
    wrLe32(out + 0xb8u, 0x0000000fu);
    // TLV4 @ +0xbc: empty MLO partner links
    wrLe32(out + 0xbcu, makeTlvHdr(kTlvArrayStruc, 0u));
    return 0xc0u;
}

// ---- 7b. WMI_VDEV_RESTART_REQUEST_CMDID (0x5004, send_vdev_start_cmd_tlv is_restart=1 @ 0x0e8f4c, 0xac B) ----
// Verified from .ko 0xe8f4c / 0xe9160: RESTART is 172 B (0xac) and OMITS trailing MLO TLVs!
inline uint32_t buildWmiVdevRestartCmd(uint8_t out[0xac], uint32_t vdevId,
                                       uint32_t mhz, uint32_t phyMode,
                                       const uint8_t *ssid = nullptr, uint8_t ssidLen = 0u,
                                       uint32_t beaconInt = 100u, uint32_t dtimPeriod = 0u,
                                       uint32_t cfreq1 = 0u) {
    memset(out, 0, 0xacu);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevStartFixed, 0x88u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x0cu, beaconInt ? beaconInt : 100u);
    wrLe32(out + 0x10u, dtimPeriod);
    wrLe32(out + 0x14u, 0x00000008u); // LDPC_RX_ENABLED
    if (ssid && ssidLen > 0u && ssidLen <= 32u) {
        wrLe32(out + 0x18u, ssidLen);
        memcpy(out + 0x1cu, ssid, ssidLen);
    }
    wrLe32(out + 0x4cu, 2u);
    wrLe32(out + 0x50u, 2u);
    wrLe32(out + 0x5cu, 4u);
    wrLe32(out + 0x70u, 0xffffffffu);
    encodeWmiChannel(out + 0x8cu, mhz, cfreq1 ? cfreq1 : mhz, phyMode, 0u, 20u, false);
    wrLe32(out + 0xa8u, makeTlvHdr(kTlvArrayStruc, 0u)); // empty NoA array
    return 0xacu;
}

// ---- 7c. Passive single-channel RoC via WMI_START_SCAN (0x3001) & WMI_STOP_SCAN (0x3002) ----
inline uint32_t buildWmiStartRocScanCmd(uint8_t *out, uint32_t cap,
                                        uint32_t scanId, uint32_t vdevId,
                                        uint32_t freqMhz, uint32_t dwellMs) {
    if (dwellMs < 20u) dwellMs = 20u;
    if (dwellMs > 2000u) dwellMs = 2000u;
    uint32_t n = buildWmiStartScanCmd(out, cap, scanId, vdevId, &freqMhz, 1u, nullptr, 0u, true);
    if (!n) return 0u;
    // Set BOTH passive dwell fields (+0x1c and +0xa0 for 2G) and max_scan_time (+0x34)
    wrLe32(out + 0x18u, dwellMs);
    wrLe32(out + 0x1cu, dwellMs);
    wrLe32(out + 0x34u, dwellMs + 500u);
    wrLe32(out + 0x90u, dwellMs);
    wrLe32(out + 0xa0u, dwellMs);
    return n;
}

inline uint32_t buildWmiStopScanCmd(uint8_t out[0x18], uint32_t scanId, uint32_t vdevId, uint32_t requestorId = 1u) {
    memset(out, 0, 0x18u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvStopScanFixed, 0x14u));
    wrLe32(out + 0x04u, requestorId);
    wrLe32(out + 0x08u, scanId);
    wrLe32(out + 0x0cu, 1u); // WMI_SCAN_STOP_ONE
    wrLe32(out + 0x10u, vdevId);
    return 0x18u;
}

// ---- 8b. WMI_OFFCHAN_DATA_TX_SEND_CMDID (0x7009, send_offchan_data_tx_cmd_tlv @ 0xed7b0) ----
// Verified from .ko: TLV0 is 0x02830020 (32 B), TLV2 (0x02840008) omitted when tx_params_valid==0.
inline uint32_t buildWmiOffchanDataTxCmd(uint8_t *out, uint32_t cap,
                                         uint32_t vdevId, uint32_t descId, uint32_t chanFreqMhz,
                                         uint64_t frameIova, const uint8_t *frame, uint32_t frameLen) {
    const uint32_t inlineLen = frameLen < 64u ? frameLen : 64u;
    const uint32_t alignedLen = (inlineLen + 3u) & ~3u;
    const uint32_t total = 0x28u + alignedLen;
    if (cap < total) return 0u;
    memset(out, 0, total);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvOffchanDataTxFixed, 0x20u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, descId);
    wrLe32(out + 0x0cu, chanFreqMhz);
    wrLe32(out + 0x10u, static_cast<uint32_t>(frameIova));
    wrLe32(out + 0x14u, static_cast<uint32_t>((frameIova >> 32) & 0x1fu));
    wrLe32(out + 0x18u, frameLen);
    wrLe32(out + 0x1cu, inlineLen);
    wrLe32(out + 0x20u, 0u); // tx_params_valid = 0 (omit TLV2)
    wrLe32(out + 0x24u, makeTlvHdr(kTlvArrayByte, static_cast<uint16_t>(alignedLen)));
    if (inlineLen > 0u && frame) memcpy(out + 0x28u, frame, inlineLen);
    return total;
}

// ---- 8. WMI_MGMT_TX_SEND_CMDID (0x7008, send_mgmt_cmd_tlv @ 0x0ed538) ----
inline uint32_t buildWmiMgmtTxCmd(uint8_t *out, uint32_t cap,
                                  uint32_t vdevId, uint32_t descId, uint32_t chanFreqMhz,
                                  uint64_t frameIova, const uint8_t *frame, uint32_t frameLen) {
    const uint32_t inlineLen = frameLen < 64u ? frameLen : 64u;
    const uint32_t alignedLen = (inlineLen + 3u) & ~3u;
    const uint32_t total = 0x3cu + alignedLen;
    if (cap < total) return 0u;
    memset(out, 0, total);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvMgmtTxSendFixed, 0x28u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, descId);
    wrLe32(out + 0x0cu, chanFreqMhz);
    wrLe32(out + 0x10u, static_cast<uint32_t>(frameIova));
    wrLe32(out + 0x14u, static_cast<uint32_t>((frameIova >> 32) & 0x1fu));
    wrLe32(out + 0x18u, frameLen);
    wrLe32(out + 0x1cu, inlineLen);
    wrLe32(out + 0x20u, 0u); // tx_params_valid = 0
    // TLV1 @ +0x2c: inline buffer
    wrLe32(out + 0x2cu, makeTlvHdr(kTlvArrayByte, static_cast<uint16_t>(alignedLen)));
    if (inlineLen > 0u && frame) memcpy(out + 0x30u, frame, inlineLen);
    // TLV2 @ +0x30 + alignedLen: wmi_tx_send_params (12B)
    wrLe32(out + 0x30u + alignedLen, makeTlvHdr(kTlvTxSendParams, 0x08u));
    return total;
}

struct PeerHeCap {
    uint32_t macCap0;
    uint16_t macCap1;
    uint32_t phyCap[3];
};

// ---- 9. WMI_PEER_ASSOC_CMDID (0x6005, send_peer_assoc_cmd_tlv @ 0x0eb9b4) ----
inline uint32_t buildWmiPeerAssocCmd(uint8_t *out, uint32_t cap,
                                     uint32_t vdevId, const uint8_t bssid[6],
                                     uint16_t aid, uint16_t peerCaps,
                                     bool is5Ghz, bool wpa2, bool htSupported,
                                     bool vht80 = false, bool pmf = false,
                                     bool he = false, bool he160 = false,
                                     uint32_t peerHeOps = 0u,
                                     const PeerHeCap *peerHeCap = nullptr,
                                     uint32_t peerAkm = kWmiAuthWpa2Psk) {
    // Basic-rate MSB (0x80) matching stock trace -02 seq 954 (8c 12 98 24 b0 48 60 6c)
    static const uint8_t kLegacy5g[8]  = { 0x8c,0x12,0x98,0x24,0xb0,0x48,0x60,0x6c };
    static const uint8_t kLegacy2g[12] = { 0x82,0x84,0x8b,0x96,0x0c,0x12,0x18,0x24,0x30,0x48,0x60,0x6c };
    static const uint8_t kHtMcs[16]    = { 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15 };
    const bool useHe    = he && htSupported;
    const bool useHe160 = useHe && he160 && is5Ghz;
    const bool useVht80 = (vht80 || useHe160) && is5Ghz && htSupported;
    const uint8_t *leg = is5Ghz ? kLegacy5g : kLegacy2g;
    const uint32_t nLeg = is5Ghz ? 8u : 12u;
    const uint32_t nHt  = htSupported ? 16u : 0u;
    const uint32_t legAl = (nLeg + 3u) & ~3u;
    const uint32_t htAl  = (nHt + 3u) & ~3u;
    const uint32_t nHeRates = useHe ? (useHe160 ? 2u : 1u) : 0u;
    const uint32_t heRateBytes = nHeRates * 12u; // each WMI_TAG_HE_RATE_SET (0x0285) = 4B hdr + 8B payload
    const uint32_t total = 0x190u + legAl + htAl + heRateBytes;
    if (cap < total) return 0u;
    memset(out, 0, total);

    // TLV0 @ 0x000: 280B (0x118)
    wrLe32(out + 0x000u, makeTlvHdr(kTlvPeerAssocFixed, 0x114u));
    wrWmiMac(out + 0x004u, bssid);
    wrLe32(out + 0x00cu, vdevId);
    wrLe32(out + 0x010u, 1u); // peer_new_assoc = 1
    wrLe32(out + 0x014u, aid ? aid : 1u);
    uint32_t pflags = kPeerFlagQos |
                      (wpa2 ? (kPeerFlagNeedPtk4Way | kPeerFlagNeedGtk2Way) : kPeerFlagAuth);
    if (pmf) pflags |= kPeerFlagPmf;
    if (htSupported) pflags |= kPeerFlagHt | kPeerFlagLdpc;
    if (useVht80) {
        pflags |= kPeerFlag40Mhz | kPeerFlagDynMimops | kPeerFlagVht | kPeerFlagVhtExt | kPeerFlag80MhzVht;
    }
    if (useHe) {
        pflags |= kPeerFlagHe;
        if (useHe160) pflags |= kPeerFlag160Mhz;
    }
    wrLe32(out + 0x018u, pflags);
    wrLe32(out + 0x01cu, peerCaps ? peerCaps : 0x0431u);
    wrLe32(out + 0x020u, 10u); // listen_intval
    if (htSupported) {
        wrLe32(out + 0x024u, useVht80 ? 0x01efu : 0x01adu); // peer_ht_caps (seq 954: 0x01ef for VHT80)
        wrLe32(out + 0x028u, 65535u);                       // peer_max_mpdu
        wrLe32(out + 0x02cu, useVht80 ? 4u : 5u);           // mpdu_density (seq 954: 4)
        wrLe32(out + 0x030u, useVht80 ? 0x0fu : 0x0du);     // rate_caps (seq 954: 0x0f)
    }
    wrLe32(out + 0x034u, htSupported ? 2u : 1u);            // peer_nss
    wrLe32(out + 0x038u, useVht80 ? (useHe160 ? 0x31c001f4u : 0x31c001b0u) : 0u);
    uint32_t pmode = 0u;
    if (useHe) {
        if (is5Ghz) {
            pmode = useHe160 ? kWmiPhyMode11axHe160 : (useVht80 ? kWmiPhyMode11axHe80 : kWmiPhyMode11axHe20);
        } else {
            pmode = kWmiPhyMode11axHe20_2g;
        }
    } else if (useVht80) {
        pmode = kWmiPhyMode11acVht80;
    } else {
        pmode = htSupported ? (is5Ghz ? 4u : 5u) : (is5Ghz ? 0u : 1u);
    }
    wrLe32(out + 0x03cu, pmode);
    wrLe32(out + 0x048u, nLeg);
    wrLe32(out + 0x04cu, nHt);
    if (useHe) {
        // Exact wire offsets verified byte-for-byte from stock OPD2515 trace seq=861 (HE160+PMF, len=460):
        //   +0x7c peer_he_cap_info, +0x80 peer_he_ops, +0x84..+0x8c peer_he_cap_phyinfo[0..2],
        //   +0x90 peer_he_mcs_count, +0x94 peer_he_cap_info_ext
        const uint32_t chWidthMask = useHe160 ? 0x0cu : (is5Ghz ? 0x04u : 0x02u);
        const uint32_t heMac0 = peerHeCap ? peerHeCap->macCap0 : 0x1a080001u;
        const uint32_t heMac1 = peerHeCap ? static_cast<uint32_t>(peerHeCap->macCap1) : 0x00001044u;
        const uint32_t hePhy0 = peerHeCap
            ? ((peerHeCap->phyCap[0] & ~0xffu) | (peerHeCap->phyCap[0] & chWidthMask))
            : (0x92022000u | chWidthMask);
        // Clear B55 (bit 23 = PPE_THRESHOLD_PRESENT) because peer_ppet is left zero.
        const uint32_t hePhy1 = (peerHeCap ? peerHeCap->phyCap[1] : 0x102f126eu) & ~0x00800000u;
        const uint32_t hePhy2 = (peerHeCap ? peerHeCap->phyCap[2] : 0x00000c00u) & 0x00ffffffu;
        wrLe32(out + 0x07cu, heMac0);
        wrLe32(out + 0x080u, peerHeOps ? peerHeOps : 0x80003ff4u); // real AP BSS Color, or disabled
        wrLe32(out + 0x084u, hePhy0);
        wrLe32(out + 0x088u, hePhy1);
        wrLe32(out + 0x08cu, hePhy2);
        wrLe32(out + 0x090u, nHeRates);    // peer_he_mcs_count (1 for <=80M, 2 for <=80M + 160M)
        wrLe32(out + 0x094u, heMac1);
    }
    // Verified from send_peer_assoc_cmd_tlv @ 0xebd38, 0xec128 & cm_crypto_authmode_to_wmi_authmode @ 0x190df4:
    //   +0xac = peer_akm (0x0b=WPA2-PSK, 0x0e=WPA2-PSK-SHA256, 0x0f=WPA3-SAE)
    //   +0xb4 = 0xffffffff (puncture bitmap, all 20MHz subchannels active)
    wrLe32(out + 0x0acu, peerAkm);
    wrLe32(out + 0x0b4u, 0xffffffffu);
    wrLe32(out + 0x0fcu, htSupported ? 2u : 1u); // max_tx_nss
    if (!is5Ghz) wrLe32(out + 0x104u, 0x0cu);    // cck_tx | cck_rx

    uint32_t pos = 0x118u;
    // Trailing TLV1: legacy rates
    wrLe32(out + pos, makeTlvHdr(kTlvArrayByte, static_cast<uint16_t>(legAl))); pos += 4u;
    memcpy(out + pos, leg, nLeg); pos += legAl;
    // Trailing TLV2: HT MCS
    wrLe32(out + pos, makeTlvHdr(kTlvArrayByte, static_cast<uint16_t>(htAl))); pos += 4u;
    if (nHt) memcpy(out + pos, kHtMcs, nHt); pos += htAl;
    // Trailing TLV3: wmi_vht_rate_set (ALWAYS 24B; stock trace seq 954: 0x030c/0xfffa/0x030c/0xfffa/0)
    wrLe32(out + pos + 0x00u, makeTlvHdr(kTlvVhtRateSet, 0x14u));
    if (useVht80) {
        wrLe32(out + pos + 0x04u, 0x030cu); // rx_max_rate = 780 Mbps (2x2 VHT80)
        wrLe32(out + pos + 0x08u, 0xfffau); // rx_mcs_set  = 2x2 MCS 0..9
        wrLe32(out + pos + 0x0cu, 0x030cu); // tx_max_rate = 780 Mbps (2x2 VHT80)
        wrLe32(out + pos + 0x10u, 0xfffau); // tx_mcs_set  = 2x2 MCS 0..9
        wrLe32(out + pos + 0x14u, 0x0000u); // tx_max_mcs_nss
    }
    pos += 24u;
    // Trailing TLV4: HE MCS array (0 or nHeRates x WMI_TAG_HE_RATE_SET 0x0285, 12B/entry)
    wrLe32(out + pos, makeTlvHdr(kTlvArrayStruc, static_cast<uint16_t>(heRateBytes))); pos += 4u;
    for (uint32_t i = 0u; i < nHeRates; ++i) {
        wrLe32(out + pos + 0x00u, makeTlvHdr(kTlvHeRateSet, 0x08u));
        wrLe32(out + pos + 0x04u, 0xfffau); // rx_mcs_map (2x2 HE MCS 0..11)
        wrLe32(out + pos + 0x08u, 0xfffau); // tx_mcs_map (2x2 HE MCS 0..11)
        pos += 12u;
    }
    // Trailing TLV5: mandatory MLO peer assoc params (72B = 4 + 4 + 64)
    wrLe32(out + pos + 0x00u, makeTlvHdr(kTlvArrayStruc, 0x44u));
    wrLe32(out + pos + 0x04u, makeTlvHdr(kTlvMloPeerAssocParams, 0x40u));
    pos += 72u;
    // Trailing TLV6..8: empty EHT MCS, MLO partner links, T2LM
    wrLe32(out + pos, makeTlvHdr(kTlvArrayStruc, 0u)); pos += 4u;
    wrLe32(out + pos, makeTlvHdr(kTlvArrayStruc, 0u)); pos += 4u;
    wrLe32(out + pos, makeTlvHdr(kTlvArrayStruc, 0u)); pos += 4u;
    return pos;
}

// ---- 9b. WMI_PEER_MULTI_RX_REORDER_QUEUE_SETUP_CMDID (0x6026, 0xf7408) ----
struct PeerReoQueueParam {
    uint32_t tid;
    uint64_t qdescIova;
    uint16_t queueNo;
    uint16_t baWinSize;
    uint8_t  baWinValid;
};

inline uint32_t buildWmiPeerMultiReoSetupCmd(uint8_t *out, uint32_t cap,
                                             uint32_t vdevId, const uint8_t bssid[6],
                                             const PeerReoQueueParam *entries, uint32_t numEntries) {
    const uint32_t arrBytes = numEntries * 0x1cu;
    const uint32_t total = 0x14u + arrBytes;
    if (cap < total || numEntries == 0u) return 0u;
    memset(out, 0, total);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPeerMultiReoFixed, 0x0cu)); // 0x04c5000c
    wrLe32(out + 0x04u, vdevId);
    wrWmiMac(out + 0x08u, bssid);
    wrLe32(out + 0x10u, makeTlvHdr(kTlvArrayStruc, static_cast<uint16_t>(arrBytes)));
    uint32_t pos = 0x14u;
    for (uint32_t i = 0; i < numEntries; ++i) {
        wrLe32(out + pos + 0x00u, makeTlvHdr(kTlvPeerMultiReoEntry, 0x18u)); // 0x04c60018
        wrLe32(out + pos + 0x04u, entries[i].tid);
        wrLe32(out + pos + 0x08u, static_cast<uint32_t>(entries[i].qdescIova));
        wrLe32(out + pos + 0x0cu, static_cast<uint32_t>(entries[i].qdescIova >> 32));
        wrLe32(out + pos + 0x10u, entries[i].queueNo);
        wrLe32(out + pos + 0x14u, entries[i].baWinValid);
        wrLe32(out + pos + 0x18u, entries[i].baWinSize);
        pos += 0x1cu;
    }
    return total;
}

// ---- 9c. WMI_PEER_REORDER_QUEUE_SETUP_CMDID (0x6013, TLV 0x0225, 40 B) ----
inline uint32_t buildWmiPeerReoSetupSingleCmd(uint8_t out[40], uint32_t vdevId, const uint8_t bssid[6],
                                              uint32_t tid, uint64_t qdescIova, uint16_t queueNo,
                                              uint16_t baWinSize, uint8_t baWinValid = 1u) {
    memset(out, 0, 40u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPeerReoSetupSingle, 0x24u));
    wrLe32(out + 0x04u, vdevId);
    wrWmiMac(out + 0x08u, bssid);
    wrLe32(out + 0x10u, tid);
    wrLe32(out + 0x14u, static_cast<uint32_t>(qdescIova));
    wrLe32(out + 0x18u, static_cast<uint32_t>(qdescIova >> 32));
    wrLe32(out + 0x1cu, queueNo);
    wrLe32(out + 0x20u, baWinValid);
    wrLe32(out + 0x24u, baWinSize);
    return 40u;
}

// ---- 10. WMI_VDEV_UP_CMDID (0x5005, 0x28 B) ----

inline uint32_t buildWmiVdevUpCmd(uint8_t out[0x28], uint32_t vdevId, uint16_t aid, const uint8_t bssid[6]) {
    memset(out, 0, 0x28u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevUpFixed, 0x24u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, aid ? aid : 1u);
    wrWmiMac(out + 0x0cu, bssid);
    return 0x28u;
}

// ---- 11. WMI_VDEV_INSTALL_KEY_CMDID (0x5009, send_setup_install_key_cmd_tlv @ 0x0ee930) ----
inline uint32_t buildWmiVdevInstallKeyCmd(uint8_t *out, uint32_t cap,
                                          uint32_t vdevId, const uint8_t bssid[6],
                                          uint32_t keyIdx, uint32_t keyFlags,
                                          uint32_t keyCipher, const uint8_t *keyData,
                                          uint32_t keyLen, const uint8_t rsc[8] = nullptr) {
    const uint32_t keyAl = (keyLen + 3u) & ~3u;
    const uint32_t total = 0x6cu + keyAl;
    if (cap < total) return 0u;
    memset(out, 0, total);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevInstallKeyFixed, 0x64u));
    wrLe32(out + 0x04u, vdevId);
    wrWmiMac(out + 0x08u, bssid);
    wrLe32(out + 0x10u, keyIdx);
    wrLe32(out + 0x14u, keyFlags);
    wrLe32(out + 0x18u, keyCipher);
    if (rsc) memcpy(out + 0x1cu, rsc, 8u);
    wrLe32(out + 0x54u, keyLen);
    if (keyCipher == kWmiCipherTkip && keyLen >= 32u) {
        // Verified against target_if_crypto_set_key @ 0x408cc & send_setup_install_key_cmd_tlv @ 0xee9d8
        wrLe32(out + 0x58u, 8u); // key_txmic_len
        wrLe32(out + 0x5cu, 8u); // key_rxmic_len
    }
    wrLe32(out + 0x68u, makeTlvHdr(kTlvArrayByte, static_cast<uint16_t>(keyAl)));
    if (keyLen > 0u && keyData) memcpy(out + 0x6cu, keyData, keyLen);
    return total;
}

// ---- 12. WMI_PEER_SET_PARAM_CMDID (0x6004, 0x18 B) ----
inline uint32_t buildWmiPeerSetParamCmd(uint8_t out[0x18], uint32_t vdevId, const uint8_t bssid[6],
                                        uint32_t paramId, uint32_t val) {
    memset(out, 0, 0x18u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPeerSetParamFixed, 0x14u));
    wrLe32(out + 0x04u, vdevId);
    wrWmiMac(out + 0x08u, bssid);
    wrLe32(out + 0x10u, paramId);
    wrLe32(out + 0x14u, val);
    return 0x18u;
}

// ---- 13. Disconnect commands: VDEV_DOWN (0x5007), PEER_DELETE (0x6002), VDEV_STOP (0x5006) ----
inline uint32_t buildWmiVdevDownCmd(uint8_t out[8], uint32_t vdevId) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevDownFixed, 0x04u));
    wrLe32(out + 0x04u, vdevId);
    return 8u;
}
inline uint32_t buildWmiPeerDeleteCmd(uint8_t out[0x14], uint32_t vdevId, const uint8_t bssid[6]) {
    memset(out, 0, 0x14u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPeerDeleteFixed, 0x0cu));
    wrLe32(out + 0x04u, vdevId);
    wrWmiMac(out + 0x08u, bssid);
    wrLe32(out + 0x10u, makeTlvHdr(kTlvArrayStruc, 0u));
    return 0x14u;
}
inline uint32_t buildWmiVdevStopCmd(uint8_t out[0x0c], uint32_t vdevId) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevStopFixed, 0x04u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, makeTlvHdr(kTlvArrayStruc, 0u));
    return 0x0cu;
}

// ---- 14. WMI_PDEV_SET_REGDOMAIN_CMDID (0x4001, send_regdomain_info_to_fw_cmd_tlv @ 0x0f0d9c, 224 B) ----
inline uint32_t buildWmiPdevSetRegdomainCmd(uint8_t out[0xe0], uint32_t pdevId,
                                            uint32_t regDomain, uint16_t regDmn2g, uint16_t regDmn5g,
                                            uint8_t ctl2g, uint8_t ctl5g) {
    memset(out, 0, 0xe0u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPdevSetRegdomainFixed, 0xdcu)); // 0x005100dc
    wrLe32(out + 0x04u, pdevId);
    wrLe32(out + 0x08u, regDomain);
    wrLe32(out + 0x0cu, regDmn2g);
    wrLe32(out + 0x10u, regDmn5g);
    wrLe32(out + 0x14u, ctl2g);
    wrLe32(out + 0x18u, ctl5g);
    return 0xe0u;
}

// ---- 15. WMI_PDEV_SET_PARAM_CMDID (0x4003, send_pdev_param_cmd_tlv @ 0x0ea498, 16 B) ----
inline uint32_t buildWmiPdevSetParamCmd(uint8_t out[0x10], uint32_t pdevId,
                                        uint32_t paramId, uint32_t paramVal) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPdevSetParamFixed, 0x0cu)); // 0x0052000c
    wrLe32(out + 0x04u, pdevId);
    wrLe32(out + 0x08u, paramId);
    wrLe32(out + 0x0cu, paramVal);
    return 0x10u;
}

// ---- 16. WMI_PDEV_SET_HW_MODE_CMDID (0x401e, send_pdev_set_hw_mode_cmd_tlv @ 0x0ea6f4, 16 B) ----
inline uint32_t buildWmiPdevSetHwModeCmd(uint8_t out[0x10], uint32_t pdevId, uint32_t hwModeIdx) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPdevSetHwModeFixed, 0x0cu)); // 0x0203000c
    wrLe32(out + 0x04u, pdevId);
    wrLe32(out + 0x08u, hwModeIdx);
    wrLe32(out + 0x0cu, 0u);
    return 0x10u;
}

// ---- 17. WMI_SET_CURRENT_COUNTRY_CMDID (0x3a001, send_set_country_cmd_tlv @ 0x0fb314, 12 B) ----
inline uint32_t buildWmiSetCurrentCountryCmd(uint8_t out[0x0c], uint32_t pdevId, const char alpha2[2]) {
    memset(out, 0, 0x0cu);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvSetCurrentCountryFixed, 0x08u)); // 0x025f0008
    wrLe32(out + 0x04u, pdevId);
    out[0x08u] = static_cast<uint8_t>(alpha2[0]);
    out[0x09u] = static_cast<uint8_t>(alpha2[1]);
    out[0x0au] = 0u;
    return 0x0cu;
}

// ---- 18. WMI_SET_INIT_COUNTRY_CMDID (0x3a004, send_user_country_code_cmd_tlv @ 0x0fb5a0, 16 B) ----
inline uint32_t buildWmiSetInitCountryCmd(uint8_t out[0x10], uint32_t pdevId, const char alpha2[2]) {
    memset(out, 0, 0x10u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvSetInitCountryFixed, 0x0cu)); // 0x0287000c
    wrLe32(out + 0x04u, pdevId);
    wrLe32(out + 0x08u, 0u); // ALPHA_IS_SET (0)
    wrLe32(out + 0x0cu, static_cast<uint32_t>(static_cast<uint8_t>(alpha2[0])) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(alpha2[1])) << 8));
    return 0x10u;
}

// ---- 19. WMI_PDEV_SET_ANTENNA_MODE_CMDID (0x4020, wma_send_pdev_set_antenna_mode @ 0x388600, 12 B) ----
inline uint32_t buildWmiPdevSetAntennaModeCmd(uint8_t out[0x0c], uint32_t pdevId,
                                              uint16_t txAntMode, uint16_t rxAntMode) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPdevSetAntennaModeFixed, 0x08u)); // 0x02050008
    wrLe32(out + 0x04u, pdevId);
    wrLe32(out + 0x08u, (static_cast<uint32_t>(txAntMode) << 16) | static_cast<uint32_t>(rxAntMode));
    return 0x0cu;
}

// ---- 20. WMI_WOW_HOSTWAKEUP_FROM_SLEEP_CMDID (0x13005, send_host_wakeup_ind_to_fw_cmd_tlv @ 0x48ba74, 8 B) ----
inline uint32_t buildWmiWowHostWakeupCmd(uint8_t out[0x08], bool enableStats = false) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvWowHostWakeupFixed, 0x04u)); // 0x00780004
    wrLe32(out + 0x04u, enableStats ? 1u : 0u);
    return 0x08u;
}

// ---- 21. WMI_PDEV_SET_BASE_MACADDR_CMDID (0x400d, send_set_base_macaddr_indicate_cmd_tlv @ 0x5dd448, 16 B) ----
inline uint32_t buildWmiPdevSetBaseMacaddrCmd(uint8_t out[0x10], uint32_t pdevId, const uint8_t mac[6]) {
    memset(out, 0, 0x10u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPdevSetBaseMacaddrFixed, 0x0cu)); // 0x00ac000c
    wrLe32(out + 0x04u, pdevId);
    wrWmiMac(out + 0x08u, mac);
    return 0x10u;
}

// ---- 22. WMI_COEX_CONFIG_CMDID (0x29003, send_coex_config_cmd_tlv @ 0x0f542c, 36 B) ----
inline uint32_t buildWmiCoexConfigCmd(uint8_t out[0x24], uint32_t vdevId, uint32_t cfgType,
                                      uint32_t a1 = 0u, uint32_t a2 = 0u, uint32_t a3 = 0u,
                                      uint32_t a4 = 0u, uint32_t a5 = 0u, uint32_t a6 = 0u) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvCoexConfigFixed, 0x20u)); // 0x020a0020
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, cfgType);
    wrLe32(out + 0x0cu, a1);
    wrLe32(out + 0x10u, a2);
    wrLe32(out + 0x14u, a3);
    wrLe32(out + 0x18u, a4);
    wrLe32(out + 0x1cu, a5);
    wrLe32(out + 0x20u, a6);
    return 0x24u;
}

// ---- 23. WMI_PDEV_GET_TEMPERATURE_CMDID (0x4010, send_get_temperature_cmd_tlv @ 0x0edc5c, 12 B) ----
inline uint32_t buildWmiPdevGetTempCmd(uint8_t out[0x0c], uint32_t pdevId = 0u) {
    memset(out, 0, 0x0cu);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvPdevGetTempFixed, 0x08u)); // 0x01560008
    wrLe32(out + 0x04u, pdevId);
    return 0x0cu;
}

// ---- 24. WMI_REQUEST_STATS_CMDID (0x16001, send_stats_request_cmd_tlv @ 0x438c54, 24 B) ----
// statsId bitmask: 0x04=PDEV, 0x08=VDEV, 0x0c=PDEV|VDEV
inline uint32_t buildWmiRequestStatsCmd(uint8_t out[0x18], uint32_t statsId,
                                        uint32_t vdevId = 0u, uint32_t pdevId = 0u) {
    memset(out, 0, 0x18u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvRequestStatsFixed, 0x14u)); // 0x008f0014
    wrLe32(out + 0x04u, statsId);
    wrLe32(out + 0x08u, vdevId);
    wrLe32(out + 0x14u, pdevId);
    return 0x18u;
}

// ---- 25. WMI_VDEV_TSF_TSTAMP_ACTION_CMDID (0x5012, send_vdev_tsf_tstamp_action_cmd_tlv @ 0xfedc4, 20 B) ----
// action=4 (TSF_TSTAMP_QTIMER_CAPTURE_REQ): atomically latches 64-bit HW TSF + QTimer + global_tsf.
// Note: FW 0xc03ffe54 requires vdev_ifUp==1 for non-zero HW TSF.
inline uint32_t buildWmiVdevTsfTstampActionCmd(uint8_t out[0x14], uint32_t vdevId, uint32_t action = 4u) {
    memset(out, 0, 0x14u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvVdevTsfTstampActionFixed, 0x10u)); // 0x018a0010
    wrLe32(out + 0x04u, vdevId & 0xffu);
    wrLe32(out + 0x08u, action);
    return 0x14u;
}

// WMI_VDEV_TSF_REPORT_EVENTID (0x5005, FW 0xc03ee874 & .ko extract_vdev_tsf_report_event_tlv @ 0xfeea0, 60 B)
struct WmiVdevTsfReport {
    uint32_t vdevId;
    uint64_t tsfUs;
    uint64_t qtimer;
    uint32_t tsfId;
    uint32_t tsfIdValid;
    uint32_t macId;
    uint32_t isAutoReport;
    uint32_t globalTsfLow;
    uint32_t hwValid;
    bool     valid;
};

inline WmiVdevTsfReport parseWmiVdevTsfReport(const uint8_t *tlvs, uint32_t tlvLen) {
    WmiVdevTsfReport r = {};
    if (!tlvs || tlvLen < 0x18u) return r;
    uint32_t hdr = rdLe32(tlvs);
    uint16_t tag = static_cast<uint16_t>(hdr >> 16);
    uint16_t len = static_cast<uint16_t>(hdr & 0xffffu);
    if (tag != kTlvVdevTsfReportFixed || len < 0x14u || (4u + len) > tlvLen) return r;
    r.vdevId = rdLe32(tlvs + 0x04u);
    r.tsfUs  = static_cast<uint64_t>(rdLe32(tlvs + 0x08u)) |
               (static_cast<uint64_t>(rdLe32(tlvs + 0x0cu)) << 32);
    r.qtimer = static_cast<uint64_t>(rdLe32(tlvs + 0x10u)) |
               (static_cast<uint64_t>(rdLe32(tlvs + 0x14u)) << 32);
    if (len >= 0x18u) r.tsfId        = rdLe32(tlvs + 0x18u);
    if (len >= 0x1cu) r.tsfIdValid   = rdLe32(tlvs + 0x1cu);
    if (len >= 0x20u) r.macId        = rdLe32(tlvs + 0x20u);
    if (len >= 0x24u) r.isAutoReport = rdLe32(tlvs + 0x24u);
    if (len >= 0x30u) r.globalTsfLow = rdLe32(tlvs + 0x30u);
    if (len >= 0x38u) r.hwValid      = rdLe32(tlvs + 0x38u);
    r.valid = true;
    return r;
}

// ---- WMI Event Decoders (X-Ray Diagnostics, verified from qca_cld3_wcn7750.ko) ----

// WMI_REG_CHAN_LIST_CC_EVENTID (0x3a001, extract_reg_chan_list_update_event_tlv @ 0x0f9054)
struct RegChanListCcSummary {
    uint32_t statusCode;
    uint32_t phyId;
    char     alpha2[3];
    uint32_t dfsRegion;
    uint32_t domainCode;
    uint32_t num2gRules;
    uint32_t num5gRules;
    uint32_t num6gAp[3];     // 0x3a003 TLV0+0x100..+0x108 (LPI/SP/VLP AP rules)
    uint32_t num6gClient[3]; // 0x3a003 TLV0+0x10c..+0x114
    bool     isExt;
    bool     valid;
};

inline RegChanListCcSummary parseRegChanListCcEvent(const uint8_t *tlvs, uint32_t tlvLen, bool isExt = false) {
    RegChanListCcSummary s = {};
    if (!tlvs || tlvLen < 0x3cu) return s;
    uint16_t len0 = static_cast<uint16_t>(rdLe32(tlvs) & 0xffffu);
    if (len0 < 0x38u || (4u + len0) > tlvLen) return s;
    s.statusCode = rdLe32(tlvs + 0x04u);
    s.phyId      = rdLe32(tlvs + 0x08u);
    s.alpha2[0]  = static_cast<char>(tlvs[0x0cu]);
    s.alpha2[1]  = static_cast<char>(tlvs[0x0du]);
    s.alpha2[2]  = '\0';
    s.dfsRegion  = rdLe32(tlvs + 0x1cu);
    s.domainCode = rdLe32(tlvs + 0x20u);
    s.num2gRules = rdLe32(tlvs + 0x34u);
    s.num5gRules = rdLe32(tlvs + 0x38u);
    s.isExt      = isExt;
    if (isExt && len0 >= 0x114u && (4u + len0) >= 0x118u) {
        s.num6gAp[0]     = rdLe32(tlvs + 0x100u);
        s.num6gAp[1]     = rdLe32(tlvs + 0x104u);
        s.num6gAp[2]     = rdLe32(tlvs + 0x108u);
        s.num6gClient[0] = rdLe32(tlvs + 0x10cu);
        s.num6gClient[1] = rdLe32(tlvs + 0x110u);
        s.num6gClient[2] = rdLe32(tlvs + 0x114u);
    }
    s.valid      = true;
    return s;
}

// WMI_DIAG_DATA_CONTAINER_EVENTID (0x1d011, fw_diag_data_event_handler @ 0x45ddc4)
// Payload: TLV 0x0011xxxx (ARRAY_BYTE), containing packed entries:
//   hdr[0]: type = w0 & 0xff, payloadLen = w0 >> 16
//   hdr[1..2]: 8B metadata/timestamp (total header = 12B, entry = 12 + payloadLen)
struct WmiDiagEntry {
    uint8_t        type;
    uint16_t       payloadLen;
    uint32_t       meta0;
    uint32_t       meta1;
    const uint8_t *payload;
};

inline bool parseWmiDiagContainerNext(const uint8_t *tlvs, uint32_t tlvLen,
                                      uint32_t &cursor, WmiDiagEntry *out) {
    if (!tlvs || !out || tlvLen < 4u) return false;
    uint32_t hdr = rdLe32(tlvs);
    uint16_t tag = static_cast<uint16_t>(hdr >> 16);
    uint16_t arrLen = static_cast<uint16_t>(hdr & 0xffffu);
    if (tag != kTlvArrayByte || 4u + arrLen > tlvLen) return false;
    const uint8_t *base = tlvs + 4u;
    if (cursor + 12u > arrLen) return false;
    uint32_t w0 = rdLe32(base + cursor);
    uint16_t plen = static_cast<uint16_t>(w0 >> 16);
    if (cursor + 12u + plen > arrLen) return false;
    out->type       = static_cast<uint8_t>(w0 & 0xffu);
    out->payloadLen = plen;
    out->meta0      = rdLe32(base + cursor + 4u);
    out->meta1      = rdLe32(base + cursor + 8u);
    out->payload    = base + cursor + 12u;
    cursor += 12u + plen;
    return true;
}

// ---- WMI_VDEV_SET_WMM_PARAMS_CMD (0x500d, 124 B, stock_trace.jsonl seq 971) ----
// Outer TLV 0x00c7 len=120: vdev_id + 4x wmi_wmm_vparams (TLV 0x00c7 len=24) for BE/BK/VI/VO.
inline uint32_t buildWmiVdevSetWmmParamsCmd(uint8_t out[124], uint32_t vdevId) {
    static constexpr uint32_t kTxop[4] = { 0u, 0u, 0x5eu, 0x2fu }; // BE, BK, VI, VO
    memset(out, 0, 124u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvWmmParams, 0x78u));
    wrLe32(out + 0x04u, vdevId);
    for (uint32_t ac = 0u; ac < 4u; ++ac) {
        const uint32_t off = 0x08u + ac * 0x1cu;
        wrLe32(out + off + 0x00u, makeTlvHdr(kTlvWmmParams, 0x18u));
        wrLe32(out + off + 0x04u, 3u);         // cwmin
        wrLe32(out + off + 0x08u, 7u);         // cwmax
        wrLe32(out + off + 0x0cu, 2u);         // aifs
        wrLe32(out + off + 0x10u, kTxop[ac]);  // txoplimit
        wrLe32(out + off + 0x14u, 0u);         // acm
        wrLe32(out + off + 0x18u, 0u);         // no_ack
    }
    return 124u;
}

// ---- WMI_STA_POWERSAVE_PARAM_CMD (0x9002, 16 B, stock seq 1429-1436) ----
inline uint32_t buildWmiStaPsParamCmd(uint8_t out[16], uint32_t vdevId, uint32_t paramId, uint32_t val) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvStaPsParamFixed, 0x0cu));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, paramId);
    wrLe32(out + 0x0cu, val);
    return 16u;
}

// ---- WMI_STA_POWERSAVE_MODE_CMD (0x9001, 12 B, stock seq 1437) ----
inline uint32_t buildWmiStaPsModeCmd(uint8_t out[12], uint32_t vdevId, uint32_t mode) {
    wrLe32(out + 0x00u, makeTlvHdr(kTlvStaPsModeFixed, 0x08u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, mode); // 1=enable, 0=disable
    return 12u;
}

// ---- WMI_STA_KEEPALIVE_CMD (0x1c005, 40 B, send_set_sta_keep_alive_cmd_tlv @ 0x5dc8f4) ----
// method: 1 = WMI_KEEPALIVE_NULL_FRAME, 5 = WMI_KEEPALIVE_MGMT_FRAME (0x50..).
inline uint32_t buildWmiStaKeepaliveCmd(uint8_t out[40], uint32_t vdevId,
                                        uint32_t method, uint32_t intervalSec) {
    memset(out, 0, 40u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvStaKeepaliveFixed, 0x10u));
    wrLe32(out + 0x04u, vdevId);
    wrLe32(out + 0x08u, intervalSec != 0u ? 1u : 0u);
    wrLe32(out + 0x0cu, (method == 2u || method == 4u || method == 5u) ? method : 1u);
    wrLe32(out + 0x10u, intervalSec);
    wrLe32(out + 0x14u, makeTlvHdr(kTlvStaKeepaliveArpResp, 0x10u));
    return 40u;
}

// ---- WMI_DBGLOG_CFG_CMD (0x1d003, 80 B, send_dbglog_cmd_tlv @ 0xeaf64) ----
inline uint32_t buildWmiDbglogCfgCmd(uint8_t out[0x50], uint32_t cfgId, uint32_t val,
                                     const uint32_t *bitmap = nullptr, uint32_t bitmapWords = 0u) {
    memset(out, 0, 0x50u);
    wrLe32(out + 0x00u, makeTlvHdr(kTlvDbglogCfgFixed, 0x08u));
    wrLe32(out + 0x04u, cfgId);
    wrLe32(out + 0x08u, val);
    wrLe32(out + 0x0cu, makeTlvHdr(kTlvArrayUint32, 0x40u));
    if (bitmap && bitmapWords > 0u) {
        const uint32_t n = bitmapWords > 16u ? 16u : bitmapWords;
        for (uint32_t i = 0u; i < n; ++i) {
            wrLe32(out + 0x10u + i * 4u, bitmap[i]);
        }
    }
    return 0x50u;
}

// ---- WMI_OFFCHAN_DATA_TX_COMPLETION_EVENTID (0x7009, wpss_seg06.elf @ 0xc039776c..0xc0397798) ----
// TLV 0x0282 (len=0x10): +0x04 = desc_id, +0x08 = tx_status (0=OK), +0x0c = pdev_id.
struct WmiOffchanDataTxComp {
    bool     valid;
    uint32_t descId;
    uint32_t status;
    uint32_t pdevId;
};

inline WmiOffchanDataTxComp parseWmiOffchanDataTxComp(const uint8_t *tlvs, uint32_t tlvLen) {
    WmiOffchanDataTxComp r = {};
    if (!tlvs || tlvLen < 0x0cu) return r;
    r.descId = rdLe32(tlvs + 0x04u);
    r.status = rdLe32(tlvs + 0x08u);
    r.pdevId = (tlvLen >= 0x10u) ? rdLe32(tlvs + 0x0cu) : 0u;
    r.valid  = true;
    return r;
}

// AWDL data TX path selector:
//   txMode == 0 (auto): use WMI_OFFCHAN_DATA_TX (0x7009) on cross-channel MCC, TCL Bank 1 RAW on same-channel.
//   txMode == 1: force WMI_OFFCHAN_DATA_TX (0x7009).
//   txMode == 2: force TCL Bank 1 RAW.
inline bool awdlSelectDataTxOffchan(uint32_t txMode, bool crossChan) {
    if (txMode == 1u) return true;
    if (txMode == 2u) return false;
    return crossChan;
}

} // namespace opd2515_wmi
