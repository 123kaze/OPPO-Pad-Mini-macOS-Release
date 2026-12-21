#!/usr/bin/env python3
"""Parse binary ringbuf output from opd2515_ebpf_trace into unified JSONL + summary.

Output schema (one JSON object per line in stock_trace.jsonl):
  seq, ts_ns, rel_ms, dur_ns, subsys, kind, dir, id, id_hex, name,
  len, cap_len, truncated, ret, pid, tid, comm, meta, tlvs, payload_hex
"""
import argparse
import json
import struct
import sys
from pathlib import Path

OPD_TRACE_MAGIC = 0x4F504454
HDR_FMT = "<IHHQIIIIIIiQQQ16s"
# Wait: struct opd_ev_hdr is:
#   u32 magic; u16 ev_type; u16 flags; u64 ts_ns;
#   u32 pid; u32 tid; u32 id; u32 orig_len; u32 cap_len; s32 ret;
#   u64 arg0; u64 arg1; u64 arg2; char comm[16];
HDR_STRUCT = struct.Struct("<IHHQIIIIIiQQQ16s")
assert HDR_STRUCT.size == 80, f"Expected 80-byte header, got {HDR_STRUCT.size}"

EV_WMI_TX        = 1
EV_WMI_TX_RET    = 2
EV_WMI_RX        = 3
EV_QMI_TX        = 4
EV_QMI_TX_RET    = 5
EV_QMI_RX_IND    = 6
EV_QMI_RX_DEC    = 7
EV_ICNSS_SMP2P   = 8
EV_ICNSS_SMP2P_R = 9
EV_ICNSS_POWER   = 10
EV_BT_HCI_TX     = 20
EV_BT_HCI_RX     = 21
EV_POWER_RPMH    = 30
EV_POWER_CLK     = 31
EV_POWER_REG     = 32
EV_CUSTOM_ENTER  = 40
EV_CUSTOM_EXIT   = 41

FLAG_TRUNCATED = 1 << 0
FLAG_HAS_RET   = 1 << 1

