// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit test suite for OPPO Pad Mini (OPD2515) WCN7750 Wi-Fi.
//
// Compiles the EXACT production headers used by kernel.macho:
//   - board/opd2515/package/Opd2515WifiProto.h
//   - board/opd2515/package/Opd2515WifiDpProto.h
//   - board/opd2515/package/Opd2515Wpa2.h
//   - board/opd2515/package/Opd2515WifiScan.h
//
// Invoked automatically by scripts/preflight_audit.py (Gate C) with -Wall -Wextra -Werror
// and AddressSanitizer + UndefinedBehaviorSanitizer.

#include "Opd2515WifiDiagProto.h"
#include "Opd2515Wifi.h"
#include "Opd2515WifiDpProto.h"
#include "Opd2515WifiProto.h"
#include "Opd2515WifiScan.h"
#include "Opd2515Wpa2.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace opd2515_wmi;
using namespace opd2515_dp;
using namespace opd2515_wpa2;
using namespace opd2515_a80211;

static bool hexEq(const uint8_t *got, const char *hex, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned v = 0;
        std::sscanf(hex + 2 * i, "%2x", &v);
        if (got[i] != uint8_t(v)) {
            std::fprintf(stderr, "hex mismatch at %zu: got %02x want %02x\n", i, got[i], v);
            return false;
        }
    }
    return true;
}

// Generic WMI TLV stream validator: walks every top-level TLV and returns exact list of (tag, len)
static std::vector<std::pair<uint16_t, uint16_t>> walkTlvs(const uint8_t *buf, uint32_t totalLen) {
    std::vector<std::pair<uint16_t, uint16_t>> out;
    uint32_t off = 0;
    while (off < totalLen) {
        assert(off + 4u <= totalLen);
        uint32_t hdr = opd2515_wmi::rdLe32(buf + off);
        uint16_t tag = uint16_t(hdr >> 16);
        uint16_t len = uint16_t(hdr & 0xffffu);
        off += 4u;
        assert((len & 3u) == 0u); // WMI TLVs are 4-byte aligned on wire
        assert(off + len <= totalLen);
        out.push_back({tag, len});
        off += len;
    }
    assert(off == totalLen);
    return out;
}

static void testCeHtcWmiWire() {
    // 1. CE_SRC 16B & CE_DST 8B & MAX_BUFFER_LENGTH (0xb0)
    uint32_t ceSrc[4] = {};
    encodeCeSrcDesc(ceSrc, 0x1b0200000ULL, 3520u, 1u);
    assert(ceSrc[0] == 0xb0200000u);
    assert(ceSrc[1] == ((0x1u) | (3520u << 16)));
    assert(ceSrc[2] == 1u && ceSrc[3] == 0u);

    uint32_t ceDst[2] = {};
    encodeCeDstDesc(ceDst, 0x1b0180000ULL);
    assert(ceDst[0] == 0xb0180000u && ceDst[1] == 0x1u);
    assert(encodeCeDstMaxBufLen(0x12340080u, 3520u) == 0x12340dc0u);

    // 2. HTC connect + setup_complete_ex
    uint8_t htcBody[12] = {}, htcFrame[32] = {};
    assert(buildHtcConnectSvc(htcBody, kHtcSvcWmiControl, false, 2u) == 8u);
    assert(encodeHtcFrame(htcFrame, sizeof(htcFrame), 0u, htcBody, 8u) == 16u);
    assert(opd2515_wmi::rdLe32(htcFrame + 0u) == 0x00080000u);
    assert(opd2515_wmi::rdLe32(htcFrame + 8u) == 0x01000002u);
    assert(htcFrame[12] == 0x00u && htcFrame[13] == 2u);
    assert(buildHtcSetupCompleteEx(htcBody, false) == 12u);
    assert(opd2515_wmi::rdLe16(htcBody) == kHtcMsgSetupCompleteEx);

    // 2b. Verify WMI_VDEV_DELETE_RESP_EVENTID (wpss 0xc03e5bf0 & ko extract_vdev_delete_resp_tlv)
    static_assert(kWmiEvtVdevDeleteResp == 0x00005006u, "WMI_VDEV_DELETE_RESP_EVENTID must be 0x5006");

    // 3. WMI_INIT_CMDID (rx_decap_mode = 2 Ethernet)
    uint8_t buf[1024] = {};
    HostMemChunk ch = { 7u, 0xb0400000ULL, 4096u };
    uint32_t n = buildWmiInitCmd(buf, sizeof(buf), nullptr, false, 4u, 16u, 2u, &ch, 1u);
    assert(n == 0x184u + 20u);
    auto tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 3u);
    assert(tlvs[0] == std::make_pair(kTlvInitCmdFixed, uint16_t(0x1cu)));
    assert(tlvs[1] == std::make_pair(kTlvResourceConfig, uint16_t(0x15cu)));
    assert(tlvs[2] == std::make_pair(kTlvArrayStruc, uint16_t(20u)));
    assert(opd2515_wmi::rdLe32(buf + 0x058u) == 2u);          // [x28, #0x58] rx_decap_mode == ETHERNET
    assert(opd2515_wmi::rdLe32(buf + 0x094u) == 0x420u);      // num_msdu_desc = 1056
    assert(opd2515_wmi::rdLe32(buf + 0x09cu) == 1u);          // num_tdls_vdevs
    assert(opd2515_wmi::rdLe32(buf + 0x0ccu) == 2u);          // max_bssid_rx_filters = 2
    assert(opd2515_wmi::rdLe32(buf + 0x0d0u) == 0x00040600u); // [x28, #0xd0] flag1 stock (0x200|0x400|0x40000)
    assert(opd2515_wmi::rdLe32(buf + 0x0d4u) == 1u);          // [x28, #0xd4]
    assert(opd2515_wmi::rdLe32(buf + 0x110u) == 0x20u);       // cfg+0x10c = 32
    assert(opd2515_wmi::rdLe32(buf + 0x130u) == 0x00804020u); // [x28, #0x130] flag2 stock default
    assert(opd2515_wmi::rdLe32(buf + 0x134u) == 0x00104022u); // [x28, #0x134] flag3 stock default (no SMEM_MAILBOX)
    assert(opd2515_wmi::rdLe32(buf + 0x138u) == 0x00000010u); // [x28, #0x138] stock constant 16
    assert(opd2515_wmi::rdLe32(buf + 0x164u) == 4u);          // max_conc_cxns = 4
    assert(opd2515_wmi::rdLe32(buf + 0x168u) == 2u);          // sta_mlo_conn_max_num = 2
    // Regression guard: ensure no +0x20 sub-pointer offset bug corrupts [x28, #0xf0 / #0x150 / #0x158]
    assert(opd2515_wmi::rdLe32(buf + 0x0f0u) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0x150u) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0x158u) == 0u);

    // 4. WMI_SCAN_CHAN_LIST_CMDID (0x3003, pdev_id=0, flags=2, 28B per channel)
    const uint32_t freqs[3] = { 2412u, 2437u, 5180u };
    n = buildWmiScanChanListCmd(buf, sizeof(buf), freqs, 3u, 0u, false);
    assert(n == 0x14u + 3u * 28u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 2u);
    assert(tlvs[0] == std::make_pair(kTlvScanChanListFixed, uint16_t(0x0cu)));
    assert(tlvs[1] == std::make_pair(kTlvArrayStruc, uint16_t(84u)));
    assert(opd2515_wmi::rdLe32(buf + 0x04u) == 3u);
    assert(opd2515_wmi::rdLe32(buf + 0x08u) == 2u); // flags=COUNTRY_CHANGE
    assert(opd2515_wmi::rdLe32(buf + 0x0cu) == 0u); // pdev_id=0 (legacy convert!)
    assert(opd2515_wmi::rdLe32(buf + 0x14u) == 0x00500018u);
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 2412u);
    assert((opd2515_wmi::rdLe32(buf + 0x24u) & 0x3fu) == 1u); // 2.4G = 11G (1)
    assert(opd2515_wmi::rdLe32(buf + 0x14u + 56u + 4u) == 5180u);
    assert((opd2515_wmi::rdLe32(buf + 0x14u + 56u + 16u) & 0x3fu) == 0u); // 5G = 11A (0)

    // 5. WMI_VDEV_CREATE_CMDID (0x5001, 0x5c B incl. trailing MLO TLV2)
    const uint8_t mac[6] = { 0x02,0x25,0x15,0x77,0x50,0x01 };
    const uint8_t bssid[6] = { 0xaa,0xbb,0xcc,0xdd,0xee,0xff };
    n = buildWmiVdevCreateCmd(buf, sizeof(buf), 0u, mac, 0u);
    assert(n == 0x5cu);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 3u);
    assert(tlvs[0] == std::make_pair(kTlvVdevCreateFixed, uint16_t(0x30u)));
    assert(tlvs[1] == std::make_pair(kTlvArrayStruc, uint16_t(0x20u)));
    assert(tlvs[2] == std::make_pair(kTlvArrayStruc, uint16_t(0x00u)));
    assert(opd2515_wmi::rdLe32(buf + 0x1cu) == 0u); // pdev_id=0

    // 6. WMI_START_SCAN_CMDID (0x3001) — active (stock dwells) & passive (WMI_SCAN_FLAG_PASSIVE=0x8)
    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa001u, 0u, freqs, 3u, nullptr, 0u, false);
    assert(n == 0xccu + 3u * 4u + 8u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 9u);
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 60u);          // dwell_time_active
    assert(opd2515_wmi::rdLe32(buf + 0x1cu) == 110u);         // dwell_time_passive
    assert(opd2515_wmi::rdLe32(buf + 0x3cu) == 0x00000c2eu);  // BCAST|CCK|OFDM|FILTER|TPC|DS (bit0 PASSIVE=0)
    assert(opd2515_wmi::rdLe32(buf + 0x90u) == 80u);          // dwell_time_active_2g
    assert(opd2515_wmi::rdLe32(buf + 0xa0u) == 110u);         // dwell_time_passive_2g

    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa002u, 0u, freqs, 3u, nullptr, 0u, true);
    assert(n == 0xccu + 3u * 4u + 8u);
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 200u);
    assert(opd2515_wmi::rdLe32(buf + 0x1cu) == 200u);
    assert(opd2515_wmi::rdLe32(buf + 0x3cu) == 0x00000001u);  // WMI_SCAN_FLAG_PASSIVE (bit 0)
    assert(opd2515_wmi::rdLe32(buf + 0x54u) == 0u);           // n_probes = 0
    assert(opd2515_wmi::rdLe32(buf + 0x90u) == 200u);
    assert(opd2515_wmi::rdLe32(buf + 0xa0u) == 200u);

    // 6b. Connected-state broad active scan (stock seq 2224: >3 freqs -> dwell=40), targeted (<=3 -> dwell=110), & passive
    const uint32_t freqs4[4] = { 2412u, 2437u, 5180u, 5745u };
    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa003u, 0u, freqs4, 4u, nullptr, 0u, false, true);
    assert(n == 0xccu + 4u * 4u + 8u);
    assert(opd2515_wmi::rdLe32(buf + 0x10u) == 1u);           // scan_priority=1
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 40u);          // dwell_time_active=40 (broad connected)
    assert(opd2515_wmi::rdLe32(buf + 0x1cu) == 110u);         // dwell_time_passive=110
    assert(opd2515_wmi::rdLe32(buf + 0x20u) == 50u);          // min_rest=50
    assert(opd2515_wmi::rdLe32(buf + 0x24u) == 100u);         // max_rest=100
    assert(opd2515_wmi::rdLe32(buf + 0x30u) == 25u);          // idle_time=25
    assert(opd2515_wmi::rdLe32(buf + 0x34u) == 30000u);       // max_scan_time=30000
    assert(opd2515_wmi::rdLe32(buf + 0x3cu) == 0x00800c2eu);  // adaptive_dwell STATIC (bit 23) | flags
    assert(opd2515_wmi::rdLe32(buf + 0x90u) == 40u);          // dwell_time_active_2g=40
    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa005u, 0u, freqs, 3u, nullptr, 0u, false, true);
    assert(n == 0xccu + 3u * 4u + 8u);
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 110u && opd2515_wmi::rdLe32(buf + 0x90u) == 110u); // targeted <=3 freqs
    n = buildWmiStartScanCmd(buf, sizeof(buf), 0xa004u, 0u, freqs, 3u, nullptr, 0u, true, true);
    assert(opd2515_wmi::rdLe32(buf + 0x10u) == 2u && opd2515_wmi::rdLe32(buf + 0x18u) == 200u);
    assert(opd2515_wmi::rdLe32(buf + 0x3cu) == 0x00000001u);

    // 7. WMI_PEER_CREATE_CMDID (0x6001, 0x2c B incl. mandatory MLO TLV1)
    n = buildWmiPeerCreateCmd(buf, 0u, bssid, 0u);
    assert(n == 0x2cu);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 2u);
    assert(tlvs[0] == std::make_pair(kTlvPeerCreateFixed, uint16_t(0x1cu)));
    assert(tlvs[1] == std::make_pair(kTlvArrayStruc, uint16_t(0x08u)));
    assert(opd2515_wmi::rdLe32(buf + 0x24u) == 0x03d50004u);

    // 8. WMI_VDEV_START_REQUEST_CMDID (0x5003, 0xc0 B incl. wmi_channel + NoA + MLO + partner)
    n = buildWmiVdevStartCmd(buf, 0u, 5180u, 4u, reinterpret_cast<const uint8_t *>("TestAP"), 6u);
    assert(n == 0xc0u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 5u);
    assert(tlvs[0] == std::make_pair(kTlvVdevStartFixed, uint16_t(0x88u)));
    assert(tlvs[1] == std::make_pair(kTlvWmiChannel, uint16_t(0x18u)));
    assert(tlvs[2] == std::make_pair(kTlvArrayStruc, uint16_t(0u)));
    assert(tlvs[3] == std::make_pair(kTlvArrayStruc, uint16_t(0x0cu)));
    assert(tlvs[4] == std::make_pair(kTlvArrayStruc, uint16_t(0u)));
    assert(opd2515_wmi::rdLe32(buf + 0x4cu) == 2u && opd2515_wmi::rdLe32(buf + 0x50u) == 2u);
    assert(opd2515_wmi::rdLe32(buf + 0x64u) == 0u && opd2515_wmi::rdLe32(buf + 0x68u) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0x70u) == 0xffffffffu);
    assert(opd2515_wmi::rdLe32(buf + 0xb0u) == 0x03d60008u);
    assert(opd2515_wmi::rdLe32(buf + 0xb8u) == 0x0000000fu);

    // 9. WMI_MGMT_TX_SEND_CMDID (0x7008)
    uint8_t authFrm[30] = {};
    assert(buildAuthReqFrame(authFrm, sizeof(authFrm), mac, bssid, 1u) == 30u);
    n = buildWmiMgmtTxCmd(buf, sizeof(buf), 0u, 1u, 5180u, 0xb01f0000ULL, authFrm, 30u);
    assert(n == 0x3cu + 32u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 3u);
    assert(tlvs[0] == std::make_pair(kTlvMgmtTxSendFixed, uint16_t(0x28u)));
    assert(tlvs[1] == std::make_pair(kTlvArrayByte, uint16_t(32u)));
    assert(tlvs[2] == std::make_pair(kTlvTxSendParams, uint16_t(0x08u)));

    // 10. WMI_PEER_ASSOC_CMDID (0x6005, ALL 9 TLVs incl. 72B MLO peer assoc params!)
    n = buildWmiPeerAssocCmd(buf, sizeof(buf), 0u, bssid, 5u, 0x0431u, true, true, true);
    assert(n == 0x190u + 8u + 16u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 9u);
    assert(tlvs[0] == std::make_pair(kTlvPeerAssocFixed, uint16_t(0x114u)));
    assert(tlvs[3] == std::make_pair(kTlvVhtRateSet, uint16_t(0x14u)));
    assert(tlvs[5] == std::make_pair(kTlvArrayStruc, uint16_t(0x44u)));
    // WPA2-PSK must set NEED_PTK_4_WAY (0x4) | NEED_GTK_2_WAY (0x10) and NOT WMI_PEER_AUTH (0x1)
    uint32_t pf = opd2515_wmi::rdLe32(buf + 0x18u);
    assert((pf & (kPeerFlagNeedPtk4Way | kPeerFlagNeedGtk2Way)) == (kPeerFlagNeedPtk4Way | kPeerFlagNeedGtk2Way));
    assert((pf & kPeerFlagAuth) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0xacu) == 0x0bu && opd2515_wmi::rdLe32(buf + 0xb4u) == 0xffffffffu);

    // 10b. WMI_PEER_MULTI_RX_REORDER_QUEUE_SETUP_CMDID (0x6026, matching stock trace seq 738)
    PeerReoQueueParam reoP = { 16u, 0x00000000b0164000ULL, 16u, 1u, 1u };
    n = buildWmiPeerMultiReoSetupCmd(buf, sizeof(buf), 0u, bssid, &reoP, 1u);
    assert(n == 48u && opd2515_wmi::rdLe32(buf) == 0x04c5000cu && opd2515_wmi::rdLe32(buf + 0x14u) == 0x04c60018u);

    // 11. WMI_VDEV_UP (0x5005), INSTALL_KEY (0x5009), PEER_SET_PARAM (0x6004), DOWN/DEL/STOP
    assert(buildWmiVdevUpCmd(buf, 0u, 5u, bssid) == 0x28u);
    uint8_t tk[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    n = buildWmiVdevInstallKeyCmd(buf, sizeof(buf), 0u, bssid, 0u, kWmiKeyPairwise, kWmiCipherAesCcm, tk, 16u);
    assert(n == 0x7cu);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 2u);
    assert(opd2515_wmi::rdLe32(buf + 0x14u) == 0u); // WMI_KEY_PAIRWISE == 0
    assert(opd2515_wmi::rdLe32(buf + 0x18u) == 4u); // WMI_CIPHER_AES_CCM == 4
    assert(buildWmiPeerSetParamCmd(buf, 0u, bssid, kPeerParamAuthorize, 1u) == 0x18u);
    assert(opd2515_wmi::rdLe32(buf + 0x10u) == 0x03u && opd2515_wmi::rdLe32(buf + 0x14u) == 1u);
    assert(buildWmiVdevDownCmd(buf, 0u) == 8u);
    assert(buildWmiPeerDeleteCmd(buf, 0u, bssid) == 0x14u);
    assert(buildWmiVdevStopCmd(buf, 0u) == 0x0cu);
    assert(buildWmiPdevSetRegdomainCmd(buf, 0u, 0x30u, 0x30u, 0x30u, 0x10u, 0x10u) == 0xe0u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x005100dcu);
    assert(opd2515_wmi::rdLe32(buf + 0x08u) == 0x30u);
    assert(buildWmiPdevSetParamCmd(buf, 0u, 0x4cu, 0x1u) == 0x10u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x0052000cu);
    assert(opd2515_wmi::rdLe32(buf + 0x08u) == 0x4cu && opd2515_wmi::rdLe32(buf + 0x0cu) == 1u);
    assert(buildWmiPdevSetHwModeCmd(buf, 0u, 0u) == 0x10u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x0203000cu);
    assert(buildWmiSetCurrentCountryCmd(buf, 0u, "CN") == 0x0cu);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x025f0008u && buf[8] == 'C' && buf[9] == 'N');
    assert(buildWmiSetInitCountryCmd(buf, 0u, "CN") == 0x10u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x0287000cu && opd2515_wmi::rdLe32(buf + 0x08u) == 0u);
    assert(opd2515_wmi::rdLe32(buf + 0x0cu) == (uint32_t('C') | (uint32_t('N') << 8)));
    assert(buildWmiPdevSetAntennaModeCmd(buf, 0u, 2u, 2u) == 0x0cu);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x02050008u && opd2515_wmi::rdLe32(buf + 0x08u) == 0x00020002u);
    assert(buildWmiWowHostWakeupCmd(buf, false) == 0x08u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x00780004u && opd2515_wmi::rdLe32(buf + 0x04u) == 0u);
    assert(buildWmiPdevSetBaseMacaddrCmd(buf, 0u, mac) == 0x10u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x00ac000cu && opd2515_wmi::rdLe32(buf + 0x04u) == 0u);
    assert(buf[0x08u] == mac[0] && buf[0x0du] == mac[5]);
    assert(buildWmiCoexConfigCmd(buf, 0u, 1u, 35u, 44u, 1u) == 0x24u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x020a0020u && opd2515_wmi::rdLe32(buf + 0x08u) == 1u);
    assert(opd2515_wmi::rdLe32(buf + 0x0cu) == 35u && opd2515_wmi::rdLe32(buf + 0x10u) == 44u);
    // 11b. WMI_VDEV_TSF_TSTAMP_ACTION (0x5012) & WMI_VDEV_TSF_REPORT (0x5005)
    assert(buildWmiVdevTsfTstampActionCmd(buf, 1u, 4u) == 0x14u);
    assert(opd2515_wmi::rdLe32(buf + 0x00u) == 0x018a0010u);
    assert(opd2515_wmi::rdLe32(buf + 0x04u) == 1u && opd2515_wmi::rdLe32(buf + 0x08u) == 4u);
    uint8_t tsfEvt[0x3cu] = {};
    opd2515_wmi::wrLe32(tsfEvt + 0x00u, 0x018b0038u);
    opd2515_wmi::wrLe32(tsfEvt + 0x04u, 0u);
    opd2515_wmi::wrLe32(tsfEvt + 0x08u, 0x11223344u);
    opd2515_wmi::wrLe32(tsfEvt + 0x0cu, 0x00000005u);
    opd2515_wmi::wrLe32(tsfEvt + 0x10u, 0xaabbccddu);
    opd2515_wmi::wrLe32(tsfEvt + 0x14u, 0x00000009u);
    opd2515_wmi::wrLe32(tsfEvt + 0x18u, 1u);
    opd2515_wmi::wrLe32(tsfEvt + 0x1cu, 1u);
    opd2515_wmi::wrLe32(tsfEvt + 0x30u, 0x11223340u);
    opd2515_wmi::wrLe32(tsfEvt + 0x38u, 1u);
    auto tr = parseWmiVdevTsfReport(tsfEvt, sizeof(tsfEvt));
    assert(tr.valid && tr.vdevId == 0u && tr.tsfUs == 0x0000000511223344ULL);
    assert(tr.qtimer == 0x00000009aabbccddULL && tr.tsfId == 1u && tr.tsfIdValid == 1u);
    assert(tr.globalTsfLow == 0x11223340u && tr.hwValid == 1u);
    assert(!parseWmiVdevTsfReport(tsfEvt, 12u).valid);
    // 11c. IBSS VDEV_CREATE (OCB=6 rejected!), VDEV_RESTART (0xac B), RoC scan, OFFCHAN_DATA_TX (0x7009)
    assert(buildWmiVdevCreateCmd(buf, sizeof(buf), 1u, mac, 0u, 3u, 0u) == 0x5cu);
    assert(opd2515_wmi::rdLe32(buf + 0x08u) == 3u); // IBSS
    assert(buildWmiVdevCreateCmd(buf, sizeof(buf), 1u, mac, 0u, 6u, 0u) == 0u); // OCB(6) hard-rejected!
    assert(buildWmiVdevDeleteCmd(buf, 1u) == 8u && opd2515_wmi::rdLe32(buf) == 0x00570004u);
    assert(buildWmiVdevRestartCmd(buf, 1u, 5745u, 4u) == 0xacu);
    tlvs = walkTlvs(buf, 0xacu);
    assert(tlvs.size() == 3u); // Fixed + wmi_channel + NoA (NO MLO TLVs on RESTART!)
    n = buildWmiStartRocScanCmd(buf, sizeof(buf), 0xb001u, 1u, 2437u, 250u);
    assert(n > 0xccu && opd2515_wmi::rdLe32(buf + 0x1cu) == 250u && opd2515_wmi::rdLe32(buf + 0xa0u) == 250u &&
           opd2515_wmi::rdLe32(buf + 0x3cu) == 1u);
    assert(buildWmiStopScanCmd(buf, 0xb001u, 1u) == 0x18u && opd2515_wmi::rdLe32(buf) == 0x004e0014u);
    n = buildWmiOffchanDataTxCmd(buf, sizeof(buf), 1u, 7u, 5745u, 0xb01f0000ULL, authFrm, 30u);
    assert(n == 0x28u + 32u);
    tlvs = walkTlvs(buf, n);
    assert(tlvs.size() == 2u && tlvs[0] == std::make_pair(kTlvOffchanDataTxFixed, uint16_t(0x20u)));
    assert(kWmiEvtMgmtRx == 0x00007001u);
    assert(kWmiEvtMgmtSrngReap == 0x0000700eu);
    assert(kWmiEvtDiagDataContainer == 0x0001d00du);
    assert(kWmiEvtDiagEvent == 0x0001d011u);

    // 12. WMI_REG_CHAN_LIST_CC_EVENTID (0x3a001) & WMI_DIAG_DATA_CONTAINER_EVENTID (0x1d011) decoders
    memset(buf, 0, 128u);
    opd2515_wmi::wrLe32(buf + 0x00u, makeTlvHdr(0x025eu, 0x38u));
    opd2515_wmi::wrLe32(buf + 0x04u, 0u); // status OK
    opd2515_wmi::wrLe32(buf + 0x08u, 1u); // phyId
    buf[0x0cu] = 'C'; buf[0x0du] = 'N';
    opd2515_wmi::wrLe32(buf + 0x1cu, 1u); // dfsRegion
    opd2515_wmi::wrLe32(buf + 0x20u, 0x3au); // domainCode
    opd2515_wmi::wrLe32(buf + 0x34u, 2u); // num2gRules
    opd2515_wmi::wrLe32(buf + 0x38u, 5u); // num5gRules
    RegChanListCcSummary rc = parseRegChanListCcEvent(buf, 0x3cu);
    assert(rc.valid && rc.statusCode == 0u && rc.phyId == 1u);
    assert(rc.alpha2[0] == 'C' && rc.alpha2[1] == 'N');
    assert(rc.dfsRegion == 1u && rc.domainCode == 0x3au && rc.num2gRules == 2u && rc.num5gRules == 5u);

    memset(buf, 0, 64u);
    opd2515_wmi::wrLe32(buf + 0x00u, makeTlvHdr(kTlvArrayByte, 20u));
    opd2515_wmi::wrLe32(buf + 0x04u, (8u << 16) | 0x01u); // type=1, plen=8
    opd2515_wmi::wrLe32(buf + 0x08u, 0x11223344u);
    opd2515_wmi::wrLe32(buf + 0x0cu, 0x55667788u);
    buf[0x10u] = 0xabu;
    uint32_t diagCur = 0u;
    WmiDiagEntry de = {};
    assert(parseWmiDiagContainerNext(buf, 24u, diagCur, &de));
    assert(de.type == 1u && de.payloadLen == 8u && de.meta0 == 0x11223344u && de.payload[0] == 0xabu && diagCur == 20u);
    assert(!parseWmiDiagContainerNext(buf, 24u, diagCur, &de));

    // VHT80 center frequency + VDEV_START (stock seq 736) + cleartext AWDL PEER_ASSOC VHT80 (stock seq 954)
    assert(vht80CenterFreqMhz(5745u) == 5775u);
    assert(vht80CenterFreqMhz(5220u) == 5210u);
    assert(vht80CenterFreqMhz(2437u) == 0u);
    uint8_t vs80[0xc0] = {};
    assert(buildWmiVdevStartCmd(vs80, 1u, 5745u, kWmiPhyMode11acVht80, nullptr, 0u, 100u, 0u, 5775u) == 0xc0u);
    assert(opd2515_wmi::rdLe32(vs80 + 0x90u) == 5745u);
    assert(opd2515_wmi::rdLe32(vs80 + 0x94u) == 5775u);
    assert((opd2515_wmi::rdLe32(vs80 + 0x9cu) & 0x3fu) == kWmiPhyMode11acVht80);
    uint8_t pa80[512] = {};
    const uint8_t peerMac[6] = { 0x26, 0xd8, 0x41, 0x39, 0x58, 0xbe };
    uint32_t paLen = buildWmiPeerAssocCmd(pa80, sizeof(pa80), 1u, peerMac, 1u, 0x0421u, true, false, true, true);
    assert(paLen == 424u);
    assert(opd2515_wmi::rdLe32(pa80 + 0x18u) == 0x0621b003u); // AUTH|QOS|HT|40M|LDPC|DYN_MIMOPS|VHT|VHT_EXT|80M (no WPA2!)
    assert(opd2515_wmi::rdLe32(pa80 + 0x24u) == 0x000001efu);
    assert(opd2515_wmi::rdLe32(pa80 + 0x38u) == 0x31c001b0u);
    assert(opd2515_wmi::rdLe32(pa80 + 0x3cu) == kWmiPhyMode11acVht80);
    uint32_t vhtOff = 0x118u + 4u + 8u + 4u + 16u;
    assert(opd2515_wmi::rdLe32(pa80 + vhtOff + 0x04u) == 0x030cu);
    assert(opd2515_wmi::rdLe32(pa80 + vhtOff + 0x08u) == 0xfffau);
    assert(opd2515_wmi::rdLe32(pa80 + vhtOff + 0x0cu) == 0x030cu);
    assert(opd2515_wmi::rdLe32(pa80 + vhtOff + 0x10u) == 0xfffau);
}