# Exact WCN7750 / QCA CLD3 WMI Command IDs (aligned with Opd2515WifiProto.h)
WMI_CMD_NAMES = {
    0x00000001: "WMI_INIT_CMD",
    0x00003001: "WMI_START_SCAN_CMD",
    0x00003002: "WMI_STOP_SCAN_CMD",
    0x00003003: "WMI_SCAN_CHAN_LIST_CMD",
    0x00003004: "WMI_SCAN_SCH_PRIO_TBL_CMD",
    0x00003005: "WMI_SCAN_UPDATE_REQUEST_CMD",
    0x00003006: "WMI_SCAN_PROB_REQ_OUI_CMD",
    0x00003007: "WMI_SCAN_ADAPTIVE_DWELL_CONFIG_CMD",
    0x00004001: "WMI_PDEV_SET_REGDOMAIN_CMD",
    0x00004002: "WMI_PDEV_SET_CHANNEL_CMD",
    0x00004003: "WMI_PDEV_SET_PARAM_CMD",
    0x00004004: "WMI_PDEV_PKTLOG_ENABLE_CMD",
    0x00004005: "WMI_PDEV_PKTLOG_DISABLE_CMD",
    0x00004006: "WMI_PDEV_SET_WMM_PARAMS_CMD",
    0x00004007: "WMI_PDEV_SET_HT_CAP_IE_CMD",
    0x00004008: "WMI_PDEV_SET_VHT_CAP_IE_CMD",
    0x00004009: "WMI_PDEV_SET_DSCP_TID_MAP_CMD",
    0x0000400a: "WMI_PDEV_SET_QUIET_MODE_CMD",
    0x0000400b: "WMI_PDEV_GREEN_AP_PS_ENABLE_CMD",
    0x0000400c: "WMI_PDEV_GET_TPC_CONFIG_CMD",
    0x0000400d: "WMI_PDEV_SET_BASE_MACADDR_CMD",
    0x0000400e: "WMI_PDEV_DUMP_CMD",
    0x0000400f: "WMI_PDEV_SET_LED_CONFIG_CMD",
    0x00004010: "WMI_PDEV_GET_TEMPERATURE_CMD",
    0x00004011: "WMI_PDEV_SET_LED_FLASHING_CMD",
    0x00004012: "WMI_PDEV_SMART_ANT_ENABLE_CMD",
    0x00004018: "WMI_PDEV_SET_PCL_CMD",
    0x00004019: "WMI_PDEV_SET_HW_MODE_CMD_OLD",
    0x0000401a: "WMI_PDEV_SET_MAC_CONFIG_CMD",
    0x0000401b: "WMI_PDEV_SET_ANTENNA_SWITCH_TABLE_CMD",
    0x0000401c: "WMI_PDEV_SET_CTL_TABLE_CMD",
    0x0000401d: "WMI_PDEV_SET_MIMOGAIN_TABLE_CMD",
    0x0000401e: "WMI_PDEV_SET_HW_MODE_CMD",
    0x0000401f: "WMI_PDEV_SET_ANTENNA_DIVERSITY_CMD",
    0x00004020: "WMI_PDEV_SET_ANTENNA_MODE_CMD",
    0x00004023: "WMI_PDEV_SET_BIOS_SAR_TABLE_CMD",
    0x00004024: "WMI_PDEV_SET_BIOS_GEO_TABLE_CMD",
    0x00004025: "WMI_PDEV_SET_REORDER_TIMEOUT_VAL_CMD",
    0x00004027: "WMI_PDEV_SET_MIRACAST_CONFIG_CMD",
    0x0000402d: "WMI_PDEV_SET_BIOS_INTERFACE_CMD",
    0x00004031: "WMI_PDEV_MULTIPLE_VDEV_RESTART_CMD",
    0x00005001: "WMI_VDEV_CREATE_CMD",
    0x00005002: "WMI_VDEV_DELETE_CMD",
    0x00005003: "WMI_VDEV_START_REQUEST_CMD",
    0x00005004: "WMI_VDEV_RESTART_REQUEST_CMD",
    0x00005005: "WMI_VDEV_UP_CMD",
    0x00005006: "WMI_VDEV_STOP_CMD",
    0x00005007: "WMI_VDEV_DOWN_CMD",
    0x00005008: "WMI_VDEV_SET_PARAM_CMD",
    0x00005009: "WMI_VDEV_INSTALL_KEY_CMD",
    0x0000500a: "WMI_VDEV_WNM_SLEEPMODE_CMD",
    0x0000500b: "WMI_VDEV_WMM_ADDTS_CMD",
    0x0000500c: "WMI_VDEV_WMM_DELTS_CMD",
    0x0000500d: "WMI_VDEV_SET_WMM_PARAMS_CMD",
    0x0000500e: "WMI_VDEV_SET_GTX_PARAMS_CMD",
    0x00005012: "WMI_VDEV_SET_IE_CMD",
    0x00005013: "WMI_VDEV_SET_CUSTOM_AGGR_SIZE_CMD",
    0x00005014: "WMI_VDEV_SET_ARP_STAT_CMD",
    0x00005015: "WMI_VDEV_GET_ARP_STAT_CMD",
    0x00005016: "WMI_VDEV_GET_TX_POWER_CMD",
    0x0000501b: "WMI_VDEV_SET_QUIET_MODE_CMD",
    0x0000501e: "WMI_VDEV_SET_PCL_CMD",
    0x00005024: "WMI_VDEV_SET_CUSTOM_SW_RETRY_TH_CMD",
    0x00005029: "WMI_VDEV_DELETE_ALL_PEER_CMD",
    0x00006001: "WMI_PEER_CREATE_CMD",
    0x00006002: "WMI_PEER_DELETE_CMD",
    0x00006003: "WMI_PEER_FLUSH_TIDS_CMD",
    0x00006004: "WMI_PEER_SET_PARAM_CMD",
    0x00006005: "WMI_PEER_ASSOC_CMD",
    0x00006006: "WMI_PEER_ADD_WDS_ENTRY_CMD",
    0x0000600b: "WMI_PEER_SET_DEFAULT_ROUTING_CMD",
    0x0000600c: "WMI_PEER_REMOVE_WEP_KEY_CMD",
    0x00007001: "WMI_MGMT_TX_CMD",
    0x00007008: "WMI_MGMT_TX_SEND_CMD",
    0x00008001: "WMI_PDEV_SEND_BCN_CMD",
    0x00009001: "WMI_STA_POWERSAVE_MODE_CMD",
    0x00009002: "WMI_STA_POWERSAVE_PARAM_CMD",
    0x00009003: "WMI_STA_MIMO_PS_MODE_CMD",
    0x0000a001: "WMI_PDEV_SET_MIMOPS_CMD",
    0x0000b001: "WMI_SET_DHCP_SERVER_OFFLOAD_CMD",
    0x0000b003: "WMI_SET_ARP_NS_OFFLOAD_CMD",
    0x0000c001: "WMI_ROAM_SCAN_MODE_CMD",
    0x0000c002: "WMI_ROAM_SCAN_RSSI_THRESHOLD_CMD",
    0x0000c003: "WMI_ROAM_SCAN_PERIOD_CMD",
    0x0000c004: "WMI_ROAM_SCAN_RSSI_CHANGE_THRESHOLD_CMD",
    0x0000c005: "WMI_ROAM_AP_PROFILE_CMD",
    0x0000c006: "WMI_ROAM_CHAN_LIST_CMD",
    0x0000c00a: "WMI_ROAM_FILTER_CMD",
    0x0000c00b: "WMI_ROAM_SUBNET_CHANGE_CONFIG_CMD",
    0x0000d001: "WMI_OFL_SCAN_ADD_AP_PROFILE_CMD",
    0x00010001: "WMI_STA_SMPS_FORCE_MODE_CMD",
    0x00010002: "WMI_STA_SMPS_PARAM_CMD",
    0x00011001: "WMI_VDEV_SET_WMM_PARAMS_LEGACY",
    0x00012001: "WMI_FWTEST_VDEV_MCC_SET_TBTT_MODE_CMD",
    0x00013001: "WMI_WOW_ENABLE_CMD",
    0x00013002: "WMI_WOW_ADD_WAKE_PATTERN_CMD",
    0x00013003: "WMI_WOW_DEL_WAKE_PATTERN_CMD",
    0x00013004: "WMI_WOW_ENABLE_DISABLE_WAKE_EVENT_CMD",
    0x00013005: "WMI_WOW_HOSTWAKEUP_FROM_SLEEP_CMD",
    0x00013006: "WMI_WOW_IOAC_ADD_KEEPALIVE_CMD",
    0x00013011: "WMI_WOW_UDP_SVC_OFLD_CMD",
    0x00013013: "WMI_WOW_SET_ACTION_WAKE_UP_CMD",
    0x00014001: "WMI_RTT_MEASREQ_CMD",
    0x00015001: "WMI_SPECTRAL_SCAN_CONF_CMD",
    0x00016001: "WMI_REQUEST_STATS_CMD",
    0x00016002: "WMI_MCC_SCHED_TRAFFIC_STATS_CMD",
    0x00016003: "WMI_REQUEST_STATS_EXT_CMD",
    0x00016004: "WMI_REQUEST_LINK_STATS_CMD",
    0x00016005: "WMI_START_LINK_STATS_CMD",
    0x00016006: "WMI_CLEAR_LINK_STATS_CMD",
    0x00016007: "WMI_GET_FW_MEM_DUMP_CMD",
    0x0001600b: "WMI_REQUEST_RCPI_CMD",
    0x0001600c: "WMI_REQUEST_PEER_STATS_INFO_CMD",
    0x0001600e: "WMI_REQUEST_RADIO_CHAN_STATS_CMD",
    0x0001600f: "WMI_REQUEST_WLM_STATS_CMD",
    0x00017001: "WMI_ARP_OFFLOAD_CMD",
    0x00018001: "WMI_NLO_CONFIG_CMD",
    0x00019001: "WMI_GTK_OFFLOAD_CMD",
    0x0001a001: "WMI_CSA_OFFLOAD_ENABLE_CMD",
    0x0001b001: "WMI_CHATTER_SET_MODE_CMD",
    0x0001c001: "WMI_PEER_TID_ADDBA_CMD",
    0x0001d001: "WMI_DBGLOG_CFG_CMD",
    0x0001d002: "WMI_PDEV_UTF_CMD",
    0x0001d003: "WMI_PDEV_QVIT_CMD",
    0x0001d006: "WMI_UNIT_TEST_CMD",
    0x0001d007: "WMI_HB_SET_ENABLE_CMD",
    0x0001d008: "WMI_HB_SET_TCP_PARAMS_CMD",
    0x0001d00b: "WMI_DIAG_EVENT_LOG_CONFIG_CMD",
    0x0001d00c: "WMI_DIAG_EVENT_LOG_SUPPORTED_CMD",
    0x0001d015: "WMI_RING_DIAG_CONFIG_CMD",
    0x0001e001: "WMI_LPI_MGMT_SNOOPING_CONFIG_CMD",
    0x0001f001: "WMI_EXTSCAN_START_CMD",
    0x00020001: "WMI_DHCP_LEASE_RENEW_OFFLOAD_CMD",
    0x00021001: "WMI_TDLS_SET_STATE_CMD",
    0x00022001: "WMI_HB_OIC_PING_OFFLOAD_PARAM_CMD",
    0x00023001: "WMI_BATCH_SCAN_ENABLE_CMD",
    0x00024001: "WMI_THERMAL_MGMT_CMD",
    0x00025001: "WMI_RSSI_BREACH_MONITOR_CONFIG_CMD",
    0x00026001: "WMI_BPF_GET_CAPABILITY_CMD",
    0x00026002: "WMI_BPF_GET_VDEV_STATS_CMD",
    0x00026003: "WMI_BPF_SET_VDEV_INSTRUCTIONS_CMD",
    0x00026004: "WMI_BPF_DEL_VDEV_INSTRUCTIONS_CMD",
    0x00026005: "WMI_BPF_SET_VDEV_ACTIVE_MODE_CMD",
    0x00027001: "WMI_MCAST_FILTER_SET_PASS_LIST_CMD",
    0x00028001: "WMI_SAR_LIMITS_CMD",
    0x00029001: "WMI_COEX_CONFIG_CMD_OLD",
    0x00029003: "WMI_COEX_CONFIG_CMD",
    0x0002a001: "WMI_OEM_DMA_RING_CFG_REQ_CMD",
    0x0002b001: "WMI_NAN_CMD",
    0x0002c001: "WMI_P2P_DISC_OFFLOAD_CONFIG_CMD",
    0x0002d001: "WMI_APF_OFFLOAD_CMD",
    0x0002e001: "WMI_HPCS_PULSE_START_CMD",
    0x0002f001: "WMI_OBSS_COLOR_COLLISION_DET_CONFIG_CMD",
    0x00030001: "WMI_RUNTIME_DPD_RECAL_CMD",
    0x00031001: "WMI_TWT_ENABLE_CMD",
    0x00031002: "WMI_TWT_DISABLE_CMD",
    0x00032001: "WMI_MOTION_DET_CONFIG_PARAMS_CMD",
    0x00033001: "WMI_OBSS_SPATIAL_REUSE_SET_CMD",
    0x00034001: "WMI_ESP_ESTIMATE_EVENT_CMD",
    0x00035001: "WMI_NAN_HOST_CONFIG_CMD",
    0x00036001: "WMI_HPCS_PULSE_CMD",
    0x00037001: "WMI_WLM_CONFIG_CMD",
    0x00038001: "WMI_PDEV_CONFIG_VENDOR_OUI_ACTION_CMD",
    0x00039001: "WMI_MDNS_OFFLOAD_ENABLE_CMD",
    0x0003a001: "WMI_SET_CURRENT_COUNTRY_CMD",
    0x0003a002: "WMI_11D_SCAN_START_CMD",
    0x0003a003: "WMI_11D_SCAN_STOP_CMD",
    0x0003a004: "WMI_SET_INIT_COUNTRY_CMD",
    0x0003a005: "WMI_NDP_INITIATOR_REQ_CMD",
    0x0003b001: "WMI_MLO_LINK_SET_ACTIVE_CMD",
    0x0003c001: "WMI_MLO_SETUP_CMD",
    0x0003c002: "WMI_MLO_READY_CMD",
    0x0003d001: "WMI_PDEV_SET_BIOS_SAR_TABLE_EXT_CMD",
    0x00040001: "WMI_SOC_SET_PCL_CMD",
    0x00040002: "WMI_SOC_SET_HW_MODE_CMD",
    0x00040003: "WMI_SOC_SET_DUAL_MAC_CONFIG_CMD",
    0x00040004: "WMI_SOC_SET_ANTENNA_MODE_CMD",
    0x00040005: "WMI_SOC_SET_BAND_CONFIG_CMD",
    0x00040006: "WMI_SOC_HALPHY_CTRLPATH_CMD",
    0x00041001: "WMI_VDEV_SET_TPC_POWER_CMD",
    0x00048001: "WMI_MLO_LINK_STATE_REQUEST_CMD",
}

WMI_EVT_NAMES = {
    0x00000001: "WMI_SERVICE_READY_EVENT",
    0x00000002: "WMI_READY_EVENT",
    0x00000003: "WMI_SERVICE_AVAILABLE_EVENT",
    0x00003001: "WMI_SCAN_EVENT",
    0x00003002: "WMI_SCAN_PROB_REQ_OUI_EVENT",
    0x00004001: "WMI_PDEV_TPC_CONFIG_EVENT",
    0x00004002: "WMI_CHAN_INFO_EVENT",
    0x00004003: "WMI_PHYERR_EVENT",
    0x00004008: "WMI_PDEV_TEMPERATURE_EVENT",
    0x00004009: "WMI_SERVICE_READY_EXT_EVENT",
    0x0000400c: "WMI_REG_CHAN_LIST_CC_EVENT",
    0x00004016: "WMI_PDEV_SET_HW_MODE_RESP_EVENT",
    0x00004017: "WMI_PDEV_HW_MODE_TRANSITION_EVENT",
    0x00004018: "WMI_PDEV_SET_MAC_CONFIG_RESP_EVENT",
    0x00004022: "WMI_SERVICE_READY_EXT2_EVENT",
    0x00005001: "WMI_VDEV_START_RESP_EVENT",
    0x00005002: "WMI_VDEV_STOPPED_EVENT",
    0x00005003: "WMI_VDEV_INSTALL_KEY_COMPLETE_EVENT",
    0x00005008: "WMI_VDEV_DELETE_RESP_EVENT",
    0x00006001: "WMI_PEER_STA_KICKOUT_EVENT",
    0x00006005: "WMI_PEER_DELETE_RESP_EVENT",
    0x00007001: "WMI_MGMT_RX_EVENT",
    0x00007006: "WMI_MGMT_TX_COMPLETION_EVENT",
    0x0000700e: "WMI_MGMT_RX_FW_CONSUMED_EVENT",
    0x0000b00b: "WMI_GTK_OFFLOAD_STATUS_EVENT",
    0x00013001: "WMI_WOW_WAKEUP_HOST_EVENT",
    0x00016002: "WMI_UPDATE_STATS_EVENT_OLD",
    0x00016003: "WMI_IFACE_LINK_STATS_EVENT",
    0x00016004: "WMI_PEER_LINK_STATS_EVENT",
    0x00016005: "WMI_RADIO_LINK_STATS_EVENT",
    0x00016008: "WMI_RADIO_TX_POWER_LEVEL_STATS_EVENT",
    0x0001d004: "WMI_UPDATE_STATS_EVENT",
    0x0001d00a: "WMI_DIAG_EVENT_LOG_SUPPORTED_EVENT",
    0x0001d00d: "WMI_DIAG_DATA_CONTAINER_EVENT",
    0x0001d011: "WMI_DIAG_EVENT",
    0x0001d021: "WMI_DIAG_EXT_EVENT",
    0x0003a001: "WMI_REG_CHAN_LIST_CC_EVENT_3A",
    0x0003a002: "WMI_11D_NEW_COUNTRY_EVENT",
    0x00040001: "WMI_SOC_SET_HW_MODE_RESP_EVENT",
    0x00040002: "WMI_SOC_HW_MODE_TRANSITION_EVENT",
    0x00040003: "WMI_SOC_SET_DUAL_MAC_CONFIG_RESP_EVENT",
}