static void testDpAndHttCodecs() {
    assert(rxBaWindow(256, 0) == 0);
    assert(rxBaWindow(256, 8) == 8);
    assert(rxBaWindow(4, 16) == 4);
    assert(rxBaWindow(0, 32) == 32);
    assert(rxBaWindow(256, 256) == 256);
    assert(rxBaWindow(256, 512) == 256);
    assert(rxBaWindow(1, 64) == 0);

    // Non-overlapping REO queue descriptor pool (17 active TIDs across 200 slots, 10,000 wrap iterations)
    {
        ReoQdescPool pool;
        assert(pool.allocForTid(0u) == 0u);
        assert(pool.offsetForTid(0u) == 0u);
        pool.init(0x167000u, 512u, 17u); // capacity <= kNumTids rejected (need spare slot for renegotiation)
        assert(pool.allocForTid(0u) == 0u);
        pool.init(0x167000u, 512u, 200u);
        assert(pool.allocForTid(17u) == 0u);
        for (uint32_t t = 0u; t < 17u; ++t) {
            uint32_t off = pool.allocForTid(t);
            assert(off == 0x167000u + t * 512u);
            assert(pool.offsetForTid(t) == off);
        }
        assert(pool.activeCount() == 17u);
        for (uint32_t step = 0u; step < 10000u; ++step) {
            uint32_t tid = (step * 7u) % 16u;
            uint32_t prev = pool.offsetForTid(tid);
            uint32_t next = pool.allocForTid(tid);
            assert(next >= 0x167000u && next < 0x167000u + 200u * 512u);
            assert((next - 0x167000u) % 512u == 0u);
            assert(next != prev); // Never overwrites TID's own previous slot
            for (uint32_t other = 0u; other < 17u; ++other) {
                if (other != tid) assert(pool.offsetForTid(other) != next); // Never collides with any live TID
            }
        }
        // 500 disconnect/join cycles: releaseAll preserves cursor rotation so next join avoids just-deleted slots
        for (uint32_t j = 0u; j < 500u; ++j) {
            uint32_t prevTid0 = pool.offsetForTid(0u);
            pool.releaseAll();
            assert(pool.activeCount() == 0u && pool.offsetForTid(0u) == 0u);
            uint32_t newTid16 = pool.allocForTid(16u);
            uint32_t newTid0  = pool.allocForTid(0u);
            assert(newTid16 != 0u && newTid0 != 0u && newTid0 != prevTid0);
            for (uint32_t t = 1u; t <= 15u; ++t) assert(pool.allocForTid(t) != 0u);
            assert(pool.activeCount() == 17u);
        }
        pool.reset();
        assert(pool.cursor == 0u && pool.activeCount() == 0u);
    }

    // WMI_PEER_REORDER_QUEUE_SETUP_CMDID (0x6013) + HAL_REO_GET_QUEUE_STATS (0x119)
    {
        const uint8_t bssid[6] = { 0x80, 0xaf, 0xca, 0xb5, 0x2e, 0x47 };
        uint8_t single[40] = {};
        assert(buildWmiPeerReoSetupSingleCmd(single, 0u, bssid, 0u, 0x00000001b016e200ULL, 0u, 64u, 1u) == 40u);
        assert(opd2515_wmi::rdLe32(single + 0x00u) == opd2515_wmi::makeTlvHdr(kTlvPeerReoSetupSingle, 0x24u));
        assert(opd2515_wmi::rdLe32(single + 0x10u) == 0u);
        assert(opd2515_wmi::rdLe32(single + 0x14u) == 0xb016e200u);
        assert(opd2515_wmi::rdLe32(single + 0x18u) == 1u);
        assert(opd2515_wmi::rdLe32(single + 0x20u) == 1u);
        assert(opd2515_wmi::rdLe32(single + 0x24u) == 64u);

        uint32_t qs[10] = {};
        encodeReoCmdGetQueueStatsBe(qs, 42u, 0x00000001b016e200ULL, true);
        assert(qs[0] == 0x00009232u);
        assert(qs[1] == (42u | 0x00010000u));
        assert(qs[2] == 0xb016e200u);
        assert(qs[3] == (1u | 0x100u));
    }
    uint32_t head = 0;
    assert(readRingHead(8, 16, 0, 32, 8, head) && head == 8);
    assert(readRingHead(24, 0, 24, 32, 8, head) && head == 0);
    assert(readRingHead(8, 8, 8, 32, 8, head) && head == 8);
    for (uint32_t bad : {0xffffffffu, 32u, 7u}) {
        assert(!readRingHead(8, bad, 8, 32, 8, head));
        assert(!readRingHead(16, bad, 8, 32, 8, head));
        assert(!readRingHead(bad, 8, 8, 32, 8, head));
        assert(!readRingHead(0, 8, bad, 32, 8, head));
    }
    assert(!validRingOffset(0, 32, 0));
    assert(!validRingOffset(0, 0, 8));
    // 1. BAR window translator (hal_get_window_address_7750)
    assert(socToBar7750(0x00a38500u) == kBarReo2Sw1R0);
    assert(socToBar7750(0x00a44918u) == kBarTclData0R0);
    assert(socToBar7750(0x00a34d3cu) == kBarWbmIdleLinkR0);
    assert(socToBar7750(0x00a34e08u) == kBarWbm2Sw0R0);
    assert(socToBar7750(0x00a34f70u) == kBarWbm2Sw3R0);
    assert(socToBar7750(0x01b81000u) == 0x101000u);

    // 2. HTT H2T messages
    uint32_t verReq[1] = { 0xdeadbeefu };
    assert(buildHttVersionReq(verReq) == 4u && verReq[0] == 0u);

    uint32_t sringMsg[14] = {};
    assert(buildHttSringSetupRxdmaBuf(sringMsg, 0xb0130000ULL, 256u, 0xb0128400ULL, 0xb0128440ULL, 2048u) == 56u);
    assert(sringMsg[0] == 0x0205000bu);
    assert(sringMsg[1] == 0xb0130000u && sringMsg[2] == 0u);
    assert(sringMsg[3] == ((256u * 2u) | (2u << 16)));
    assert(sringMsg[12] == 0u);

    uint32_t mgmtSring[14] = {};
    assert(buildHttSringSetupMgmtRxBuf(mgmtSring, 0xb0142000ULL, kMgmtRxSrngEntries, 0xb0150300ULL, 0xb0150340ULL) == 56u);
    assert(mgmtSring[0] == 0x020f000bu); // htt_ring_id=0x0f, ring_type=2 (SW_TO_HW)
    assert(mgmtSring[1] == 0xb0142000u && mgmtSring[2] == 0u);
    assert(mgmtSring[3] == 0x00020100u); // 256 dwords, entry_size=2
    assert(mgmtSring[4] == 0xb0150300u && mgmtSring[6] == 0xb0150340u);
    uint32_t mgmtDesc[2] = {};
    encodeMgmtRxBufDesc(mgmtDesc, 0x1b0400000ULL, 42u);
    assert(mgmtDesc[0] == 0xb0400000u);
    assert(mgmtDesc[1] == (0x1u | (42u << 12))); // rbm=0
    assert(mgmtRxSrngAvailToReap(254u, 0u, 256u) == 0u);   // idle (1 empty slot)
    assert(mgmtRxSrngAvailToReap(254u, 10u, 256u) == 5u);  // 5 filled frames
    assert(mgmtRxSrngAvailToReap(10u, 20u, 256u) == 4u);   // mid-ring wrap check
    assert(kWmiPdevParamMgmtRxReapThr == 0xf6u);

    uint32_t cfgMsg[29] = {};
    assert(buildHttRxRingSelectionCfg(cfgMsg, 2048u) == 116u);
    assert(cfgMsg[0] == 0x0400010cu); // pdev_id=1 (mac0), ring_id=0 (htt_h2t_rx_ring_cfg @ 0x3b1c90 & 0x3b1de8)
    assert(cfgMsg[1] == 2048u);
    assert(cfgMsg[4] == 0x01000000u);
    assert(cfgMsg[5] == 0x01240000u);
    assert(cfgMsg[6] == 0x0000000du);
    assert(cfgMsg[7] == 0x00000078u);
    assert(cfgMsg[8] == 0x00400000u);
    assert(cfgMsg[9] == 0x00000000u);
    assert(cfgMsg[11] == 0x00800000u); // rx_word_mask_subscribe_enable (dp_rx_word_mask_subscribe_be)
    assert(cfgMsg[14] == 0x000007b8u); // hal_rx_mpdu_start_wmask_get_be
    assert(cfgMsg[15] == 0x000115cau); // hal_rx_msdu_end_wmask_get_be
    assert(buildHttRxRingSelectionCfg(cfgMsg, 2048u, 2u) == 116u);
    assert(cfgMsg[0] == 0x0400020cu); // pdev_id=2 (mac1)

    // 3. TCL_DATA_CMD -> WBM2SW_RELEASE roundtrip (EAPOL + normal data BE TID=0 overwrite)
    uint32_t tcl[8] = {};
    encodeTclDataCmd(tcl, 0xb0220800ULL, 0x123u, 135u, 0u, 0u, true);
    assert(tcl[0] == 0xb0220800u);
    assert(((tcl[1] >> 8) & 0xfu) == kRbmTxSw0);
    assert(((tcl[1] >> 12) & 0xfffffu) == 0x123u);
    assert((tcl[2] & 0x300u) == 0x300u);
    assert((tcl[4] & 0xffffu) == 135u);
    assert(tcl[5] == 0x00000067u); // tid=6 | overwrite(0x1) | stock eapol flags(0x6) @ dp_tx_hw_enqueue_be:0x3ae7f4

    uint32_t tclData[8] = {};
    encodeTclDataCmd(tclData, 0xb0600000ULL, 0x3ffu, 1514u, 0u, 0u, false);
    assert(tclData[2] == 0u && tclData[4] == 1514u && tclData[5] == 0x00000001u); // hlos_tid_overwrite=1, tid=0 (BE)

    // Verified WBM active-ring enable & REO PN-in-dest BAR offsets (wpss_seg06.elf @ 0xc0138a5c, hal_reo_enable_pn_in_dest_7750)
    assert(kBarWbmGlobalCtrl == 0x0b4000u && kBarWbmInRelEn == 0x0b4014u);
    assert(kBarWbmLinkEn == 0x0b4020u && kBarWbmOutRelEn == 0x0b4030u);
    assert(kBarReoEnablePnInDest == 0x0b8068u);

    // Real hardware WBM2SW3 RXDMA error MSDU descriptor (Boot #98c): w2=0x00200009
    //   src=1 (RXDMA), bm_action=1 (bits[5:3], WBM unpacked MSDU from link desc),
    //   buffer_or_desc_type=0 (bits[8:6] = RAW_BUFFER/MSDU, NOT a link desc!), rxdmaErr=4.
    uint32_t wbmRxdmaMsdu[8] = { 0xb03a0000u, (5u << 8) | (36u << 12), 0x00200009u };
    WbmRxErrInfo weMsdu = decodeWbmRxErrDesc(wbmRxdmaMsdu);
    assert(weMsdu.swCookie == 36u && weMsdu.errSrc == 1u && weMsdu.rxdmaErrCode == 4u && !weMsdu.isLinkDesc);

    // True MSDU_LINK_DESC has buffer_or_desc_type=1 at bits[8:6] (0x40), e.g. w2=0x00000044
    uint32_t wbmErr[8] = { 0xb03a0000u, (1u << 8) | (35u << 12), 0x00000044u };
    WbmRxErrInfo we = decodeWbmRxErrDesc(wbmErr);
    assert(we.swCookie == 35u && we.errSrc == 4u && we.isLinkDesc);

    uint32_t wbm[8] = {};
    wbm[0] = tcl[0];
    wbm[1] = tcl[1];
    wbm[2] = 0u; // TQM source, FRAME_ACKED(0), hw_cc_done=0
    TxCompInfo comp = decodeWbmTxComp(wbm);
    assert(!comp.hwCcDone && comp.swCookie == 0x123u && comp.releaseReason == 0u);

    // 4. RXDMA_BUF -> REO_DEST -> rx_pkt_tlvs (120B + l3_header_padding=2!)
    uint32_t rxd[2] = {};
    encodeRxdmaBufDesc(rxd, 0xb02a0000ULL, 0x45u);
    assert(rxd[0] == 0xb02a0000u);
    assert(((rxd[1] >> 8) & 0xfu) == kRbmRxSw3);
    assert(((rxd[1] >> 12) & 0xfffffu) == 0x45u);

    uint32_t reo[8] = {};
    reo[0] = rxd[0];
    reo[1] = rxd[1];
    reo[4] = 1u | (1u << 2) | (60u << 3); // first=1, last=1(bit2), len=60
    reo[7] = (2u << 1);                    // push_reason=fast_path, buf_type=0
    ReoDestInfo ri = decodeReoDestDesc(reo);
    assert(!ri.isLinkDesc && ri.swCookie == 0x45u && ri.firstMsdu && ri.lastMsdu && ri.msduLen == 60u && ri.pushReason == 2u);

    uint32_t qdesc[128] = {};
    encodeReoQdescBe(qdesc, 0u, 1u, 0u);
    // QoS TID 0 uses min win=2 (BA_WIN=1, RETRY=0), matching ath12k hal_reo_qdesc_setup
    assert(qdesc[0] == 0xddbeef84u && qdesc[1] == 0u && qdesc[2] == 0x08000803u && qdesc[0x20] == 0xadbeefa4u);
    encodeReoQdescBe(qdesc, 16u, 1u, 0u);
    assert(qdesc[0] == 0xddbeef84u && qdesc[1] == 16u && qdesc[2] == 0x08000163u);

    uint8_t rxBuf[256] = {};
    uint32_t w10 = (2u << 26);        // l3_header_padding = 2
    uint32_t w28 = 60u;               // msdu_len = 60
    uint32_t w2c = (2u << 8);         // decap_format = ETHERNET (2)
    uint32_t w38 = 0u;                // no errors
    uint32_t w3c = (1u << 31);        // msdu_done = 1, decrypted ok
    memcpy(rxBuf + 0x10u, &w10, 4u);
    memcpy(rxBuf + 0x28u, &w28, 4u);
    memcpy(rxBuf + 0x2cu, &w2c, 4u);
    memcpy(rxBuf + 0x38u, &w38, 4u);
    memcpy(rxBuf + 0x3cu, &w3c, 4u);
    // Place ARP EtherType 0x0806 at 0x78 + 2 + 12
    rxBuf[0x78u + 2u + 12u] = 0x08u;
    rxBuf[0x78u + 2u + 13u] = 0x06u;
    RxPktTlvInfo tlv = decodeRxPktTlvs(rxBuf);
    assert(tlv.msduDone && tlv.decryptedOk && !tlv.hasErr);
    assert(tlv.msduLen == 60u && tlv.l3Pad == 2u && tlv.decapFmt == 2u && tlv.ethOffset == 122u);
    assert(rxBuf[tlv.ethOffset + 12u] == 0x08u && rxBuf[tlv.ethOffset + 13u] == 0x06u);

    // 7. WBM Idle Link scatter entry, scatter registers, and SW2WBM_RELEASE return
    uint32_t ldEnt[2] = {};
    encodeWbmLinkDescEntry(ldEnt, 0x00000000b03a0000ULL, 1u);
    assert(ldEnt[0] == 0xb03a0000u && ldEnt[1] == ((1u << 8) | (1u << 12)));

    WbmScatterRegs sr = computeWbmScatterRegs(0x00000000b0158000ULL, 4096u, 256u);
    assert(sr.regSize == 0x000000feu);
    assert(sr.regTotalSize == 0x003f0000u);
    assert(sr.regHeadLo == 0xb0158000u && sr.regHeadHi0 == 0u && sr.regHeadHi1 == 0x500u);
    assert(sr.regEndHi == ((512u & 0x1fffu) << 8));
    assert(sr.regCount == 512u && sr.regCtrl == 1u);

    uint32_t sw2wbm[8] = {};
    // Default action=0 (HAL_BM_ACTION_PUT_IN_IDLE_LIST) -> w[2] = 0x44
    encodeSw2WbmLinkReturn(sw2wbm, ldEnt[0], ldEnt[1]);
    assert(sw2wbm[0] == ldEnt[0] && sw2wbm[1] == ldEnt[1] && sw2wbm[2] == 0x44u);
    // Explicit action=1 (HAL_BM_ACTION_RELEASE_MSDU_LIST) -> w[2] = 0x4c
    encodeSw2WbmLinkReturn(sw2wbm, ldEnt[0], ldEnt[1], 1u);
    assert(sw2wbm[0] == ldEnt[0] && sw2wbm[1] == ldEnt[1] && sw2wbm[2] == 0x4cu);
}

static void testWpa2And80211Loopback() {
    // 1. Official IEEE 802.11i PBKDF2-SHA1 vectors
    uint8_t pmk[32] = {};
    assert(deriveWpa2Pmk(reinterpret_cast<const uint8_t *>("password"), 8,
                         reinterpret_cast<const uint8_t *>("IEEE"), 4, pmk));
    assert(hexEq(pmk, "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e", 32));

    // 2. Hex PMK parsing (64 hex chars, as macOS airportd cipher=6 provides)
    const char *hexPmk = "f42c6fc52df0ebef9ebb4b90b38a5f902e83fe1b135a70e23aed762e9710a12e";
    uint8_t pmk2[32] = {};
    assert(deriveWpa2Pmk(reinterpret_cast<const uint8_t *>(hexPmk), 64,
                         reinterpret_cast<const uint8_t *>("IEEE"), 4, pmk2));
    assert(memcmp(pmk, pmk2, 32) == 0);

    // 3. Official RFC 3394 AES-128 Key Wrap / Unwrap vector
    const uint8_t kek[16] = {0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f};
    const uint8_t kd[16]  = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    uint8_t wrapped[24] = {}, unwrapped[16] = {};
    assert(aesKeyWrap(kek, kd, 16, wrapped));
    assert(hexEq(wrapped, "1fa68b0a8112b447aef34bd8fb5a7b829d3e862371d2cfe5", 24));
    assert(aesKeyUnwrap(kek, wrapped, 24, unwrapped));
    assert(memcmp(unwrapped, kd, 16) == 0);

    // 4. 802.11 Auth & Assoc frame builders + parsers
    const uint8_t staMac[6] = {0x02,0x25,0x15,0x77,0x50,0x01};
    const uint8_t apMac[6]  = {0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    uint8_t assocFrm[256] = {};
    uint32_t alen = buildAssocReqFrame(assocFrm, sizeof(assocFrm), staMac, apMac,
                                       reinterpret_cast<const uint8_t *>("MyRouter"), 8, true, true, 2u);
    assert(alen > 60u && assocFrm[0] == 0x00u);

    uint8_t authResp[30] = {};
    authResp[0] = 0xb0u; opd2515_wpa2::wrLe16(authResp + 26u, 2u); opd2515_wpa2::wrLe16(authResp + 28u, 0u);
    uint16_t st = 99u, aid = 0u;
    assert(parseAuthRespFrame(authResp, sizeof(authResp), &st) && st == 0u);
    uint8_t assocResp[32] = {};
    assocResp[0] = 0x10u; opd2515_wpa2::wrLe16(assocResp + 26u, 0u); opd2515_wpa2::wrLe16(assocResp + 28u, 0xc007u);
    assert(parseAssocRespFrame(assocResp, sizeof(assocResp), &st, &aid) && st == 0u && aid == 7u);

    // 5. Full simulated AP <-> STA EAPOL M1 -> M2 -> M3 -> M4 + GTK unwrap + tampered MIC rejection
    uint8_t anonce[32], snonce[32];
    for (int i = 0; i < 32; ++i) { anonce[i] = uint8_t(0xa0 + i); snonce[i] = uint8_t(0x50 + i); }
    Wpa2Session sess;
    wpa2InitSession(&sess, staMac, apMac, pmk, snonce);

    uint8_t m1[113] = {};
    memcpy(m1, staMac, 6); memcpy(m1 + 6, apMac, 6); wrBe16(m1 + 12, 0x888eu);
    m1[14] = 2; m1[15] = 3; wrBe16(m1 + 16, 95);
    m1[18] = 2; wrBe16(m1 + 19, 0x008au); wrBe16(m1 + 21, 16); m1[30] = 1;
    memcpy(m1 + 31, anonce, 32);

    uint8_t reply[256] = {}, scratch[512] = {};
    EapolAction a1 = wpa2ProcessEapol(&sess, m1, sizeof(m1), reply, sizeof(reply), scratch);
    assert(a1.sendReply && a1.replyLen == 135u && !a1.micFailed);

    uint8_t apPtk[48] = {};
    deriveWpa2Ptk(pmk, apMac, staMac, anonce, snonce, apPtk);
    uint8_t gtkPlain[32] = { 0xdd, 22, 0x00,0x0f,0xac,0x01, 0x01,0x00 };
    for (int i = 0; i < 16; ++i) gtkPlain[8 + i] = uint8_t(0x21 + i);
    gtkPlain[24] = 0xdd;

    uint8_t m3[113 + 40] = {};
    memcpy(m3, staMac, 6); memcpy(m3 + 6, apMac, 6); wrBe16(m3 + 12, 0x888eu);
    m3[14] = 2; m3[15] = 3; wrBe16(m3 + 16, 95 + 40);
    m3[18] = 2; wrBe16(m3 + 19, 0x13cau); wrBe16(m3 + 21, 16); m3[30] = 2;
    memcpy(m3 + 31, anonce, 32);
    wrBe16(m3 + 111, 40);
    assert(aesKeyWrap(apPtk + 16, gtkPlain, 32, m3 + 113));
    uint8_t mic3[20];
    hmacSha1(apPtk, 16, m3 + 14, 4 + 95 + 40, nullptr, 0, mic3);
    memcpy(m3 + 14 + 81, mic3, 16);

    // Tampered M3 must be rejected!
    m3[115] ^= 0x80u;
    EapolAction bad = wpa2ProcessEapol(&sess, m3, sizeof(m3), reply, sizeof(reply), scratch);
    assert(bad.micFailed && !bad.sendReply);
    m3[115] ^= 0x80u;

    // Valid M3 must succeed, unwrap GTK, emit M4
    EapolAction a3 = wpa2ProcessEapol(&sess, m3, sizeof(m3), reply, sizeof(reply), scratch);
    assert(a3.sendReply && a3.replyLen == 113u && a3.installPtk && a3.installGtk && a3.completed && !a3.micFailed);
    assert(sess.gtkKeyIdx == 1u && memcmp(sess.gtk, gtkPlain + 8, 16) == 0);
}

static void testApple80211Abi() {
    // _Apple80211Associate2 (26C5035r): absolute wire offsets, independent of the C++ layouts.
    const uint8_t bssid[] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t raw27[656] = {1}, rawLegacy[592] = {1};
    memcpy(raw27 + 0x34, bssid, sizeof(bssid));
    memcpy(rawLegacy + 0x30, bssid, sizeof(bssid));
    AssocReq27 modern;
    AssocReqLegacy legacy;
    memcpy(&modern, raw27, sizeof(modern));
    memcpy(&legacy, rawLegacy, sizeof(legacy));
    assert(memcmp(modern.network.bssid, bssid, 6) == 0);
    assert(memcmp(legacy.network.bssid, bssid, 6) == 0);
    assert(hasJoinBssid(modern.network.bssid) && !hasJoinBssid(nullptr));
    const uint8_t zero[6] = {};
    assert(!hasJoinBssid(zero));

    assert(kCapsBytes == 23u);
    uint8_t caps[kCapsBytes] = {};
    fillCardCaps(caps);
    // Bit 22 (NAMED_SCAN) and Bit 46 (SCAN_DONE_EVENT) MUST be set for macOS 27.3 airportd!
    assert((caps[22u / 8u] & (1u << (22u % 8u))) != 0u);
    assert((caps[46u / 8u] & (1u << (46u % 8u))) != 0u);
    // Bits 48/49 (MFP_CAPABLE/MFP_REQUIRED) and 75/76 (WPA3 SAE / SAE_SHA256) MUST be set
    assert((caps[48u / 8u] & (1u << (48u % 8u))) != 0u);
    assert((caps[49u / 8u] & (1u << (49u % 8u))) != 0u);
    assert((caps[75u / 8u] & (1u << (75u % 8u))) != 0u);
    assert((caps[76u / 8u] & (1u << (76u % 8u))) != 0u);

    // 6 GHz channel mapping readiness (5955..7115 MHz, flags = 0x2 | 0x2000)
    WifiChannel ch6g = {};
    fillChannel(ch6g, 5955u);
    assert(ch6g.channel == 1u && ch6g.flags == 0x2002u);
    assert(channelToMhz(1u, 0x2002u) == 5955u);
    fillChannel(ch6g, 6135u);
    assert(ch6g.channel == 37u && ch6g.flags == 0x2002u);
    assert(channelToMhz(37u, 0x2002u) == 6135u);

    // DRIVER_AVAILABLE (event 55: offset +0 must remain 0, +8 = available) & CHANNELS_INFO (207)
    DriverAvailableEvent dav = {};
    dav.available = 1u;
    assert(dav.version == 0u && dav.available == 1u);
    assert(sizeof(dav) == 0xf8u && kEvDriverAvailable == 55u && kRsnIe == 46);
    assert(sizeof(ChannelsInfo) == 0x2720u);
    assert(isRadarChannelMhz(5260u) && isRadarChannelMhz(5500u) && !isRadarChannelMhz(5180u) && !isRadarChannelMhz(5745u));

    // WPA/WPA2 mixed-mode TKIP group cipher (00:0f:ac:02) parsing, AssocReq RSN IE, 32B TKIP GTK KDE, and WMI key install
    {
        const uint8_t tkipBeaconIes[22] = {
            0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
            0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
            0x00, 0x0f, 0xac, 0x02, 0x00, 0x00,
        };
        assert(parseRsnGroupCipher(tkipBeaconIes, sizeof(tkipBeaconIes)) == kRsnCipherTkip);
        uint8_t rsn[22] = {};
        fillWpa2RsnIe(rsn, kRsnCipherTkip);
        assert(rsn[0] == 0x30u && rsn[7] == kRsnCipherTkip && rsn[13] == kRsnCipherCcmp);
        const uint8_t sta[6] = {0x02,1,2,3,4,5}, ap[6] = {0x06,1,2,3,4,5};
        uint8_t assoc[256] = {};
        uint32_t alen = buildAssocReqFrame(assoc, sizeof(assoc), sta, ap,
                                           reinterpret_cast<const uint8_t *>("GDC-VIP"), 7u,
                                           false, true, 1u, kRsnCipherTkip);
        assert(alen > 40u);
        bool foundTkipRsn = false;
        for (uint32_t i = 28u; i + 22u <= alen; ++i) {
            if (memcmp(assoc + i, rsn, 22u) == 0) { foundTkipRsn = true; break; }
        }
        assert(foundTkipRsn);

        uint8_t kde[40] = { 0xdd, 38, 0x00, 0x0f, 0xac, 0x01, 0x02, 0x00 };
        for (uint32_t i = 0; i < 32u; ++i) kde[8u + i] = static_cast<uint8_t>(0xa0u + i);
        uint8_t gtk[32] = {}; uint8_t klen = 0u, kidx = 0u;
        assert(extractGtkFromKeyData(kde, sizeof(kde), gtk, &klen, &kidx));
        assert(klen == 32u && kidx == 2u && gtk[0] == 0xa0u && gtk[31] == 0xbfu);

        uint8_t swapped[32] = {};
        swapTkipMicForSta(swapped, gtk);
        for (uint32_t i = 0; i < 16u; ++i) assert(swapped[i] == static_cast<uint8_t>(0xa0u + i));
        for (uint32_t i = 0; i < 8u; ++i) {
            assert(swapped[16u + i] == static_cast<uint8_t>(0xb8u + i)); // Auth-RX -> STA-TX
            assert(swapped[24u + i] == static_cast<uint8_t>(0xb0u + i)); // Auth-TX -> STA-RX
        }
        swapTkipMicForSta(swapped, swapped); // in-place round-trip
        assert(memcmp(swapped, gtk, 32u) == 0);

        uint8_t wmiKey[160] = {};
        uint32_t wlen = buildWmiVdevInstallKeyCmd(wmiKey, sizeof(wmiKey), 0u, ap, kidx,
                                                  kWmiKeyGroup, kWmiCipherTkip, gtk, 32u, nullptr);
        assert(wlen == 0x6cu + 32u);
        assert(opd2515_wmi::rdLe32(wmiKey + 0x18u) == kWmiCipherTkip);
        assert(opd2515_wmi::rdLe32(wmiKey + 0x54u) == 32u);
        assert(opd2515_wmi::rdLe32(wmiKey + 0x58u) == 8u);
        assert(opd2515_wmi::rdLe32(wmiKey + 0x5cu) == 8u);
    }

    // kScanReqMultiple (86) SSID & channel list parser (0x200 scanType, 0x210 chan_count)
    uint8_t mult[0x300] = {};
    uint32_t v = 1u;
    memcpy(mult + kScanMultipleSsidCountOff, &v, 4u);
    v = 6u; memcpy(mult + kScanMultipleSsidsOff + 4u, &v, 4u);
    memcpy(mult + kScanMultipleSsidsOff + 8u, "MyWiFi", 6u);
    v = 3u; memcpy(mult + kScanMultipleTypeOff, &v, 4u);
    v = 3u; memcpy(mult + kScanMultChanCountOff, &v, 4u);
    // ch6 2.4G, ch149 5G, and 6GHz entry (flags=0x40 -> filtered out)
    uint32_t c0[3] = {1u, 6u, 0x8u}, c1[3] = {1u, 149u, 0x10u}, c2[3] = {1u, 37u, 0x40u};
    memcpy(mult + kScanMultChansOff + 0u,  c0, 12u);
    memcpy(mult + kScanMultChansOff + 12u, c1, 12u);
    memcpy(mult + kScanMultChansOff + 24u, c2, 12u);
    ScanMultipleParsed sp = {};
    assert(parseScanMultiple(mult, sizeof(mult), &sp));
    assert(sp.named == 1u && sp.wildcard == 0u && sp.scanType == 3u);
    const uint8_t *tSsid = nullptr; uint32_t tLen = 0u;
    pickScanMultipleTarget(sp, &tSsid, &tLen);
    assert(tLen == 6u && memcmp(tSsid, "MyWiFi", 6u) == 0);
    uint32_t freqs[kScanMaxFreqs] = {};
    assert(parseScanFrequencies(mult, sizeof(mult), kScanMultChanCountOff, kScanMultChansOff, freqs) == 2u);
    assert(freqs[0] == 2437u && freqs[1] == 5745u);

    // Multi-SSID WMI_START_SCAN + targeted connected 110ms dwell (Instant Hotspot ch 149)
    {
        uint8_t ssids[2][32] = {};
        uint8_t slens[2] = { 12u, 7u };
        memcpy(ssids[0], "DingHotspot!", 12u);
        memcpy(ssids[1], "GDC-VIP", 7u);
        uint32_t oneF[1] = { 5745u };
        uint32_t fiveF[5] = { 5180u, 5200u, 5220u, 5240u, 5745u };
        uint8_t cmd[1024] = {};
        uint32_t clen = buildWmiStartScanCmdMulti(cmd, sizeof(cmd), 7u, 0u, oneF, 1u, ssids, slens, 2u, true, false, true);
        assert(clen == 0xccu + 4u + 72u + 8u);
        assert(opd2515_wmi::rdLe32(cmd + 0x18u) == 110u); // targeted connected dwell=110ms
        assert(opd2515_wmi::rdLe32(cmd + 0x90u) == 110u); // 2G targeted dwell=110ms
        assert(opd2515_wmi::rdLe32(cmd + 0x3cu) == 0x00800c2eu); // BCAST_PROBE_REQ + STATIC when wildcard=true
        assert(opd2515_wmi::rdLe32(cmd + 0x4cu) == 2u);   // num_ssids=2
        // Directed-only (wildcard=false) clears BCAST_PROBE_REQ bit 1; broad connected scan keeps dwell=40ms
        uint32_t clen2 = buildWmiStartScanCmdMulti(cmd, sizeof(cmd), 8u, 0u, fiveF, 5u, ssids, slens, 2u, false, false, true);
        assert(clen2 == 0xccu + 20u + 72u + 8u);
        assert(opd2515_wmi::rdLe32(cmd + 0x18u) == 40u);
        assert(opd2515_wmi::rdLe32(cmd + 0x3cu) == 0x00800c2cu);
    }

    // IE boundary trimmer must drop partial trailing TLV
    const uint8_t rawIes[10] = { 0, 2, 'A', 'B', 48, 8, 1, 2, 3, 4 }; // second IE truncated (claims len 8, only 4 left)
    assert(trimIeToBoundary(rawIes, sizeof(rawIes), sizeof(rawIes)) == 4u);

    // 802.11 Deauth builder & WMI kickout/roam event IDs
    const uint8_t staMac[6] = {0x02,0x25,0x15,0x77,0x50,0x01}, apMac[6] = {0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    uint8_t deauth[32] = {};
    assert(buildDeauthFrame(deauth, sizeof(deauth), staMac, apMac, 3u, 9u) == 26u);
    assert(deauth[0] == 0xc0u && deauth[24] == 3u && deauth[25] == 0u);
    assert(kWmiEvtPeerStaKickout == 0x00006001u && kWmiEvtRoam == 0x0000b001u);

    ScanResult sr = {};
    fillChannel(sr.ch, 5180u);
    assert(sr.ch.channel == 36u && (sr.ch.flags & 0x10u) != 0u);
    const uint8_t fakeIe[6] = { 0x30, 0x04, 1, 2, 3, 4 };
    stampScanResult(sr, fakeIe, sizeof(fakeIe), 500u, 10000000000ULL, kScanResultBytes);
    assert(sr.elements_length == 6u && sr.timestamp == 9500000000ULL);
}

static void testHttAddbaAndReoCmd() {
    // 1. HTT_T2H_MSG_TYPE_PEER_MAP_V2 (30) & V3 (43)
    const uint8_t pm[12] = { 30u, 1u, 0x2a, 0x00, 0x26, 0xd8, 0x41, 0x39, 0x58, 0xbe, 0, 0 };
    HttPeerMapInfo pmi = decodeHttT2hPeerMap(pm, sizeof(pm));
    assert(pmi.valid && pmi.vdevId == 1u && pmi.peerId == 0x002au);
    assert(pmi.mac[0] == 0x26u && pmi.mac[5] == 0xbeu);

    // 2. HTT_T2H_MSG_TYPE_RX_ADDBA (5): win_size=(w0>>8)&0xff + 1, tid=(w0>>16)&0xf, peer_id=(w0>>20)&0xfff
    uint32_t addba1 = 5u | (63u << 8) | (0u << 16) | (0x2au << 20);
    HttRxAddbaInfo a1 = decodeHttT2hRxAddba(reinterpret_cast<const uint8_t *>(&addba1), 4u);
    assert(a1.valid && a1.peerId == 0x2au && a1.tid == 0u && a1.winSize == 64u);

    // 3. HTT_T2H_MSG_TYPE_RX_ADDBA_V2 (49): tid=(w0>>16)&0xf, peer_id=(w0>>20)&0xfff, win_size=le16(htt+4)&0x1fff
    uint8_t addba2[8] = {};
    uint32_t w0 = 49u | (6u << 16) | (0x123u << 20);
    memcpy(addba2, &w0, 4u);
    addba2[4] = 0x00u; addba2[5] = 0x01u; // win_size = 256
    HttRxAddbaInfo a2 = decodeHttT2hRxAddba(addba2, sizeof(addba2));
    assert(a2.valid && a2.peerId == 0x123u && a2.tid == 6u && a2.winSize == 256u);

    // 4. REO_UPDATE_RX_REO_QUEUE (40 B, hal_reo_send_cmd_be @ 0x423354..0x42366c)
    uint32_t cmd[10] = {};
    encodeReoCmdUpdateRxQueueBe(cmd, 7u, 0x01ab240000ULL, 256u, true);
    assert(cmd[0] == 0x000092a6u);
    assert(cmd[1] == 0x00010007u);
    assert(cmd[2] == 0xab240000u);
    // UPD_RETRY(15) | UPD_BA_WINDOW_SIZE(18) | UPD_SEQ_2K_ERR(27) | UPD_PN_ERR(28) | addrHi=1
    assert(cmd[3] == 0x18048001u);
    assert(cmd[4] == 0u); // RETRY=0
    assert(cmd[5] == 255u);
    assert(cmd[6] == 0u && cmd[9] == 0u);

    // 4b. REO_UPDATE_RX_REO_QUEUE with SSN=2 (ADDBA_REQ) & DELBA reset (baWinSize=1)
    // SVLD=0 (bit 12 clear) per qca-wifi-host-cmn dp_rx_tid_update_wifi3 dp_set_ssn_valid_flag(0)
    encodeReoCmdUpdateRxQueueBe(cmd, 8u, 0x00be7ac800ULL, 64u, true, 2u);
    assert(cmd[3] == 0x1e048000u); // UPD_RETRY(15)|UPD_BA_WIN(18)|UPD_SVLD(25)|UPD_SSN(26)|UPD_2K(27)|UPD_PN(28)
    assert(cmd[5] == (63u | (2u << 13)));
    encodeReoCmdUpdateRxQueueBe(cmd, 8u, 0x00be7ac800ULL, 64u, true, 0u);
    assert(cmd[5] == 63u);
    encodeReoCmdUpdateRxQueueBe(cmd, 8u, 0x00be7ac800ULL, 64u, true, 4095u);
    assert(cmd[5] == (63u | (4095u << 13)));
    encodeReoCmdUpdateRxQueueBe(cmd, 9u, 0x00be7ac800ULL, 1u, true);
    assert(cmd[3] == 0x1a048000u);
    assert(cmd[5] == 1u); // DELBA resets QoS window to min 2 (win-1=1), SVLD=0, RETRY=0

    // 5. Stock OPD2515 trace seq=1764 (ADDBA_REQ) -> seq=1766 (ADDBA_RESP) byte-for-byte match!
    const uint8_t stockAddbaReq[33] = {
        0xd0,0x00,0x32,0x00, 0xc2,0xa1,0xe0,0x12,0xd0,0xac, 0xd0,0x76,0xe7,0xcc,0x4a,0x35,
        0xd0,0x76,0xe7,0xcc,0x4a,0x35, 0xa0,0x78,
        0x03,0x00,0x01,0x06,0x10,0x00,0x00,0x20,0x00
    };
    auto req = opd2515_wpa2::parseAddbaReqFrame(stockAddbaReq, sizeof(stockAddbaReq));
    assert(req.valid && req.dialogToken == 1u && !req.amsdu && req.immBa &&
           req.tid == 1u && req.bufSize == 64u && req.timeout == 0u && req.ssn == 2u);

    uint8_t addbaResp[36] = {};
    uint32_t rlen = opd2515_wpa2::buildAddbaRespFrame(
        addbaResp, sizeof(addbaResp),
        stockAddbaReq + 10u, stockAddbaReq + 4u, stockAddbaReq + 16u,
        0x817u, req.dialogToken, 0u, req.tid, 64u, false, 0u);
    const uint8_t stockAddbaResp[33] = {
        0xd0,0x00,0x00,0x00, 0xd0,0x76,0xe7,0xcc,0x4a,0x35, 0xc2,0xa1,0xe0,0x12,0xd0,0xac,
        0xd0,0x76,0xe7,0xcc,0x4a,0x35, 0x70,0x81,
        0x03,0x01,0x01,0x00,0x00,0x06,0x10,0x00,0x00
    };
    assert(rlen == 33u && memcmp(addbaResp, stockAddbaResp, 33u) == 0);

    // 6. DELBA parser & VHT80 IE detector + VHT80 AssocReq builder
    uint8_t delbaFrm[30] = {};
    delbaFrm[0] = 0xd0u; delbaFrm[24] = 0x03u; delbaFrm[25] = 0x02u;
    opd2515_wpa2::wrLe16(delbaFrm + 26u, static_cast<uint16_t>((4u << 12) | 0x0800u));
    opd2515_wpa2::wrLe16(delbaFrm + 28u, 37u);
    auto del = opd2515_wpa2::parseDelbaFrame(delbaFrm, sizeof(delbaFrm));
    assert(del.valid && del.initiator && del.tid == 4u && del.reason == 37u);

    const uint8_t vhtIes[21] = {
        191u, 12u, 0xb0,0x01,0xc0,0x31, 0xfa,0xff,0x0c,0x03, 0xfa,0xff,0x0c,0x03,
        192u,  5u, 1u, 155u, 0u, 0xfc, 0xff
    };
    assert(opd2515_wpa2::apSupportsVht80(vhtIes, sizeof(vhtIes)));
    const uint8_t sta[6] = {0x02,1,2,3,4,5}, ap[6] = {0x06,1,2,3,4,5};
    uint8_t assocVht[256] = {};
    uint32_t alenVht = buildAssocReqFrame(assocVht, sizeof(assocVht), sta, ap,
                                          reinterpret_cast<const uint8_t *>("TP-LINK_5G"), 10u,
                                          true, true, 3u, kRsnCipherCcmp, true);
    assert(alenVht > 100u);
    bool foundVhtCap = false;
    for (uint32_t i = 28u; i + 14u <= alenVht; ++i) {
        if (assocVht[i] == 191u && assocVht[i + 1u] == 12u &&
            assocVht[i + 2u] == 0xb0u && assocVht[i + 5u] == 0x31u) {
            foundVhtCap = true; break;
        }
    }
    assert(foundVhtCap);
}

// Independent checks: a loopback with the same implementation on both ends
// cannot detect a mutually consistent but non-interoperable SAE derivation or MIC.
static void testWpa3Interop() {
    // RFC 4493 section 4, including zero, exact-block and partial-block endings.
    const uint8_t key[] = {0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c};
    const uint8_t msg[] = {
        0x6b,0xc1,0xbe,0xe2,0x2e,0x40,0x9f,0x96,0xe9,0x3d,0x7e,0x11,0x73,0x93,0x17,0x2a,
        0xae,0x2d,0x8a,0x57,0x1e,0x03,0xac,0x9c,0x9e,0xb7,0x6f,0xac,0x45,0xaf,0x8e,0x51,
        0x30,0xc8,0x1c,0x46,0xa3,0x5c,0xe4,0x11,0xe5,0xfb,0xc1,0x19,0x1a,0x0a,0x52,0xef,
        0xf6,0x9f,0x24,0x45,0xdf,0x4f,0x9b,0x17,0xad,0x2b,0x41,0x7b,0xe6,0x6c,0x37,0x10
    };
    uint8_t mac[16];
    aes128Cmac(key, nullptr, 0, mac);
    assert(hexEq(mac, "bb1d6929e95937287fa37d129b756746", 16));
    aes128Cmac(key, msg, 16, mac);
    assert(hexEq(mac, "070a16b46b4d4144f79bdd9dd04a287c", 16));
    aes128Cmac(key, msg, 40, mac);
    assert(hexEq(mac, "dfa66747de9ae63030ca32611497c827", 16));
    aes128Cmac(key, msg, 64, mac);
    assert(hexEq(mac, "51f0bebf7e3b9d92fc49741779363cfe", 16));

    // AOSP wpa_supplicant_8, common_module_tests.c, sae_tests(), group 19.
    // The test password and identifier are concatenated at the seed input.
    const uint8_t sta[] = {0x00,0x09,0x5b,0x66,0xec,0x1e}, ap[] = {0x00,0x0b,0x6b,0xd9,0x02,0x46};
    const uint8_t ssid[] = "byteme", seedInput[] = "mekmitasdigoat" "psk4internet";
    opd2515_sae::EcPoint pwe{};
    assert(opd2515_sae::derivePweH2e(ssid, sizeof(ssid)-1, sta, ap, seedInput, sizeof(seedInput)-1, &pwe));
    uint8_t xy[64];
    opd2515_sae::u256ToBe(pwe.x, xy);
    opd2515_sae::u256ToBe(pwe.y, xy + 32);
    assert(hexEq(xy, "c93049b9e64000f848201649e999f2b5c22dea69b5632c9df4d633b8aa1f6c1e"
                     "73634e94b53d82e7383a8d258199d9dc1a5ee8269d060382ccbf33e614ff59a0", 64));

    // Synthetic M1 with a PMKID KDE. Expected M2 MICs independently calculated
    // with Python hmac and OpenSSL AES-CMAC, not the driver's MIC helper.
    uint8_t pmk[32], sn[32], m1[135] = {};
    for (unsigned i = 0; i < 32; ++i) {
        pmk[i] = uint8_t(i); sn[i] = uint8_t(0x70+i); m1[31+i] = uint8_t(0x30+i);
    }
    memcpy(m1, sta, 6); memcpy(m1+6, ap, 6); wrBe16(m1+12, 0x888e);
    m1[14] = 2; m1[15] = 3; wrBe16(m1+16, 117); m1[18] = 2; wrBe16(m1+21, 16); m1[30] = 1;
    wrBe16(m1+111, 22);
    const uint8_t kde[] = {0xdd,20,0,0x0f,0xac,4};
    memcpy(m1+113, kde, sizeof(kde));
    const struct { uint8_t akm; bool h2e; uint16_t info; uint32_t len; const char *mic; } cases[] = {
        {kRsnAkmSae,       false, 0x0088, 141, "c55228aed7aa5b4e6b365987f5dca5a9"},
        {kRsnAkmSae,       true,  0x0088, 144, "f20803947cb53a3a5c081f5724fe8f62"},
        {kRsnAkmPskSha256, false, 0x008b, 141, "f31a5531de18f0322f19b9d7d916f499"},
        {kRsnAkmPsk,       false, 0x008a, 135, "2b04071e9f0eb4c3e060beaf0f511f6e"}
    };
    for (const auto &v : cases) {
        Wpa2Session s{};
        uint8_t reply[256] = {}, scratch[512] = {};
        wpa2InitSession(&s, sta, ap, pmk, sn, kRsnCipherCcmp, v.akm, v.akm != kRsnAkmPsk, v.h2e);
        wrBe16(m1+19, v.info);
        auto a = wpa2ProcessEapol(&s, m1, sizeof(m1), reply, sizeof(reply), scratch);
        assert(a.sendReply && a.replyLen == v.len && hexEq(reply+95, v.mic, 16));
        if (v.akm == kRsnAkmSae) {
            // Independent M3/M4 fixture. AES key wrap of GTK 00..0f, replay counter 2.
            const uint8_t m3Body[] = {
                0x02,0x03,0x00,0x7f,0x02,0x13,0xc8,0x00,0x10,0x00,0x00,0x00,
                0x00,0x00,0x00,0x00,0x02,0x30,0x31,0x32,0x33,0x34,0x35,0x36,
                0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,0x40,0x41,0x42,
                0x43,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,
                0x4f,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
                0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x93,0x55,0xef,
                0x04,0xb3,0x1a,0xdf,0x35,0x6c,0xf9,0x00,0x6a,0x60,0xfc,0xad,
                0x6c,0x00,0x20,0x78,0x1a,0x1f,0x76,0x23,0x84,0xa5,0x2f,0xe8,
                0x45,0xd8,0x2b,0xd5,0x58,0xaa,0xc2,0xe3,0x88,0x7a,0xb0,0x08,
                0x0c,0xa8,0x08,0x36,0x54,0x3f,0x82,0xd9,0x1a,0xb0,0x9d
            };
            uint8_t m3[14 + sizeof(m3Body)] = {};
            memcpy(m3, m1, 14);
            memcpy(m3+14, m3Body, sizeof(m3Body));
            auto ok = wpa2ProcessEapol(&s, m3, sizeof(m3), reply, sizeof(reply), scratch);
            assert(ok.completed && ok.sendReply && ok.installPtk && ok.installGtk && !ok.micFailed);
            assert(ok.replyLen == 113 && hexEq(reply+95, "3323d94f7dacbbc6ed171e59625fce04", 16));
        }
    }
}

static void testWpa3SaePmfAndHe160() {
    using namespace opd2515_sae;

    // 1. Official FIPS 180-4 SHA-256 vectors
    uint8_t digest[32] = {};
    sha256(nullptr, 0u, digest);
    assert(hexEq(digest, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", 32));
    sha256(reinterpret_cast<const uint8_t *>("abc"), 3u, digest);
    assert(hexEq(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 32));

    // 2. Official RFC 4231 HMAC-SHA256 test case 2
    hmacSha256(reinterpret_cast<const uint8_t *>("Jefe"), 4u,
               reinterpret_cast<const uint8_t *>("what do ya want for nothing?"), 28u,
               nullptr, 0u, digest);
    assert(hexEq(digest, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", 32));

    // 3. NIST P-256 elliptic curve identities
    static constexpr EcPoint kP256_G = {
        {{ 0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL, 0xf8bce6e563a440f2ULL, 0x6b17d1f2e12c4247ULL }},
        {{ 0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL, 0x8ee7eb4a7c0f9e16ULL, 0x4fe342e2fe1a7f9bULL }},
        false
    };
    assert(ecIsOnCurve(kP256_G));
    EcPoint g2a, g2b, gInf, gNeg, gSum;
    static constexpr U256 kTwo = {{ 2ULL, 0, 0, 0 }};
    ecMul(kTwo, kP256_G, &g2a);
    ecAdd(kP256_G, kP256_G, &g2b);
    assert(ecIsOnCurve(g2a) && u256Cmp(g2a.x, g2b.x) == 0 && u256Cmp(g2a.y, g2b.y) == 0);
    ecMul(kP256_Q, kP256_G, &gInf);
    assert(gInf.inf);
    ecNeg(kP256_G, &gNeg);
    ecAdd(kP256_G, gNeg, &gSum);
    assert(gSum.inf);

    // 4. Full STA <-> AP SAE Dragonfly loopback (both Hunting-and-Pecking AND H2E + Anti-Clogging + bad passphrase)
    const uint8_t staMac[6] = { 0x02, 0x25, 0x15, 0x77, 0x50, 0x01 };
    const uint8_t apMac[6]  = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01 };
    const uint8_t ssid[]    = "OPD2515-WPA3";
    const uint8_t pass[]    = "SuperSecretWPA3!";
    const uint8_t badPass[] = "WrongPassword99!";
    uint8_t entSta[64], entAp[64];
    for (int i = 0; i < 64; ++i) { entSta[i] = uint8_t(0x11 + i); entAp[i] = uint8_t(0x91 + i); }

    for (int mode = 0; mode < 2; ++mode) {
        const bool useH2e = (mode == 1);
        SaeSession sta, ap;
        assert(saeInit(&sta, staMac, apMac, ssid, 12u, pass, 16u, useH2e, entSta));
        assert(saeInit(&ap,  apMac, staMac, ssid, 12u, pass, 16u, useH2e, entAp));

        // 4a. Test Anti-Clogging token (status=76) challenge & retry
        uint8_t clogFrm[64] = {};
        clogFrm[0] = 0xb0u;
        opd2515_wpa2::wrLe16(clogFrm + 24u, kAuthAlgSae);
        opd2515_wpa2::wrLe16(clogFrm + 26u, 1u);
        opd2515_wpa2::wrLe16(clogFrm + 28u, kSaeStatusAntiClog);
        opd2515_wpa2::wrLe16(clogFrm + 30u, kSaeGroupP256);
        uint32_t clogLen = 32u;
        if (useH2e) {
            clogFrm[clogLen++] = 255u; clogFrm[clogLen++] = 9u; clogFrm[clogLen++] = 93u;
            for (int i = 0; i < 8; ++i) clogFrm[clogLen++] = uint8_t(0xc0 + i);
        } else {
            for (int i = 0; i < 8; ++i) clogFrm[clogLen++] = uint8_t(0xc0 + i);
        }
        uint8_t dummyConf[64]; uint32_t dummyLen = 0u;
        assert(saeProcessPeerCommit(&sta, clogFrm, clogLen, dummyConf, sizeof(dummyConf), &dummyLen, 1u) == kSaeRxAntiClog);
        assert(sta.antiClogLen == 8u);

        // 4b. Commit exchange (STA sends commit with token -> AP sends commit -> both derive identical PMK/PMKID)
        uint8_t staCommit[256], apCommit[256];
        uint32_t staCommitLen = saeBuildCommitFrame(&sta, staCommit, sizeof(staCommit), 2u);
        uint32_t apCommitLen  = saeBuildCommitFrame(&ap,  apCommit,  sizeof(apCommit),  2u);
        assert(staCommitLen > 128u && apCommitLen == 128u);

        // Strip STA's anti-clog token for simulated AP parsing (AP checks & strips token before commit parse)
        uint8_t staCommitClean[256];
        sta.antiClogLen = 0u;
        uint32_t staCleanLen = saeBuildCommitFrame(&sta, staCommitClean, sizeof(staCommitClean), 2u);
        assert(staCleanLen == 128u);

        uint8_t staConfirm[64], apConfirm[64];
        uint32_t staConfLen = 0u, apConfLen = 0u;
        assert(saeProcessPeerCommit(&sta, apCommit, apCommitLen, staConfirm, sizeof(staConfirm), &staConfLen, 3u) == kSaeRxCommitOk);
        assert(saeProcessPeerCommit(&ap,  staCommitClean, staCleanLen, apConfirm, sizeof(apConfirm), &apConfLen, 3u) == kSaeRxCommitOk);
        assert(staConfLen == 64u && apConfLen == 64u);
        assert(memcmp(sta.kck, ap.kck, 32u) == 0);
        assert(memcmp(sta.pmk, ap.pmk, 32u) == 0);
        assert(memcmp(sta.pmkid, ap.pmkid, 16u) == 0);

        // 4c. Confirm exchange
        assert(saeProcessPeerConfirm(&sta, apConfirm, apConfLen) == kSaeRxConfirmOk);
        assert(saeProcessPeerConfirm(&ap, staConfirm, staConfLen) == kSaeRxConfirmOk);
        assert(sta.confirmed && ap.confirmed);

        // 4d. Wrong passphrase MUST fail Confirm verification!
        SaeSession badSta;
        assert(saeInit(&badSta, staMac, apMac, ssid, 12u, badPass, 16u, useH2e, entSta));
        uint8_t badConf[64]; uint32_t badConfLen = 0u;
        assert(saeProcessPeerCommit(&badSta, apCommit, apCommitLen, badConf, sizeof(badConf), &badConfLen, 4u) == kSaeRxCommitOk);
        assert(saeProcessPeerConfirm(&badSta, apConfirm, apConfLen) == kSaeRxFailed);

        // 5. Full WPA3-SAE SHA-256 4-Way Handshake + GTK + IGTK (BIP-CMAC-128) extraction + WMI key install
        {
            uint8_t anonce[32], snonce[32];
            for (int i = 0; i < 32; ++i) { anonce[i] = uint8_t(0x30 + i); snonce[i] = uint8_t(0x70 + i); }
            Wpa2Session w3;
            wpa2InitSession(&w3, staMac, apMac, sta.pmk, snonce, kRsnCipherCcmp, kRsnAkmSae, true, useH2e);
            assert(w3.useSha256 && w3.pmfEnabled && w3.h2eEnabled == useH2e);

            uint8_t m1[113] = {};
            memcpy(m1, staMac, 6u); memcpy(m1 + 6u, apMac, 6u); wrBe16(m1 + 12u, 0x888eu);
            m1[14] = 2u; m1[15] = 3u; wrBe16(m1 + 16u, 95u);
            m1[18] = 2u; wrBe16(m1 + 19u, 0x0088u); wrBe16(m1 + 21u, 16u); m1[30] = 1u; // ver=0 (SAE!)
            memcpy(m1 + 31u, anonce, 32u);

            uint8_t reply[256] = {}, scratch[512] = {};
            EapolAction a1 = wpa2ProcessEapol(&w3, m1, sizeof(m1), reply, sizeof(reply), scratch);
            // M2 carries the 28-byte PMF RSN IE and, for H2E, a 3-byte RSNXE.
            assert(a1.sendReply && a1.replyLen == (useH2e ? 144u : 141u) && !a1.micFailed);

            uint8_t apPtk[48] = {};
            deriveWpa3Ptk(ap.pmk, apMac, staMac, anonce, snonce, apPtk);
            assert(memcmp(w3.ptk, apPtk, 48u) == 0);

            // M3 encrypted Key Data containing BOTH GTK KDE (24B) + IGTK KDE (30B) + padding -> 56B plain -> 64B wrapped
            uint8_t plain[56] = {};
            plain[0] = 0xdd; plain[1] = 22; plain[2] = 0x00; plain[3] = 0x0f; plain[4] = 0xac; plain[5] = 0x01;
            plain[6] = 0x01; plain[7] = 0x00;
            for (int i = 0; i < 16; ++i) plain[8 + i] = uint8_t(0x41 + i);
            plain[24] = 0xdd; plain[25] = 28; plain[26] = 0x00; plain[27] = 0x0f; plain[28] = 0xac; plain[29] = 0x09;
            plain[30] = 0x04; plain[31] = 0x00; // IGTK keyId = 4
            for (int i = 0; i < 6; ++i)  plain[32 + i] = uint8_t(0x10 + i); // IPN
            for (int i = 0; i < 16; ++i) plain[38 + i] = uint8_t(0x81 + i); // IGTK
            plain[54] = 0xdd; plain[55] = 0x00;

            uint8_t m3[113 + 64] = {};
            memcpy(m3, staMac, 6u); memcpy(m3 + 6u, apMac, 6u); wrBe16(m3 + 12u, 0x888eu);
            m3[14] = 2u; m3[15] = 3u; wrBe16(m3 + 16u, 95u + 64u);
            m3[18] = 2u; wrBe16(m3 + 19u, 0x13c8u); wrBe16(m3 + 21u, 16u); m3[30] = 2u; // ver=0 + Pairwise|Install|Ack|Mic|Secure|EncData
            memcpy(m3 + 31u, anonce, 32u);
            wrBe16(m3 + 111u, 64u);
            assert(aesKeyWrap(apPtk + 16u, plain, sizeof(plain), m3 + 113u));
            uint8_t mic3[16];
            aes128Cmac(apPtk, m3 + 14u, sizeof(m3) - 14u, mic3);
            memcpy(m3 + 95u, mic3, 16u);
            m3[95] ^= 1u;
            auto bad = wpa2ProcessEapol(&w3, m3, sizeof(m3), reply, sizeof(reply), scratch);
            assert(bad.micFailed && !bad.sendReply && !bad.installPtk && !bad.installGtk && !bad.installIgtk);
            m3[95] ^= 1u;

            EapolAction a3 = wpa2ProcessEapol(&w3, m3, sizeof(m3), reply, sizeof(reply), scratch);
            assert(a3.sendReply && a3.replyLen == 113u && a3.installPtk && a3.installGtk && a3.installIgtk && a3.completed);
            assert(w3.igtkKeyIdx == 4u && w3.igtk[0] == 0x81u && w3.igtk[15] == 0x90u && w3.igtkIpn[0] == 0x10u);

            uint8_t wmiIgtk[160] = {};
            uint32_t wlen = buildWmiVdevInstallKeyCmd(wmiIgtk, sizeof(wmiIgtk), 0u, apMac, 4u,
                                                      kWmiKeyGroup, kWmiCipherAesCmac, w3.igtk, 16u, w3.igtkIpn);
            assert(wlen == 0x6cu + 16u && opd2515_wmi::rdLe32(wmiIgtk + 0x18u) == kWmiCipherAesCmac);
        }
    }

    // 6. PMF Protected Robust Mgmt frames (49B Protected ADDBA Resp per stock seq=1628, 44B SA Query Resp, 42B Deauth)
    uint8_t protAddba[56] = {};
    uint32_t paLen = buildAddbaRespFrame(protAddba, sizeof(protAddba), apMac, staMac, apMac,
                                         10u, 3u, 0u, 0u, 64u, false, 0u, true);
    assert(paLen == 49u && protAddba[0] == 0xd0u && protAddba[1] == 0x40u && protAddba[32] == 0x03u && protAddba[33] == 0x01u);

    uint8_t protAddbaReq[49] = {};
    protAddbaReq[0] = 0xd0u; protAddbaReq[1] = 0x40u;
    protAddbaReq[32] = 0x03u; protAddbaReq[33] = 0x00u; protAddbaReq[34] = 5u;
    opd2515_wpa2::wrLe16(protAddbaReq + 35u, static_cast<uint16_t>((64u << 6) | (2u << 2) | 0x0002u));
    opd2515_wpa2::wrLe16(protAddbaReq + 39u, static_cast<uint16_t>(7u << 4));
    auto pr = parseAddbaReqFrame(protAddbaReq, sizeof(protAddbaReq));
    assert(pr.valid && pr.dialogToken == 5u && pr.tid == 2u && pr.bufSize == 64u && pr.ssn == 7u);

    uint8_t saqReq[44] = {};
    saqReq[0] = 0xd0u; saqReq[1] = 0x40u; saqReq[32] = 0x08u; saqReq[33] = 0x00u; saqReq[34] = 0xab; saqReq[35] = 0xcd;
    uint8_t saqTid[2] = {};
    assert(parseSaQueryReqFrame(saqReq, sizeof(saqReq), saqTid) && saqTid[0] == 0xab && saqTid[1] == 0xcd);
    uint8_t saqResp[48] = {};
    assert(buildSaQueryRespFrame(saqResp, sizeof(saqResp), apMac, staMac, apMac, 11u, saqTid, true) == 44u);
    assert(saqResp[1] == 0x40u && saqResp[32] == 0x08u && saqResp[33] == 0x01u && saqResp[34] == 0xab && saqResp[35] == 0xcd);

    uint8_t protDeauth[48] = {};
    assert(buildDeauthFrame(protDeauth, sizeof(protDeauth), staMac, apMac, 3u, 12u, true) == 42u);
    assert(protDeauth[1] == 0x40u && opd2515_wpa2::rdLe16(protDeauth + 32u) == 3u);

    // 7. parseApSecurity + AssocReq (SAE+PMF+H2E+HE160) + HE160 WMI VDEV_START (seq=584) & PEER_ASSOC (seq=861)
    const uint8_t wpa3He160Ies[] = {
        // RSN IE: CCMP group, CCMP pairwise, AKM=SAE(8), Cap=MFPC|MFPR(0x00c0)
        48u, 20u, 1u, 0u, 0x00,0x0f,0xac,0x04, 1u,0u, 0x00,0x0f,0xac,0x04, 1u,0u, 0x00,0x0f,0xac,0x08, 0xc0u,0x00u,
        // RSNXE: H2E bit 5 (0x20)
        244u, 1u, 0x20u,
        // VHT Cap + VHT Op (80MHz)
        191u, 12u, 0xf4,0x01,0xc0,0x31, 0xfa,0xff,0x0c,0x03, 0xfa,0xff,0x0c,0x03,
        192u, 5u, 1u, 42u, 50u, 0xfc, 0xff,
        // HE Capabilities (ID 255 ext 35, PHY byte0 = 0x0e -> 160 MHz bit 3 set, B55 PPE_THRESHOLD_PRESENT set!)
        255u, 22u, 35u,  0x01,0x00,0x08,0x1a,0x44,0x10,  0x0e,0x60,0x02,0x92,0x6e,0x12,0xaf,0x10,0x00,0x0c,0x00,  0xfa,0xff,0xfa,0xff,
        // HE Operation (ID 255 ext 36, params=0x003ff4, BSS Color=7)
        255u, 7u, 36u,   0xf4,0x3f,0x00,0x07, 0xfc,0xff,
    };
    auto sec = parseApSecurity(wpa3He160Ies, sizeof(wpa3He160Ies));
    assert(sec.hasRsn && sec.hasAkmSae && !sec.hasAkmPsk && sec.mfpc && sec.mfpr && sec.hasH2e &&
           sec.hasVht80 && sec.hasHe && sec.hasHe160 && sec.hasHeCap && sec.hasHeOp);
    assert(sec.heOps == 0x07003ff4u);
    assert(sec.heMacCap0 == 0x1a080001u && sec.heMacCap1 == 0x1044u);
    assert(sec.hePhyCap[0] == 0x9202600eu && sec.hePhyCap[1] == 0x10af126eu && sec.hePhyCap[2] == 0x00000c00u);

    uint8_t assocHe160[256] = {};
    uint32_t aLen = buildAssocReqFrame(assocHe160, sizeof(assocHe160), staMac, apMac, ssid, 12u,
                                       true, true, 5u, kRsnCipherCcmp, true, kRsnAkmSae, true, true, true, true);
    assert(aLen > 140u && aLen < 224u);
    // Verify IEEE 802.11ax Table 9-322c HE Capabilities IE bits in AssocReq (LDPC B13=1, 1xLTF+0.8GI B14=1,
    // no Punctured Preamble RX B8..11, no Doppler RX B21, no SU/MU Beamformer, SU Beamformee B32=1)
    bool foundHeIe = false;
    for (uint32_t o = 28u; o + 2u <= aLen; ) {
        uint8_t tag = assocHe160[o], elen = assocHe160[o + 1u];
        assert(o + 2u + elen <= aLen);
        if (tag == 255u && elen >= 22u && assocHe160[o + 2u] == 35u) {
            const uint8_t *phy = assocHe160 + o + 9u;
            assert(phy[0] == 0x0cu);             // 40/80/160 MHz 5 GHz
            assert((phy[1] & 0x20u) == 0x20u);   // B13: LDPC Coding in Payload
            assert((phy[1] & 0x40u) == 0x40u);   // B14: HE SU PPDU 1x HE-LTF + 0.8 us GI
            assert((phy[1] & 0x0fu) == 0x00u);   // B8..B11: no Punctured Preamble RX
            assert((phy[2] & 0x20u) == 0x00u);   // B21: no Doppler RX
            assert((phy[3] & 0x80u) == 0x00u);   // B31: not SU Beamformer
            assert((phy[4] & 0x03u) == 0x01u);   // B32: SU Beamformee=1, B33: MU Beamformer=0
            foundHeIe = true;
        }
        o += 2u + elen;
    }
    assert(foundHeIe);

    // HE160 center freqs & stock seq=584 VDEV_START (5280 / cf1=5290 / cf2=5250 / mode=20)
    assert(kWmiPhyMode11axHe20 == 16u && kWmiPhyMode11axHe40 == 17u &&
           kWmiPhyMode11axHe80 == 18u && kWmiPhyMode11axHe160 == 20u &&
           kWmiPhyMode11axHe20_2g == 21u && kWmiPhyMode11axHe40_2g == 22u);
    assert(he160CenterFreqMhz(5180u) == 5250u && he160CenterFreqMhz(5280u) == 5250u);
    assert(he160CenterFreqMhz(5500u) == 5570u && he160CenterFreqMhz(5745u) == 0u);
    uint8_t vs160[0xc0] = {};
    assert(buildWmiVdevStartCmd(vs160, 0u, 5280u, kWmiPhyMode11axHe160, ssid, 12u, 100u, 0u, 5290u, 5250u,
                                sec.heOps, true) == 0xc0u);
    assert(opd2515_wmi::rdLe32(vs160 + 0x14u) == 0x0000000au); // LDPC_RX_ENABLED | PMF_ENABLED
    assert(opd2515_wmi::rdLe32(vs160 + 0x54u) == 0x07003ff4u); // he_ops (BSS color 7)
    assert(opd2515_wmi::rdLe32(vs160 + 0x90u) == 5280u);
    assert(opd2515_wmi::rdLe32(vs160 + 0x94u) == 5290u);
    assert(opd2515_wmi::rdLe32(vs160 + 0x98u) == 5250u);
    assert(opd2515_wmi::rdLe32(vs160 + 0x9cu) == (kWmiPhyMode11axHe160 | 0x00021800u));

    // 2.4 GHz HE20 VDEV_START & PEER_ASSOC (WPSS phyrf_caldb_v3.c:6365 requires MODE_11AX_HE20_2G=21,
    // because FW 5G/6G phymode mask 0x7f1fc751 has bit16=1 for MODE_11AX_HE20 and bit21=0 for 2G)
    constexpr uint64_t kWpss5g6gMask = 0x000000007f1fc751ULL;
    assert((kWpss5g6gMask & (1ULL << kWmiPhyMode11axHe20)) != 0u);
    assert((kWpss5g6gMask & (1ULL << kWmiPhyMode11axHe20_2g)) == 0u);
    uint8_t vs2gHe[0xc0] = {}, vs2gNorm[0xc0] = {};
    const uint8_t ssid2g[] = "CMCC-mmhr";
    assert(buildWmiVdevStartCmd(vs2gHe, 0u, 2462u, kWmiPhyMode11axHe20_2g, ssid2g, 9u, 100u, 0u, 0u, 0u,
                                0x3d003ff4u, false) == 0xc0u);
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x54u) == 0x3d003ff4u);
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x90u) == 2462u);
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x94u) == 2462u);
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x98u) == 0u);
    // 2.4G HE20: mode=21 (bit21=0 in 5G/6G mask), ALLOW_HT|ALLOW_HE (0x00020800), NO ALLOW_VHT (0x1000)
    assert(opd2515_wmi::rdLe32(vs2gHe + 0x9cu) == (kWmiPhyMode11axHe20_2g | 0x00020800u));
    // Defensive normalization: passing 5G MODE_11AX_HE20(16) on 2.4 GHz must auto-map to 21
    assert(buildWmiVdevStartCmd(vs2gNorm, 0u, 2462u, kWmiPhyMode11axHe20, ssid2g, 9u, 100u, 0u, 0u, 0u,
                                0x3d003ff4u, false) == 0xc0u);
    assert(opd2515_wmi::rdLe32(vs2gNorm + 0x9cu) == (kWmiPhyMode11axHe20_2g | 0x00020800u));

    uint8_t pa2gHe[512] = {}, pa5gHe20[512] = {};
    PeerHeCap he2gCap = { 0x1a080001u, 0x1044u, { 0x920e2000u, 0x08af096fu, 0u } };
    uint32_t p2gLen = buildWmiPeerAssocCmd(pa2gHe, sizeof(pa2gHe), 0u, apMac, 4u, 0x0431u,
                                           false, true, true, false, false, true, false, 0x3d003ff4u, &he2gCap);
    assert(p2gLen == 0x190u + 12u + 16u + 12u);
    assert(opd2515_wmi::rdLe32(pa2gHe + 0x3cu) == kWmiPhyMode11axHe20_2g);
    assert((opd2515_wmi::rdLe32(pa2gHe + 0x18u) & kPeerFlagHe) == kPeerFlagHe);
    assert((opd2515_wmi::rdLe32(pa2gHe + 0x18u) & (kPeerFlagVht | kPeerFlag80MhzVht | kPeerFlag160Mhz)) == 0u);
    assert(opd2515_wmi::rdLe32(pa2gHe + 0x104u) == 0x0cu); // cck_tx | cck_rx on 2.4 GHz
    assert(buildWmiPeerAssocCmd(pa5gHe20, sizeof(pa5gHe20), 0u, apMac, 4u, 0x0431u,
                                true, true, true, false, false, true, false, sec.heOps, &he2gCap) > 0u);
    assert(opd2515_wmi::rdLe32(pa5gHe20 + 0x3cu) == kWmiPhyMode11axHe20);

    // WMI_PEER_ASSOC HE160 + PMF (matching stock seq=861 fixed offsets +0x7c..+0x94 & 2 x TLV 0x0285)
    uint8_t pa160[512] = {};
    PeerHeCap parsedHe = { sec.heMacCap0, sec.heMacCap1, { sec.hePhyCap[0], sec.hePhyCap[1], sec.hePhyCap[2] } };
    uint32_t p160Len = buildWmiPeerAssocCmd(pa160, sizeof(pa160), 0u, apMac, 3u, 0x0431u,
                                            true, true, true, true, true, true, true, sec.heOps, &parsedHe);
    assert(p160Len == 0x190u + 8u + 16u + 24u);
    auto tlvs = walkTlvs(pa160, p160Len);
    assert(tlvs.size() == 9u && tlvs[4] == std::make_pair(kTlvArrayStruc, uint16_t(24u)));
    uint32_t pf160 = opd2515_wmi::rdLe32(pa160 + 0x18u);
    assert((pf160 & (kPeerFlagPmf | kPeerFlagHe | kPeerFlag160Mhz)) == (kPeerFlagPmf | kPeerFlagHe | kPeerFlag160Mhz));
    assert(opd2515_wmi::rdLe32(pa160 + 0x3cu) == kWmiPhyMode11axHe160);
    assert(opd2515_wmi::rdLe32(pa160 + 0x7cu) == 0x1a080001u);
    assert(opd2515_wmi::rdLe32(pa160 + 0x80u) == 0x07003ff4u);
    assert(opd2515_wmi::rdLe32(pa160 + 0x84u) == 0x9202600cu); // 5G 40/80/160 width intersected (0x0e & 0x0c)
    assert(opd2515_wmi::rdLe32(pa160 + 0x88u) == 0x102f126eu); // B55 PPE_THRESHOLD_PRESENT stripped
    assert(opd2515_wmi::rdLe32(pa160 + 0x8cu) == 0x00000c00u);
    assert(opd2515_wmi::rdLe32(pa160 + 0x90u) == 2u);
    assert(opd2515_wmi::rdLe32(pa160 + 0x94u) == 0x00001044u);

    // Independent WMI_PEER_HE (0x400) vs WMI_PEER_PMF (0x08000000) check (catches bit-swap regressions)
    uint8_t paVhtPmf[512] = {}, paHeNoPmf[512] = {};
    assert(buildWmiPeerAssocCmd(paVhtPmf, sizeof(paVhtPmf), 0u, apMac, 3u, 0x0431u,
                                true, true, true, true, true, false, false) > 0u);
    uint32_t pfVhtPmf = opd2515_wmi::rdLe32(paVhtPmf + 0x18u);
    assert((pfVhtPmf & 0x08000000u) == 0x08000000u); // WMI_PEER_PMF set
    assert((pfVhtPmf & 0x00000400u) == 0u);          // WMI_PEER_HE clear
    assert(buildWmiPeerAssocCmd(paHeNoPmf, sizeof(paHeNoPmf), 0u, apMac, 3u, 0x0431u,
                                true, true, true, true, false, true, false, sec.heOps, &parsedHe) > 0u);
    uint32_t pfHeNoPmf = opd2515_wmi::rdLe32(paHeNoPmf + 0x18u);
    assert((pfHeNoPmf & 0x00000400u) == 0x00000400u); // WMI_PEER_HE set
    assert((pfHeNoPmf & 0x08000000u) == 0u);          // WMI_PEER_PMF clear
    assert(opd2515_wmi::rdLe32(paHeNoPmf + 0x3cu) == kWmiPhyMode11axHe80);
    assert((opd2515_wmi::rdLe32(paHeNoPmf + 0x84u) & 0xffu) == 0x04u); // 80 MHz only (not 160 MHz)

    // 8. Apple Instant Hotspot 5 GHz wpa3-transition: Apple Vendor IE 00:17:f2 + RSN Cap 0x008c + WMI peer_akm=0x0f
    const uint8_t appleHsTransitionIes[] = {
        // RSN IE: CCMP group, CCMP pairwise, AKM=PSK(2) + SAE(8), Cap=0x00bc (MFPC=1, MFPR=0, PTKSA=16, GTKSA=16)
        48u, 24u, 1u, 0u, 0x00,0x0f,0xac,0x04, 1u,0u, 0x00,0x0f,0xac,0x04,
        2u,0u, 0x00,0x0f,0xac,0x02, 0x00,0x0f,0xac,0x08, 0xbcu,0x00u,
        // RSNXE: H2E bit 5 (0x20)
        244u, 1u, 0x20u,
        // Apple Vendor IE (OUI 00:17:f2)
        221u, 9u, 0x00,0x17,0xf2, 0x06,0x01,0x01,0x03,0x01,0x00,
    };
    auto appleSec = parseApSecurity(appleHsTransitionIes, sizeof(appleHsTransitionIes));
    assert(appleSec.hasRsn && appleSec.hasAkmPsk && appleSec.hasAkmSae &&
           appleSec.mfpc && !appleSec.mfpr && appleSec.hasH2e && appleSec.hasAppleIe);
    uint8_t assocApple[256] = {};
    uint32_t alApple = buildAssocReqFrame(assocApple, sizeof(assocApple), staMac, apMac, ssid, 12u,
                                          true, true, 7u, kRsnCipherCcmp, true, kRsnAkmSae,
                                          true, true, true, false, true, 0x02u, 0x008cu);
    assert(alApple > 140u && alApple < 240u);
    bool foundAppleHsIe = false, foundRsn8c = false;
    for (uint32_t o = 28u; o + 2u <= alApple; ) {
        uint8_t tag = assocApple[o], elen = assocApple[o + 1u];
        assert(o + 2u + elen <= alApple);
        if (tag == 48u && elen == 26u) {
            assert(opd2515_wpa2::rdLe16(assocApple + o + 20u) == 0x008cu);
            foundRsn8c = true;
        }
        if (tag == 221u && elen == 11u &&
            assocApple[o + 2u] == 0x00u && assocApple[o + 3u] == 0x17u && assocApple[o + 4u] == 0xf2u &&
            assocApple[o + 5u] == 0x0bu && assocApple[o + 9u] == 0x02u) {
            foundAppleHsIe = true;
        }
        o += 2u + elen;
    }
    assert(foundAppleHsIe && foundRsn8c);
    uint8_t paSae[512] = {};
    assert(buildWmiPeerAssocCmd(paSae, sizeof(paSae), 0u, apMac, 13u, 0x0431u,
                                true, true, true, true, true, true, false, 0u, nullptr, kWmiAuthWpa3Sae) > 0u);
    assert(opd2515_wmi::rdLe32(paSae + 0x0acu) == kWmiAuthWpa3Sae);
    // Verify EAPOL M2 RSN IE echoes rsnCapOverride=0x008c byte-for-byte with AssocReq
    Wpa2Session trSess = {};
    uint8_t trPmk[32] = { 0x42u }, trSn[32] = { 0x24u };
    wpa2InitSession(&trSess, staMac, apMac, trPmk, trSn, kRsnCipherCcmp, kRsnAkmSae, true, true);
    trSess.rsnCapOverride = 0x008cu;
    uint8_t m1Tr[113] = {}, m2Tr[256] = {}, m2Scr[512] = {};
    memcpy(m1Tr + 0u, staMac, 6u);
    memcpy(m1Tr + 6u, apMac, 6u);
    m1Tr[12] = 0x88u; m1Tr[13] = 0x8eu;
    m1Tr[14] = 2u; m1Tr[15] = 3u; m1Tr[17] = 95u; m1Tr[18] = 2u;
    m1Tr[19] = 0x00u; m1Tr[20] = 0x88u; // SAE M1 (ver=0, Pairwise|Ack)
    EapolAction trAct = wpa2ProcessEapol(&trSess, m1Tr, sizeof(m1Tr), m2Tr, sizeof(m2Tr), m2Scr);
    assert(trAct.sendReply && trAct.replyLen == 113u + 28u + 3u);
    assert(m2Tr[113u] == 48u && m2Tr[114u] == 26u);
    assert(opd2515_wpa2::rdLe16(m2Tr + 113u + 20u) == 0x008cu);
    assert(m2Tr[113u + 28u] == 244u && m2Tr[113u + 29u] == 1u && m2Tr[113u + 30u] == 0x20u);
}