QMI_WLFW_NAMES = {
    0x0020: "WLFW_IND_REGISTER",
    0x0021: "WLFW_FW_READY",
    0x0022: "WLFW_WLAN_MODE",
    0x0023: "WLFW_WLAN_CFG",
    0x0024: "WLFW_CAP",
    0x0025: "WLFW_BDF_DOWNLOAD",
    0x0026: "WLFW_CAL_REPORT",
    0x0027: "WLFW_INITIATE_CAL_UPDATE",
    0x0028: "WLFW_MSA_INFO",
    0x0029: "WLFW_MSA_READY",
    0x002a: "WLFW_MSA_READY_IND",
    0x002b: "WLFW_INITIATE_CAL_DOWNLOAD",
    0x002c: "WLFW_PIN_CONNECT_RESULT",
    0x002d: "WLFW_VBATT",
    0x002e: "WLFW_MAC_ADDR",
    0x002f: "WLFW_INI",
    0x0030: "WLFW_ATHDIAG_READ",
    0x0031: "WLFW_ATHDIAG_WRITE",
    0x0032: "WLFW_POWER_SAVE",
    0x0033: "WLFW_WLAN_MAC",
    0x0034: "WLFW_HOST_CAP",
    0x0035: "WLFW_REQUEST_MEM",
    0x0036: "WLFW_RESPOND_MEM",
    0x0037: "WLFW_MEM_READY_OLD",
    0x0038: "WLFW_MEM_READY",
    0x0039: "WLFW_FW_INIT_DONE_OLD",
    0x003c: "WLFW_M3_INFO",
    0x003e: "WLFW_FW_INIT_DONE",
    0x0041: "WLFW_QDSS_TRACE_CONFIG_DOWNLOAD",
    0x0042: "WLFW_QDSS_TRACE_MEM_INFO",
    0x0043: "WLFW_QDSS_TRACE_FREE",
    0x0044: "WLFW_QDSS_DOWNLOAD",
    0x0045: "WLFW_QDSS_TRACE_MODE",
    0x004a: "WLFW_M3_DUMP_UPLOAD_REQ_OR_STATS",
    0x004b: "WLFW_M3_DUMP_UPLOAD_SEG_OR_IND",
    0x004c: "WLFW_DEVICE_INFO",
    0x004f: "WLFW_SOC_WAKE",
    0x0052: "WLFW_DYNAMIC_FEATURE_MASK",
    0x0055: "WLFW_SUBSYS_RESTART_LEVEL",
    0x005a: "WLFW_AUX_UC_INFO",
    0x0065: "WLFW_MISC_REQ",
}