static void testWifiDiagAndVrmAgg() {
    // 1. Multi-client RPMh VRM max-aggregator (BT vs Wi-Fi shared rails: S2D_E0 / S4F_E0 / S4D_E0)
    OpdVrmAggregator agg = {};
    OpdVrmRailSlot *s2d = opd_vrm_agg_find_or_add(&agg, 0x40300u);
    assert(s2d != nullptr && agg.count == 1u);
    assert(opd_vrm_agg_find_or_add(&agg, 0x40300u) == s2d);
    OpdVrmClientVote prev = {};
    uint32_t effMv = 0u, effMode = 0u;
    uint8_t effEn = 0u;

    // BT votes 976 mV first
    assert(opd_vrm_agg_stage(s2d, 1u, 976u, 0u, 1, &prev, &effMv, &effMode, &effEn) == true);
    assert(effMv == 976u && effMode == 0u && effEn == 1u);
    opd_vrm_agg_commit(s2d, effMv, effMode, effEn);

    // Wi-Fi votes 864 mV after -> MUST stay at 976 mV and skip redundant HW write
    assert(opd_vrm_agg_stage(s2d, 0u, 864u, 0u, 1, &prev, &effMv, &effMode, &effEn) == false);
    assert(effMv == 976u && effEn == 1u);

    // Reverse order on S4F_E0: Wi-Fi 1256 mV first, then BT 1304 mV raises it
    OpdVrmRailSlot *s4f = opd_vrm_agg_find_or_add(&agg, 0x40500u);
    assert(opd_vrm_agg_stage(s4f, 0u, 1256u, 4u, 1, &prev, &effMv, &effMode, &effEn) == true);
    assert(effMv == 1256u && effMode == 4u && effEn == 1u);
    opd_vrm_agg_commit(s4f, effMv, effMode, effEn);
    assert(opd_vrm_agg_stage(s4f, 1u, 1304u, 7u, 1, &prev, &effMv, &effMode, &effEn) == true);
    assert(effMv == 1304u && effMode == 7u && effEn == 1u);
    // Simulate HW write failure -> rollback only BT slot, Wi-Fi stays intact
    opd_vrm_agg_rollback(s4f, 1u, &prev);
    opd_vrm_agg_compute(s4f, &effMv, &effMode, &effEn);
    assert(effMv == 1256u && effMode == 4u && effEn == 1u);

    // Commit BT 1304 mV, then BT disables -> Wi-Fi still holds 1256 mV enabled
    assert(opd_vrm_agg_stage(s4f, 1u, 1304u, 7u, 1, &prev, &effMv, &effMode, &effEn) == true);
    opd_vrm_agg_commit(s4f, effMv, effMode, effEn);
    assert(opd_vrm_agg_stage(s4f, 1u, 0u, 0u, 0, &prev, &effMv, &effMode, &effEn) == true);
    assert(effMv == 1256u && effMode == 4u && effEn == 1u);
    opd_vrm_agg_commit(s4f, effMv, effMode, effEn);
    // Wi-Fi disables -> now rail can disable
    assert(opd_vrm_agg_stage(s4f, 0u, 0u, 0u, 0, &prev, &effMv, &effMode, &effEn) == true);
    assert(effEn == 0u);

    // 2. Diag ring wraparound, SSID sanitization & stage names
    OpdWifiDiagRing ring = {};
    assert(std::strcmp(opd_wifi_diag_stage_name(OPD_JSTG_OK), "OK") == 0);
    assert(std::strcmp(opd_wifi_diag_stage_name(OPD_JSTG_EAPOL_TO), "EAPOL_TO") == 0);
    assert(std::strcmp(opd_wifi_diag_stage_name(OPD_JSTG_KEY_INSTALL), "KEY_INST") == 0);
    const char *badSsid = "ZTE_'8AFEC2\"\x01\\";
    for (uint32_t i = 0; i < 12u; ++i) {
        opd_wifi_diag_push(&ring, static_cast<uint8_t>((i == 11u) ? OPD_JSTG_AUTH : OPD_JSTG_OK),
                           static_cast<uint16_t>(i), 5300u, 2u, 1u, 1u,
                           reinterpret_cast<const uint8_t *>(badSsid),
                           static_cast<uint8_t>(std::strlen(badSsid)));
    }
    assert(ring.nextSeq == 12u);
    const OpdWifiJoinEvent &latest = ring.entries[(12u - 1u) % OPD_WIFI_DIAG_HIST_CAP];
    assert(latest.seq == 12u && latest.stage == OPD_JSTG_AUTH && latest.status == 11u);
    assert(std::strcmp(latest.ssid, "ZTE_?8AFEC2???") == 0);

    // 3. Scan-guard watchdog & join generation tracker
    assert(!opd_scan_guard_expired(0u, 1000u, 50000u, 15000u));
    assert(!opd_scan_guard_expired(1u, 1000u, 15999u, 15000u));
    assert(opd_scan_guard_expired(1u, 1000u, 16000u, 15000u));
    assert(!opd_scan_guard_expired(1u, 20000u, 19000u, 15000u)); // wrap/clock skew safe

    OpdJoinGenTracker jt = {};
    uint32_t g1 = opd_join_gen_begin(&jt);
    uint32_t g2 = opd_join_gen_begin(&jt);
    assert(g1 != 0u && g2 != g1);
    assert(!opd_join_gen_complete(&jt, g1)); // stale completion rejected!
    assert(jt.pending == true);
    assert(opd_join_gen_complete(&jt, g2));  // matching completion accepted
    assert(!opd_join_gen_complete(&jt, g2)); // duplicate rejected
    uint32_t g3 = opd_join_gen_begin(&jt);
    assert(opd_join_gen_cancel(&jt) == true);
    assert(!opd_join_gen_complete(&jt, g3));

    // 4. WMM / STA PS / STA Keepalive / DBGLOG_CFG wire builders (stock seq 971, 1429-1437, .ko)
    {
        using namespace opd2515_wmi;
        uint8_t wmm[124] = {};
        assert(buildWmiVdevSetWmmParamsCmd(wmm, 0u) == 124u);
        assert(rdLe32(wmm + 0x00u) == 0x00c70078u && rdLe32(wmm + 0x04u) == 0u);
        const uint32_t wantTxop[4] = { 0u, 0u, 0x5eu, 0x2fu };
        for (uint32_t ac = 0u; ac < 4u; ++ac) {
            const uint32_t off = 0x08u + ac * 0x1cu;
            assert(rdLe32(wmm + off + 0x00u) == 0x00c70018u);
            assert(rdLe32(wmm + off + 0x04u) == 3u && rdLe32(wmm + off + 0x08u) == 7u && rdLe32(wmm + off + 0x0cu) == 2u);
            assert(rdLe32(wmm + off + 0x10u) == wantTxop[ac]);
            assert(rdLe32(wmm + off + 0x14u) == 0u && rdLe32(wmm + off + 0x18u) == 0u);
        }
        assert(rdLe32(wmm + 0x78u) == 0u);

        uint8_t psP[16] = {}, psM[12] = {};
        assert(buildWmiStaPsParamCmd(psP, 0u, 3u, 0xc8u) == 16u);
        assert(rdLe32(psP + 0u) == 0x006d000cu && rdLe32(psP + 4u) == 0u &&
               rdLe32(psP + 8u) == 3u && rdLe32(psP + 12u) == 0xc8u);
        assert(buildWmiStaPsModeCmd(psM, 0u, 1u) == 12u);
        assert(rdLe32(psM + 0u) == 0x006c0008u && rdLe32(psM + 4u) == 0u && rdLe32(psM + 8u) == 1u);

        uint8_t ka[40] = {};
        assert(buildWmiStaKeepaliveCmd(ka, 0u, 1u, 30u) == 40u);
        assert(rdLe32(ka + 0x00u) == 0x007f0010u && rdLe32(ka + 0x04u) == 0u &&
               rdLe32(ka + 0x08u) == 1u && rdLe32(ka + 0x0cu) == 1u && rdLe32(ka + 0x10u) == 30u &&
               rdLe32(ka + 0x14u) == 0x00800010u);
        assert(buildWmiStaKeepaliveCmd(ka, 0u, 99u, 0u) == 40u);
        assert(rdLe32(ka + 0x08u) == 0u && rdLe32(ka + 0x0cu) == 1u && rdLe32(ka + 0x10u) == 0u);

        uint8_t dbg[0x50] = {};
        const uint32_t bm[2] = { 0xffffffffu, 0x1fu };
        assert(buildWmiDbglogCfgCmd(dbg, 5u, 0u, bm, 2u) == 0x50u);
        assert(rdLe32(dbg + 0x00u) == 0x00be0008u && rdLe32(dbg + 0x04u) == 5u && rdLe32(dbg + 0x08u) == 0u);
        assert(rdLe32(dbg + 0x0cu) == 0x00100040u && rdLe32(dbg + 0x10u) == 0xffffffffu && rdLe32(dbg + 0x14u) == 0x1fu);
        assert(rdLe32(dbg + 0x18u) == 0u && rdLe32(dbg + 0x4cu) == 0u);
    }
    // WMI_OFFCHAN_DATA_TX_COMPLETION_EVENTID (0x7009) + AWDL txmode selector (Bug #4)
    {
        uint8_t ev[0x10u] = {};
        wrLe32(ev + 0x00u, makeTlvHdr(0x0282u, 0x0cu));
        wrLe32(ev + 0x04u, 0x4000u | (7u << 5) | 19u);
        wrLe32(ev + 0x08u, 0u);
        wrLe32(ev + 0x0cu, 1u);
        WmiOffchanDataTxComp oc = parseWmiOffchanDataTxComp(ev, sizeof(ev));
        assert(oc.valid && oc.descId == (0x4000u | (7u << 5) | 19u) && (oc.descId & 31u) == 19u);
        assert(oc.status == 0u && oc.pdevId == 1u);
        assert(!parseWmiOffchanDataTxComp(ev, 8u).valid);

        assert(awdlSelectDataTxOffchan(0u, true));   // auto + MCC -> OFFCHAN 0x7009
        assert(!awdlSelectDataTxOffchan(0u, false)); // auto + same-ch -> TCL RAW
        assert(awdlSelectDataTxOffchan(1u, false));  // force OFFCHAN
        assert(!awdlSelectDataTxOffchan(2u, true));  // force TCL
    }
}

static void testJoinBssSelection() {
    constexpr uint64_t now = 400000;
    assert(bssIsFresh(now, now - 60000));
    assert(!bssIsFresh(now, now - 60001));
    assert(!bssIsFresh(100, 0));
    assert(!bssIsFresh(now, now + 1, UINT64_MAX));

    const uint8_t ssid[] = {'a', 0, 'p'};
    const uint8_t target[] = {0x02, 1, 2, 3, 4, 5};
    Opd2515WifiBss aps[2] = {};
    auto &b = aps[0];
    auto &a = aps[1];
    memcpy(a.ssid, ssid, sizeof(ssid));
    a.ssidLen = sizeof(ssid);
    memcpy(a.bssid, target, sizeof(target));
    a.freqMhz = 2417;
    a.rssiDbm = -87;
    a.lastSeenMs = now - 100;
    b = a;
    b.bssid[5]++;
    b.freqMhz = 5240;
    b.rssiDbm = -82;
    b.lastSeenMs = now - 358000;

    // 26C5035r JOIN trace: the 358 s old 5 GHz BSS must lose to a fresh, weaker AP.
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 1);
    b.lastSeenMs = now;
    b.rssiDbm = -55;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == 1);
    assert(selectJoinBss(aps, 1, ssid, sizeof(ssid), target, now) == -1);
    a.lastSeenMs = now - 60001;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == -1);
    b.lastSeenMs = now - 60001;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == -1);

    // A directed scan refreshes the target with a hidden beacon. Only a pinned JOIN can use it.
    a.lastSeenMs = now;
    a.ssidLen = 0;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == 1);
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == -1);
    a.ssidLen = 1;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == -1);
    a.ssidLen = sizeof(ssid);
    a.ssid[2] = 'x'; // Mismatch after an embedded NUL.
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), target, now) == -1);
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == -1);

    // Equal scores (-72 + 25 vs -47) favor the newer BSS regardless of cache order.
    a.ssid[2] = 'p';
    a.rssiDbm = -47;
    b.freqMhz = 5000;
    b.rssiDbm = -72;
    b.lastSeenMs = now - 1;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 1);
    a.lastSeenMs = now - 60000;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 0);
    b.freqMhz = 4999;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 1);
    b.freqMhz = 5240;
    b.rssiDbm = -73;
    a.rssiDbm = -50;
    assert(selectJoinBss(aps, 2, ssid, sizeof(ssid), nullptr, now) == 1);
}