QMI_CTRL_NAMES = {0: "REQ", 2: "RESP", 4: "IND"}

ICNSS_LIFE_OPS = {
    1: "icnss_power_on",
    2: "icnss_power_off",
    3: "icnss_hw_power_on",
    4: "icnss_hw_power_off",
    5: "icnss_driver_event_post",
    6: "wlfw_wlan_mode_send_sync_msg",
}

SMP2P_IDX_NAMES = {0: "wlan_soc_wake", 1: "wlan_force_assert", 2: "wlan_power_save"}


def parse_wmi_tlvs(payload: bytes) -> list:
    """Parse standard QCA WMI TLV stream: u32 hdr = (tag << 16) | len, followed by padded data."""
    tlvs = []
    off = 0
    n = len(payload)
    while off + 4 <= n:
        hdr = struct.unpack_from("<I", payload, off)[0]
        tag = (hdr >> 16) & 0xFFFF
        tlen = hdr & 0xFFFF
        off += 4
        if off + tlen > n:
            # Truncated TLV (or non-TLV raw payload)
            rem = payload[off:n]
            words = [struct.unpack_from("<I", rem, i)[0] for i in range(0, len(rem) - (len(rem) % 4), 4)]
            tlvs.append({"tag": tag, "tag_hex": f"0x{tag:04x}", "len": tlen, "truncated": True,
                         "words_u32": [f"0x{w:08x}" for w in words[:16]]})
            break
        val = payload[off:off + tlen]
        words = [struct.unpack_from("<I", val, i)[0] for i in range(0, (len(val) // 4) * 4, 4)]
        tlvs.append({
            "tag": tag,
            "tag_hex": f"0x{tag:04x}",
            "len": tlen,
            "words_u32": [f"0x{w:08x}" for w in words[:32]],
        })
        # WMI TLVs are 4-byte aligned
        off += (tlen + 3) & ~3
        if len(tlvs) >= 64:
            break
    return tlvs


def parse_qmi_tlvs(payload: bytes) -> list:
    """Parse QMI TLV stream after 7-byte header: u8 type, u16 len, u8 value[len]."""
    if len(payload) < 7:
        return []
    tlvs = []
    off = 7
    n = len(payload)
    while off + 3 <= n:
        ttype = payload[off]
        tlen = struct.unpack_from("<H", payload, off + 1)[0]
        off += 3
        val = payload[off:min(off + tlen, n)]
        entry = {"type": ttype, "type_hex": f"0x{ttype:02x}", "len": tlen}
        if tlen == 1 and len(val) == 1:
            entry["u8"] = val[0]
        elif tlen == 2 and len(val) == 2:
            entry["u16"] = struct.unpack_from("<H", val, 0)[0]
        elif tlen == 4 and len(val) == 4:
            entry["u32"] = struct.unpack_from("<I", val, 0)[0]
        elif tlen == 8 and len(val) == 8:
            entry["u64"] = struct.unpack_from("<Q", val, 0)[0]
        entry["hex"] = val[:64].hex()
        tlvs.append(entry)
        off += tlen
        if len(tlvs) >= 64:
            break
    return tlvs


def decode_wmi_fields(cmd_id: int, is_tx: bool, tlvs: list) -> dict:
    """Extract high-signal semantic fields for common WMI commands/events."""
    fields = {}
    if not tlvs:
        return fields
    w0 = [int(x, 16) for x in tlvs[0].get("words_u32", [])]
    if is_tx:
        if cmd_id == 0x00004003 and len(w0) >= 3:  # WMI_PDEV_SET_PARAM
            fields["pdev_id"] = w0[0]
            fields["param_id"] = f"0x{w0[1]:x}"
            fields["param_val"] = f"0x{w0[2]:x}"
        elif cmd_id == 0x00005008 and len(w0) >= 3:  # WMI_VDEV_SET_PARAM
            fields["vdev_id"] = w0[0]
            fields["param_id"] = f"0x{w0[1]:x}"
            fields["param_val"] = f"0x{w0[2]:x}"
        elif cmd_id == 0x00005001 and len(w0) >= 7:  # WMI_VDEV_CREATE
            fields["vdev_id"] = w0[0]
            fields["vdev_type"] = w0[1]
            fields["vdev_subtype"] = w0[2]
            fields["num_cfg_txrx_streams"] = w0[5]
            fields["pdev_id"] = w0[6]
        elif cmd_id == 0x00003001 and len(w0) >= 15:  # WMI_START_SCAN
            fields["scan_id"] = w0[0]
            fields["scan_req_id"] = w0[1]
            fields["vdev_id"] = w0[2]
            fields["scan_priority"] = w0[3]
            fields["notify_events"] = f"0x{w0[4]:x}"
            fields["dwell_active"] = w0[5]
            fields["dwell_passive"] = w0[6]
            fields["min_rest"] = w0[7]
            fields["max_rest"] = w0[8]
            fields["repeat_probe"] = w0[9]
            fields["probe_spacing"] = w0[10]
            fields["idle_time"] = w0[11]
            fields["max_scan_time"] = w0[12]
            fields["probe_delay"] = w0[13]
            fields["scan_ctrl_flags"] = f"0x{w0[14]:x}"
            if len(w0) > 20:
                fields["num_chan"] = w0[16]
                fields["num_bssid"] = w0[17]
                fields["num_ssids"] = w0[18]
                fields["ie_len"] = w0[19]
                fields["n_probes"] = w0[20]
            if len(w0) > 23:
                fields["scan_ctrl_flags_ext"] = f"0x{w0[23]:x}"
        elif cmd_id == 0x00003003 and len(w0) >= 2:  # WMI_SCAN_CHAN_LIST
            fields["num_scan_chans"] = w0[0]
            fields["flags"] = f"0x{w0[1]:x}"
            if len(w0) > 2:
                fields["pdev_id"] = w0[2]
        elif cmd_id == 0x00004020 and len(w0) >= 3:  # WMI_PDEV_SET_ANTENNA_MODE
            fields["pdev_id"] = w0[0]
            fields["num_rx_chains"] = w0[1]
            fields["num_tx_chains"] = w0[2]
    else:
        if cmd_id == 0x00003001 and len(w0) >= 5:  # WMI_SCAN_EVENT
            fields["event_type"] = f"0x{w0[0]:x}"
            fields["reason"] = w0[1]
            fields["channel_freq"] = w0[2]
            fields["scan_req_id"] = w0[3]
            fields["scan_id"] = w0[4]
        elif cmd_id == 0x00000002 and len(w0) >= 4:  # WMI_READY_EVENT
            fields["status"] = w0[3] if len(w0) > 3 else None
        elif cmd_id == 0x00007001 and len(w0) >= 6:  # WMI_MGMT_RX_EVENT
            fields["channel"] = w0[0]
            fields["snr"] = w0[1]
            fields["rate"] = w0[2]
            fields["phy_mode"] = w0[3]
            fields["buf_len"] = w0[4]
            fields["status"] = f"0x{w0[5]:x}"
    return fields


def parse_binary(bin_path: Path, subsys: str) -> list:
    raw = bin_path.read_bytes()
    off = 0
    total = len(raw)
    raw_events = []
    while off + HDR_STRUCT.size <= total:
        (magic, ev_type, flags, ts_ns, pid, tid, ev_id, orig_len, cap_len, ret,
         arg0, arg1, arg2, comm_raw) = HDR_STRUCT.unpack_from(raw, off)
        if magic != OPD_TRACE_MAGIC:
            # Resync if needed
            nxt = raw.find(struct.pack("<I", OPD_TRACE_MAGIC), off + 1)
            if nxt < 0:
                break
            off = nxt
            continue
        off += HDR_STRUCT.size
        payload = raw[off:off + cap_len]
        off += cap_len
        comm = comm_raw.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        raw_events.append({
            "ev_type": ev_type,
            "flags": flags,
            "ts_ns": ts_ns,
            "pid": pid,
            "tid": tid,
            "id": ev_id,
            "orig_len": orig_len,
            "cap_len": cap_len,
            "ret": ret,
            "arg0": arg0,
            "arg1": arg1,
            "arg2": arg2,
            "comm": comm,
            "payload": payload,
        })

    if not raw_events:
        return []

    # Sort chronologically by kernel monotonic timestamp
    raw_events.sort(key=lambda e: e["ts_ns"])
    t0 = raw_events[0]["ts_ns"]

    # Identify WLFW (icnss2) qmi_handle pointers and QRTR endpoints:
    # Any QMI_TX sent from the same tid right after wlfw_wlan_mode_send_sync_msg or with comm matching icnss/kworker
    # sending known WLFW message IDs (0x20..0x5a) identifies the exact WLFW qmi_handle pointer & (sq_node, sq_port).
    wlfw_qmi_ptrs = set()
    wlfw_sq_addrs = set()
    mode_tids = {}
    for e in raw_events:
        if e["ev_type"] == EV_ICNSS_POWER and e["id"] == 6:  # wlfw_wlan_mode_send_sync_msg
            mode_tids[e["tid"]] = e["ts_ns"]
        elif e["ev_type"] == EV_QMI_TX:
            qmi_ptr = e["arg2"]
            sq_node = (e["arg1"] >> 32) & 0xFFFFFFFF
            sq_port = e["arg1"] & 0xFFFFFFFF
            # If this thread just entered wlfw_wlan_mode_send_sync_msg and sends msg_id 0x22
            if e["id"] == 0x0022 and e["tid"] in mode_tids and abs(e["ts_ns"] - mode_tids[e["tid"]]) < 50_000_000:
                if qmi_ptr:
                    wlfw_qmi_ptrs.add(qmi_ptr)
                if sq_node or sq_port:
                    wlfw_sq_addrs.add((sq_node, sq_port))
            # Also match icnss2 / qca_cld3_wcn7750 scheduler_thread sending WLFW msg IDs
            if ("icnss" in e["comm"].lower() or "wlan" in e["comm"].lower() or "scheduler_threa" in e["comm"].lower()) and e["id"] in QMI_WLFW_NAMES:
                if qmi_ptr:
                    wlfw_qmi_ptrs.add(qmi_ptr)
                if sq_node or sq_port:
                    wlfw_sq_addrs.add((sq_node, sq_port))

    # Build unified records and merge entry+return events
    records = []
    pending_wmi = {}    # (tid, cmd_id) -> record idx
    pending_qmi = {}    # (tid, msg_id) -> record idx
    pending_smp2p = {}  # (tid, idx) -> record idx

    for e in raw_events:
        et = e["ev_type"]
        ts = e["ts_ns"]
        rel_ms = round((ts - t0) / 1e6, 3)
        payload = e["payload"]

        if et == EV_WMI_TX_RET:
            key = (e["tid"], e["id"])
            if key in pending_wmi:
                rec = records[pending_wmi.pop(key)]
                rec["ret"] = e["ret"]
                rec["dur_ns"] = e["arg0"]
                continue
        elif et == EV_QMI_TX_RET:
            key = (e["tid"], e["id"])
            if key in pending_qmi:
                rec = records[pending_qmi.pop(key)]
                rec["ret"] = e["ret"]
                rec["dur_ns"] = e["arg0"]
                continue
        elif et == EV_ICNSS_SMP2P_R:
            key = (e["tid"], e["id"])
            if key in pending_smp2p:
                rec = records[pending_smp2p.pop(key)]
                rec["ret"] = e["ret"]
                rec["dur_ns"] = e["arg1"]
                continue

        rec = {
            "seq": len(records) + 1,
            "ts_ns": ts,
            "rel_ms": rel_ms,
            "dur_ns": None,
            "subsys": subsys,
            "kind": "UNKNOWN",
            "dir": "INFO",
            "id": e["id"],
            "id_hex": f"0x{e['id']:x}",
            "name": "",
            "len": e["orig_len"],
            "cap_len": e["cap_len"],
            "truncated": bool(e["flags"] & FLAG_TRUNCATED),
            "ret": e["ret"] if (e["flags"] & FLAG_HAS_RET) else None,
            "pid": e["pid"],
            "tid": e["tid"],
            "comm": e["comm"],
            "meta": {},
            "tlvs": [],
            "payload_hex": payload.hex() if payload else "",
        }

        if et == EV_WMI_TX:
            rec["kind"] = "WMI"
            rec["dir"] = "TX"
            rec["id_hex"] = f"0x{e['id']:08x}"
            rec["name"] = WMI_CMD_NAMES.get(e["id"], f"WMI_CMD_0x{e['id']:x}")
            rec["tlvs"] = parse_wmi_tlvs(payload)
            rec["meta"] = {
                "line": e["arg1"],
                "decoded": decode_wmi_fields(e["id"], True, rec["tlvs"]),
            }
            pending_wmi[(e["tid"], e["id"])] = len(records)
        elif et == EV_WMI_RX:
            rec["kind"] = "WMI"
            rec["dir"] = "RX"
            rec["id_hex"] = f"0x{e['id']:08x}"
            rec["name"] = WMI_EVT_NAMES.get(e["id"], f"WMI_EVT_0x{e['id']:x}")
            rec["tlvs"] = parse_wmi_tlvs(payload)
            rec["meta"] = {
                "wmi_hdr": f"0x{e['arg1']:08x}",
                "decoded": decode_wmi_fields(e["id"], False, rec["tlvs"]),
            }
        elif et in (EV_QMI_TX, EV_QMI_RX_IND, EV_QMI_RX_DEC):
            ctrl = (e["arg0"] >> 32) & 0xFF
            txn_id = e["arg0"] & 0xFFFF
            sq_node = (e["arg1"] >> 32) & 0xFFFFFFFF
            sq_port = e["arg1"] & 0xFFFFFFFF
            qmi_ptr = e["arg2"]
            is_wlfw = (
                (qmi_ptr in wlfw_qmi_ptrs)
                or ((sq_node, sq_port) in wlfw_sq_addrs)
                or (et == EV_QMI_RX_DEC and e["id"] in QMI_WLFW_NAMES and (
                    "icnss" in e["comm"].lower() or "kworker" in e["comm"].lower()
                ))
            )
            rec["kind"] = "QMI"
            rec["dir"] = "TX" if et == EV_QMI_TX else "RX"
            rec["id_hex"] = f"0x{e['id']:04x}"
            rec["name"] = QMI_WLFW_NAMES.get(e["id"], f"QMI_MSG_0x{e['id']:04x}") if is_wlfw else f"QMI_OTHER_0x{e['id']:04x}"
            rec["tlvs"] = parse_qmi_tlvs(payload)
            rec["meta"] = {
                "ctrl": QMI_CTRL_NAMES.get(ctrl, f"0x{ctrl:02x}"),
                "ctrl_raw": ctrl,
                "txn_id": txn_id,
                "sq_node": sq_node,
                "sq_port": sq_port,
                "qmi_ptr": f"0x{qmi_ptr:x}" if qmi_ptr else None,
                "is_wlfw": is_wlfw,
                "source": "encode" if et == EV_QMI_TX else ("invoke_handler" if et == EV_QMI_RX_IND else "decode_message"),
            }
            if et == EV_QMI_TX:
                pending_qmi[(e["tid"], e["id"])] = len(records)
        elif et == EV_ICNSS_SMP2P:
            rec["kind"] = "SMP2P"
            rec["dir"] = "TX"
            rec["name"] = SMP2P_IDX_NAMES.get(e["id"], f"smp2p_idx_{e['id']}")
            rec["meta"] = {"val": e["arg0"], "index": e["arg1"]}
            pending_smp2p[(e["tid"], e["id"])] = len(records)
        elif et == EV_ICNSS_POWER:
            rec["kind"] = "ICNSS_LIFE"
            rec["dir"] = "CALL"
            rec["name"] = ICNSS_LIFE_OPS.get(e["id"], f"icnss_op_{e['id']}")
            rec["meta"] = {"arg0": f"0x{e['arg0']:x}", "arg1": f"0x{e['arg1']:x}", "arg2": f"0x{e['arg2']:x}"}
        elif et in (EV_BT_HCI_TX, EV_BT_HCI_RX):
            rec["kind"] = "BT_HCI"
            rec["dir"] = "TX" if et == EV_BT_HCI_TX else "RX"
            hci_types = {1: "HCI_CMD", 2: "HCI_ACL", 3: "HCI_SCO", 4: "HCI_EVT", 5: "HCI_ISO"}
            rec["name"] = hci_types.get(e["id"], f"HCI_TYPE_{e['id']}")
            if e["id"] == 1 and len(payload) >= 2:
                opcode = struct.unpack_from("<H", payload, 0)[0]
                rec["meta"]["opcode"] = f"0x{opcode:04x}"
            elif e["id"] == 4 and len(payload) >= 2:
                rec["meta"]["evt_code"] = f"0x{payload[0]:02x}"
        elif et == EV_POWER_RPMH:
            rec["kind"] = "RPMH"
            rec["dir"] = "TX"
            states = {0: "SLEEP", 1: "WAKE_ONLY", 2: "ACTIVE_ONLY"}
            rec["name"] = f"rpmh_write{'_async' if e['arg0'] else ''}({states.get(e['id'], e['id'])})"
            cmds = []
            for i in range(0, len(payload) - 11, 12):
                addr, data, wait = struct.unpack_from("<III", payload, i)
                cmds.append({"addr": f"0x{addr:08x}", "data": f"0x{data:08x}", "wait": wait})
            rec["meta"] = {"state": e["id"], "n": e["arg1"], "cmds": cmds}
        elif et == EV_POWER_CLK:
            rec["kind"] = "CLK"
            rec["dir"] = "CALL"
            rec["name"] = "clk_core_set_rate"
            rec["meta"] = {"clk_core": f"0x{e['arg0']:x}", "req_rate": e["arg1"]}
        elif et == EV_POWER_REG:
            rec["kind"] = "REGULATOR"
            rec["dir"] = "CALL"
            rec["name"] = "regulator_enable"
            rec["meta"] = {"regulator": f"0x{e['arg0']:x}"}
        elif et in (EV_CUSTOM_ENTER, EV_CUSTOM_EXIT):
            rec["kind"] = "CUSTOM"
            rec["dir"] = "ENTER" if et == EV_CUSTOM_ENTER else "EXIT"
            rec["name"] = "custom_kprobe" if et == EV_CUSTOM_ENTER else "custom_kretprobe"
            rec["meta"] = {"arg0": f"0x{e['arg0']:x}", "arg1": f"0x{e['arg1']:x}", "arg2": f"0x{e['arg2']:x}"}

        records.append(rec)

    # Second pass: if wlfw_qmi_ptrs was populated, also refine QMI_RX_DEC records matching active WLFW txn_ids!
    wlfw_txns = {
        (r["meta"].get("txn_id"), r["id"])
        for r in records
        if r["kind"] == "QMI" and r["dir"] == "TX" and r["meta"].get("is_wlfw")
    }
    for r in records:
        if r["kind"] == "QMI" and r["meta"].get("source") == "decode_message":
            if (r["meta"].get("txn_id"), r["id"]) in wlfw_txns:
                r["meta"]["is_wlfw"] = True
                r["name"] = QMI_WLFW_NAMES.get(r["id"], f"QMI_MSG_0x{r['id']:04x}")

    return records


def write_summary(records: list, out_path: Path) -> None:
    counts = {}
    wmi_tx = []
    wmi_rx_counts = {}
    qmi_wlfw = []
    smp2p_life = []

    for r in records:
        k = f"{r['kind']}_{r['dir']}"
        counts[k] = counts.get(k, 0) + 1
        if r["kind"] == "WMI" and r["dir"] == "TX":
            wmi_tx.append(r)
        elif r["kind"] == "WMI" and r["dir"] == "RX":
            wmi_rx_counts[r["name"]] = wmi_rx_counts.get(r["name"], 0) + 1
        elif r["kind"] == "QMI" and r["meta"].get("is_wlfw"):
            qmi_wlfw.append(r)
        elif r["kind"] in ("SMP2P", "ICNSS_LIFE"):
            smp2p_life.append(r)

    lines = [
        "======================================================================",
        f" OPD2515 Stock Android Live eBPF Trace Summary (total={len(records)} events)",
        "======================================================================",
        "Event breakdown:",
    ]
    for k, v in sorted(counts.items()):
        lines.append(f"  {k:<20s}: {v}")

    if smp2p_life or qmi_wlfw:
        lines.append("")
        lines.append("=== QMI (WLFW SVC 0x45) + icnss2 Lifecycle / SMP2P Timeline ===")
        combined = sorted(qmi_wlfw + smp2p_life, key=lambda r: r["ts_ns"])
        for r in combined[:200]:
            extra = ""
            if r["kind"] == "QMI":
                m = r["meta"]
                extra = f"ctrl={m.get('ctrl')} txn={m.get('txn_id')} len={r['len']} tlvs={len(r['tlvs'])}"
            elif r["kind"] == "SMP2P":
                extra = f"val={r['meta'].get('val')} ret={r['ret']}"
            else:
                extra = f"arg1={r['meta'].get('arg1')}"
            lines.append(f"  [{r['rel_ms']:9.3f} ms] {r['kind']:<10s} {r['dir']:<4s} {r['id_hex']:<10s} {r['name']:<34s} {extra}")

    if wmi_tx:
        lines.append("")
        lines.append(f"=== WMI TX Sequence ({len(wmi_tx)} commands) ===")
        for idx, r in enumerate(wmi_tx[:300], 1):
            dec = r["meta"].get("decoded") or {}
            dec_s = " ".join(f"{k}={v}" for k, v in dec.items() if v is not None)
            ret_s = f"ret={r['ret']}" if r["ret"] is not None else "ret=?"
            lines.append(
                f"  #{idx:03d} [{r['rel_ms']:9.3f} ms] {r['id_hex']} {r['name']:<38s} len={r['len']:4d} {ret_s:<6s} {dec_s}"
            )

    if wmi_rx_counts:
        lines.append("")
        lines.append("=== WMI RX Event Histogram ===")
        for name, cnt in sorted(wmi_rx_counts.items(), key=lambda x: -x[1]):
            lines.append(f"  {name:<42s}: {cnt}")

    out_path.write_text("\n".join(lines) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description="Parse opd2515_ebpf_trace binary output to JSONL")
    ap.add_argument("input_bin", type=Path)
    ap.add_argument("output_jsonl", type=Path)
    ap.add_argument("--subsys", default="wifi")
    ap.add_argument("--summary", type=Path, default=None)
    args = ap.parse_args()

    records = parse_binary(args.input_bin, args.subsys)
    args.output_jsonl.parent.mkdir(parents=True, exist_ok=True)
    with args.output_jsonl.open("w", encoding="utf-8") as f:
        for r in records:
            f.write(json.dumps(r, separators=(",", ":")) + "\n")

    if args.summary:
        write_summary(records, args.summary)

    print(f"[parse_trace_bin] parsed {len(records)} events -> {args.output_jsonl}")
    return 0 if records else 2


if __name__ == "__main__":
    sys.exit(main())