static void testScanCacheRefresh() {
    static_assert(kEvScanDone == 10 && kEvScanCacheUpdated == 15, "26C5035r event codes");
    ScanCacheRefresh r = {};
    r.noteBss(); // unrelated beacon outside a sweep
    assert(!r.finish(1, true));
    r.begin(1);
    assert(!r.finish(1, true)); // no BSS refreshed
    r.begin(2);
    r.noteBss();
    r.noteBss(); // same BSS or several BSS, one event
    assert(!r.finish(1, true)); // stale completion
    assert(r.finish(2, true));
    assert(!r.finish(2, true));
    r.begin(3);
    r.noteBss();
    assert(!r.finish(3, false));
    assert(!r.finish(3, true));
    r.begin(4);
    r.noteBss();
    r.cancel(); // power off, abort, timeout or recovery
    r.noteBss();
    assert(!r.finish(4, true));
    r.begin(5);
    r.noteBss();
    r.begin(6);
    assert(!r.finish(6, true));
}

static void testScanCoverage() {
    ScanCoverage h = {};
    const uint32_t ch1[] = {2412};
    const uint32_t ch11[] = {2462};
    const uint32_t pair[] = {2462, 2412};
    const uint32_t lowBand[] = {2412, 2437, 2462};
    const uint32_t high[] = {5180, 5805};
    const uint32_t unknown[] = {9999};
    h.begin(ch1, 1, true);
    assert(!h.covers(ch1, 1, 101)); // queued or in progress
    h.finish(true, 105);
    assert(h.covers(ch1, 1, 106));
    assert(!h.covers(ch11, 1, 106)); // same band is not enough
    assert(!h.covers(pair, 2, 106));
    assert(!h.covers(nullptr, 0, 106)); // wildcard full sweep
    h.begin(ch11, 1, false); // directed probe or passive
    h.finish(true, 107);
    assert(!h.covers(ch11, 1, 108));
    h.begin(ch11, 1, true);
    h.finish(false, 109); // WMI failure, cancellation, timeout
    h.finish(true, 110);  // late completion cannot resurrect the cancelled sweep
    assert(!h.covers(ch11, 1, 111));
    h.begin(ch11, 1, true);
    h.finish(true, 112);
    assert(h.covers(pair, 2, 113));
    assert(!h.covers(lowBand, 3, 113));
    assert(!h.covers(high, 2, 113));
    assert(!h.covers(ch11, 1, 111)); // clock went backwards
    assert(h.covers(pair, 2, 20104));
    assert(!h.covers(pair, 2, 20105));
    assert(h.covers(ch11, 1, 20105));
    h.begin(kDefaultScanFreqs, kDefaultScanFreqCount, true);
    h.clear(); // power off or cache invalidated during scan
    h.finish(true, 21000);
    assert(!h.covers(ch11, 1, 21001));
    h.begin(kDefaultScanFreqs, kDefaultScanFreqCount, true);
    h.finish(true, 22000);
    assert(h.covers(nullptr, 0, 22001));
    assert(h.covers(lowBand, 3, 22001) && h.covers(high, 2, 22001));
    assert(!h.covers(unknown, 1, 22001));
    assert(!h.covers(nullptr, 1, 22001));
    assert(!h.covers(ch1, kScanMaxFreqs + 1, 22001));
    h.clear();
    assert(!h.covers(nullptr, 0, 22001));
}

static void testBssPrimaryChannelAndBleed() {
    // 1. Issue #53 exact vector: 5 GHz 80 MHz AP on primary ch 36 (5180 MHz, IE 61 only, no IE 3)
    //    heard while scanning adjacent ch 48 (rxFreqMhz = 5240).
    const uint8_t iesHtOnlyCh36[] = {
        0u, 6u, 'T', 'e', 's', 't', '5', 'G',
        61u, 22u, 36u, 0x05u, 0x04u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    const BssChannelInfo c53 = resolveBssChannelFromIes(iesHtOnlyCh36, sizeof(iesHtOnlyCh36), 5240u);
    assert(c53.primaryFreqMhz == 5180u && c53.primaryChan == 36u);
    assert(c53.dsChan == 0u && c53.htPrimaryChan == 36u && c53.fromIe && c53.offChannelBleed);

    // Minimal 1-byte IE 61 (len >= 1) also resolves cleanly
    const uint8_t iesHtMinCh36[] = { 61u, 1u, 36u };
    const BssChannelInfo c53Min = resolveBssChannelFromIes(iesHtMinCh36, sizeof(iesHtMinCh36), 5240u);
    assert(c53Min.primaryFreqMhz == 5180u && c53Min.primaryChan == 36u && c53Min.fromIe && c53Min.offChannelBleed);

    // 2. 5 GHz Beacon with IE 3 (DS Parameter Set = 36) received at rxFreqMhz = 5240 -> 5180 / 36 (NOT 5240!)
    const uint8_t iesDsCh36[] = { 0u, 4u, 'A', 'P', '5', 'G', 3u, 1u, 36u };
    const BssChannelInfo cDs5g = resolveBssChannelFromIes(iesDsCh36, sizeof(iesDsCh36), 5240u);
    assert(cDs5g.primaryFreqMhz == 5180u && cDs5g.primaryChan == 36u);
    assert(cDs5g.dsChan == 36u && cDs5g.fromIe && cDs5g.offChannelBleed);

    // 3. On-channel Beacon (5180, primary=36, rssi=-21) followed by off-channel bleed (5240, primary=36, rssi=-65)
    //    MUST preserve freqMhz=5180, channel=36, on-channel rssi=-21, and existing IE blob!
    const BssChannelInfo cOn = resolveBssChannelFromIes(iesHtOnlyCh36, sizeof(iesHtOnlyCh36), 5180u);
    assert(cOn.primaryFreqMhz == 5180u && cOn.primaryChan == 36u && cOn.fromIe && !cOn.offChannelBleed);

    uint16_t bssFreq = 0u, bssIeLen = 0u;
    uint8_t  bssChan = 0u;
    int16_t  bssRssi = -105;
    uint64_t bssLastSeen = 0u;
    auto applyMockBss = [&](const BssChannelInfo &ch, int16_t rxRssi, uint16_t rxIeLen, uint64_t nowMs) {
        const BssCacheUpdateDecision d = evaluateBssCacheUpdate(bssFreq, bssLastSeen, bssIeLen, ch, nowMs);
        if (d.acceptFreq) {
            bssFreq = ch.primaryFreqMhz;
            if (ch.primaryChan) bssChan = ch.primaryChan;
        }
        if (d.acceptRssi) {
            bssRssi = rxRssi;
            bssLastSeen = nowMs;
        }
        if (d.acceptIe) bssIeLen = rxIeLen;
        return d;
    };

    const BssCacheUpdateDecision d1 = applyMockBss(cOn, -21, 120u, 10000ULL);
    assert(d1.acceptFreq && d1.acceptRssi && d1.acceptIe && !d1.channelChanged && !d1.suppressedBleed);
    assert(bssFreq == 5180u && bssChan == 36u && bssRssi == -21 && bssLastSeen == 10000ULL && bssIeLen == 120u);

    const BssCacheUpdateDecision d2 = applyMockBss(c53, -65, 160u, 10050ULL);
    assert(!d2.acceptFreq && !d2.acceptRssi && !d2.acceptIe && !d2.channelChanged && d2.suppressedBleed);
    assert(bssFreq == 5180u && bssChan == 36u && bssRssi == -21 && bssLastSeen == 10000ULL && bssIeLen == 120u);

    // 3b. Brand-new BSS entry only heard via off-channel bleed still gets created with CORRECTED primaryFreqMhz=5180!
    const BssCacheUpdateDecision dNewBleed = evaluateBssCacheUpdate(0u, 0ULL, 0u, c53, 10050ULL);
    assert(dNewBleed.acceptFreq && dNewBleed.acceptRssi && dNewBleed.acceptIe && !dNewBleed.suppressedBleed);

    // 3c. Stale BSS entry (> 60s old) allows off-channel bleed refresh with corrected primaryFreqMhz=5180
    const BssCacheUpdateDecision dStaleBleed =
        evaluateBssCacheUpdate(5180u, 10000ULL, 120u, c53, 10000ULL + kBssFreshWindowMs + 1ULL);
    assert(dStaleBleed.acceptFreq && dStaleBleed.acceptRssi && dStaleBleed.acceptIe && !dStaleBleed.suppressedBleed);

    // 4. AP channel switch: previously on 5180 (ch 36), now declares IE 61 primary=48 on rxFreqMhz=5240
    const uint8_t iesHtCh48[] = { 61u, 22u, 48u, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0 };
    const BssChannelInfo cSw = resolveBssChannelFromIes(iesHtCh48, sizeof(iesHtCh48), 5240u);
    assert(cSw.primaryFreqMhz == 5240u && cSw.primaryChan == 48u && cSw.fromIe && !cSw.offChannelBleed);
    const BssCacheUpdateDecision dSw = applyMockBss(cSw, -26, 96u, 15000ULL);
    assert(dSw.acceptFreq && dSw.acceptRssi && dSw.acceptIe && dSw.channelChanged && !dSw.suppressedBleed);
    assert(bssFreq == 5240u && bssChan == 48u && bssRssi == -26 && bssLastSeen == 15000ULL && bssIeLen == 96u);

    // 4b. AP channel switch heard via off-channel bleed (was 5240/48, now declares IE 61 primary=36 heard on 5220)
    const BssChannelInfo cSwBleed = resolveBssChannelFromIes(iesHtOnlyCh36, sizeof(iesHtOnlyCh36), 5220u);
    assert(cSwBleed.primaryFreqMhz == 5180u && cSwBleed.primaryChan == 36u && cSwBleed.offChannelBleed);
    const BssCacheUpdateDecision dSwBleed = applyMockBss(cSwBleed, -58, 110u, 16000ULL);
    assert(dSwBleed.acceptFreq && dSwBleed.acceptRssi && dSwBleed.acceptIe && dSwBleed.channelChanged && !dSwBleed.suppressedBleed);
    assert(bssFreq == 5180u && bssChan == 36u && bssRssi == -58);

    // 5. 2.4 GHz bleed: AP on ch 6 (2437 MHz, IE 3 = 6) heard on ch 7 (2442 MHz) -> resolves 2437 / 6
    const uint8_t ies2gCh6[] = { 3u, 1u, 6u };
    const BssChannelInfo c2g = resolveBssChannelFromIes(ies2gCh6, sizeof(ies2gCh6), 2442u);
    assert(c2g.primaryFreqMhz == 2437u && c2g.primaryChan == 6u && c2g.fromIe && c2g.offChannelBleed);

    // 2.4 GHz ch 14 (2484 MHz) heard on ch 13 (2472 MHz)
    const uint8_t ies2gCh14[] = { 3u, 1u, 14u };
    const BssChannelInfo c2g14 = resolveBssChannelFromIes(ies2gCh14, sizeof(ies2gCh14), 2472u);
    assert(c2g14.primaryFreqMhz == 2484u && c2g14.primaryChan == 14u && c2g14.fromIe && c2g14.offChannelBleed);

    // Dual IE preference: valid IE 3 takes precedence over IE 61 on 2.4 GHz
    const uint8_t iesDual2g[] = { 3u, 1u, 6u, 61u, 1u, 11u };
    const BssChannelInfo cDual2g = resolveBssChannelFromIes(iesDual2g, sizeof(iesDual2g), 2442u);
    assert(cDual2g.primaryFreqMhz == 2437u && cDual2g.primaryChan == 6u && cDual2g.fromIe && cDual2g.offChannelBleed);

    // 6. Bogus / corrupt / cross-band / truncated IE channels safely fall back to rxFreqMhz
    const uint8_t iesBogus0[] = { 3u, 1u, 0u };
    const BssChannelInfo cB0 = resolveBssChannelFromIes(iesBogus0, sizeof(iesBogus0), 5240u);
    assert(cB0.primaryFreqMhz == 5240u && cB0.primaryChan == 48u && !cB0.fromIe && !cB0.offChannelBleed);

    const uint8_t iesBogus255[] = { 61u, 1u, 255u };
    const BssChannelInfo cB255 = resolveBssChannelFromIes(iesBogus255, sizeof(iesBogus255), 5240u);
    assert(cB255.primaryFreqMhz == 5240u && cB255.primaryChan == 48u && !cB255.fromIe && !cB255.offChannelBleed);

    // Cross-band: 2.4 GHz ch 6 inside a 5 GHz RX frame must be ignored
    const BssChannelInfo cCross5g = resolveBssChannelFromIes(ies2gCh6, sizeof(ies2gCh6), 5240u);
    assert(cCross5g.primaryFreqMhz == 5240u && cCross5g.primaryChan == 48u && !cCross5g.fromIe && !cCross5g.offChannelBleed);

    // Cross-band: 5 GHz ch 36 inside a 2.4 GHz RX frame must be ignored
    const BssChannelInfo cCross2g = resolveBssChannelFromIes(iesHtMinCh36, sizeof(iesHtMinCh36), 2437u);
    assert(cCross2g.primaryFreqMhz == 2437u && cCross2g.primaryChan == 6u && !cCross2g.fromIe && !cCross2g.offChannelBleed);

    // Bogus IE 3 (2.4 GHz ch 6) + valid IE 61 (5 GHz ch 36) on 5240 -> falls through to valid IE 61!
    const uint8_t iesBogusDsValidHt[] = { 3u, 1u, 6u, 61u, 1u, 36u };
    const BssChannelInfo cFallHt = resolveBssChannelFromIes(iesBogusDsValidHt, sizeof(iesBogusDsValidHt), 5240u);
    assert(cFallHt.primaryFreqMhz == 5180u && cFallHt.primaryChan == 36u && cFallHt.fromIe && cFallHt.offChannelBleed);

    // Non-primary 5 GHz channels (e.g. VHT80 center ch 42, radar gap ch 70, invalid ch 150) rejected
    for (uint8_t bad5g : { uint8_t(38u), uint8_t(42u), uint8_t(70u), uint8_t(150u), uint8_t(155u) }) {
        const uint8_t iesBad5g[] = { 61u, 1u, bad5g };
        const BssChannelInfo cBad = resolveBssChannelFromIes(iesBad5g, sizeof(iesBad5g), 5745u);
        assert(cBad.primaryFreqMhz == 5745u && cBad.primaryChan == 149u && !cBad.fromIe && !cBad.offChannelBleed);
    }

    // Valid 5 GHz primary channel boundaries across UNII-1/2A/2C/3/4
    assert(isValid5gPrimaryChan(36u) && isValid5gPrimaryChan(64u));
    assert(isValid5gPrimaryChan(100u) && isValid5gPrimaryChan(144u));
    assert(isValid5gPrimaryChan(149u) && isValid5gPrimaryChan(165u) && isValid5gPrimaryChan(177u));

    // Truncated / empty / null IEs safely fall back without OOB read
    const uint8_t iesTrunc[] = { 61u, 22u, 36u };
    const BssChannelInfo cTr = resolveBssChannelFromIes(iesTrunc, sizeof(iesTrunc), 5240u);
    assert(cTr.primaryFreqMhz == 5240u && cTr.primaryChan == 48u && !cTr.fromIe && !cTr.offChannelBleed);
    const BssChannelInfo cNull = resolveBssChannelFromIes(nullptr, 0u, 5240u);
    assert(cNull.primaryFreqMhz == 5240u && cNull.primaryChan == 48u && !cNull.fromIe && !cNull.offChannelBleed);

    // 7. 6 GHz RX frames (5955..7115 MHz) preserve rxFreqMhz cleanly even if IE 3/61 appears
    const BssChannelInfo c6g1 = resolveBssChannelFromIes(iesHtMinCh36, sizeof(iesHtMinCh36), 5955u);
    assert(c6g1.primaryFreqMhz == 5955u && c6g1.primaryChan == 1u && !c6g1.fromIe && !c6g1.offChannelBleed);
    const BssChannelInfo c6g37 = resolveBssChannelFromIes(iesDsCh36, sizeof(iesDsCh36), 6135u);
    assert(c6g37.primaryFreqMhz == 6135u && c6g37.primaryChan == 37u && !c6g37.fromIe && !c6g37.offChannelBleed);
    const BssChannelInfo c6g233 = resolveBssChannelFromIes(nullptr, 0u, 7115u);
    assert(c6g233.primaryFreqMhz == 7115u && c6g233.primaryChan == 233u && !c6g233.fromIe && !c6g233.offChannelBleed);
}

int main() {
    testJoinBssSelection();
    testScanCacheRefresh();
    testScanCoverage();
    testBssPrimaryChannelAndBleed();
    testCeHtcWmiWire();
    testDpAndHttCodecs();
    testWpa2And80211Loopback();
    testApple80211Abi();
    testHttAddbaAndReoCmd();
    testWpa3Interop();
    testWpa3SaePmfAndHe160();
    testWifiDiagAndVrmAgg();
    std::printf("PASS: real-source Mac host suite (CE/HTC/WMI 13 cmds + DP/HTT + REO-ADDBA + WPA2/WPA3-SAE/PMF + HE160 + Apple80211 26C5035r) 100%% GREEN!\n");
    return 0;
}
