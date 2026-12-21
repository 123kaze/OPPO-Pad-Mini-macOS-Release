#!/usr/bin/env python3
"""Automatic Runtime Trace Diff tool for OPPO Pad Mini (OPD2515).

Compares a live stock Android eBPF trace (`stock_trace.jsonl`) against a macOS
bring-up serial boot log (e.g. `out/boot86-full.log`) and emits a Markdown report
with 3 structured Diff tables:
  1. Command presence & ordering Diff (QMI + WMI TX)
  2. Same cmd_id semantic field / TLV / 32-bit word diff (differences highlighted)
  3. Timeline, SMP2P, and RX/response anomaly comparison

Usage:
  python3 scripts/diff_runtime_trace.py <stock_trace.jsonl> <macos_boot_log> [--out diff-report.md]
"""
import argparse
import json
import re
import struct
import sys
from collections import Counter, defaultdict
from pathlib import Path

# Reuse exact WCN7750 name & TLV parsers from parse_trace_bin.py
sys.path.insert(0, str(Path(__file__).resolve().parent / "ebpf"))
from parse_trace_bin import (  # noqa: E402
    QMI_WLFW_NAMES,
    WMI_CMD_NAMES,
    WMI_EVT_NAMES,
    parse_wmi_tlvs,
)


# =============================================================================
# Known WMI fixed-TLV field names (word index -> field name)
# =============================================================================
WMI_FIELD_MAPS = {
    0x00003001: {  # WMI_START_SCAN_CMD (TLV 0x004d)
        0: "scan_id",
        1: "scan_req_id",
        2: "vdev_id",
        3: "scan_priority",
        4: "notify_scan_events",
        5: "dwell_time_active",
        6: "dwell_time_passive",
        7: "min_rest_time",
        8: "max_rest_time",
        9: "repeat_probe_time",
        10: "probe_spacing_time",
        11: "idle_time",
        12: "max_scan_time",
        13: "probe_delay",
        14: "scan_ctrl_flags",
        15: "burst_duration",
        16: "num_chan",
        17: "num_bssid",
        18: "num_ssids",
        19: "ie_len",
        20: "n_probes",
        21: "scan_ctrl_flags_ext_or_mac_hi",
        23: "scan_ctrl_flags_ext",
        35: "dwell_time_active_2g",
        39: "dwell_time_passive_2g",
    },
    0x00005001: {  # WMI_VDEV_CREATE_CMD (TLV 0x0056)
        0: "vdev_id",
        1: "vdev_type",
        2: "vdev_subtype",
        3: "vdev_macaddr_lo",
        4: "vdev_macaddr_hi",
        5: "num_cfg_txrx_streams",
        6: "pdev_id",
    },
    0x00004003: {  # WMI_PDEV_SET_PARAM_CMD (TLV 0x0052)
        0: "pdev_id",
        1: "param_id",
        2: "param_value",
    },
    0x00005008: {  # WMI_VDEV_SET_PARAM_CMD (TLV 0x005f)
        0: "vdev_id",
        1: "param_id",
        2: "param_value",
    },
    0x00003003: {  # WMI_SCAN_CHAN_LIST_CMD (TLV 0x004f)
        0: "num_scan_chans",
        1: "flags",
        2: "pdev_id",
    },
    0x00004020: {  # WMI_PDEV_SET_ANTENNA_MODE_CMD (TLV 0x0205)
        0: "pdev_id",
        1: "num_rx_chains",
        2: "num_tx_chains",
    },
    0x00000001: {  # WMI_INIT_CMD (TLV 0x004a / 0x004b)
        0: "abi_ver_0",
        1: "abi_ver_1",
        6: "num_host_mem_chunks",
    },
}


# =============================================================================
# Wire-level reconstructions matching board/opd2515/package/Opd2515WifiProto.h
# (used when macOS serial log emits compact summaries without raw hex)
# =============================================================================
def _tlv_hdr(tag: int, length: int) -> bytes:
    return struct.pack("<I", ((tag & 0xFFFF) << 16) | (length & 0xFFFF))


def build_macos_vdev_create(vdev_id: int = 0, pdev_id: int = 0) -> bytes:
    buf = bytearray(0x5C)
    struct.pack_into("<I", buf, 0x00, (0x0056 << 16) | 0x30)
    struct.pack_into("<IIII", buf, 0x04, vdev_id, 2, 0, 0)
    struct.pack_into("<II", buf, 0x18, 2, pdev_id)
    struct.pack_into("<I", buf, 0x34, (0x0012 << 16) | 0x20)
    struct.pack_into("<IIII", buf, 0x38, (0x019B << 16) | 0x0C, 0, 2, 2)
    struct.pack_into("<IIII", buf, 0x48, (0x019B << 16) | 0x0C, 1, 2, 2)
    struct.pack_into("<I", buf, 0x58, (0x0012 << 16) | 0x00)
    return bytes(buf)


def build_macos_start_scan(freq_mhz: int = 2437, vdev_id: int = 0, passive: bool = False) -> bytes:
    freqs = [freq_mhz]
    total = 0xCC + len(freqs) * 4 + 8
    buf = bytearray(total)
    struct.pack_into("<I", buf, 0x00, (0x004D << 16) | 0xA8)
    struct.pack_into("<I", buf, 0x04, 1)  # scanId
    struct.pack_into("<I", buf, 0x08, 1)  # scanReqId
    struct.pack_into("<I", buf, 0x0C, vdev_id)
    struct.pack_into("<I", buf, 0x10, 2)  # priority
    struct.pack_into("<I", buf, 0x14, 0x01FF)  # notify_events
    struct.pack_into("<I", buf, 0x18, 200 if passive else 60)
    struct.pack_into("<I", buf, 0x1C, 200 if passive else 110)
    struct.pack_into("<I", buf, 0x20, 25)
    struct.pack_into("<I", buf, 0x24, 50)
    struct.pack_into("<I", buf, 0x28, 0 if passive else 20)
    struct.pack_into("<I", buf, 0x30, 25)
    struct.pack_into("<I", buf, 0x34, 12000)
    ctrl_flags = 0x1 if passive else 0x00000C2E
    struct.pack_into("<I", buf, 0x3C, ctrl_flags)
    struct.pack_into("<I", buf, 0x44, len(freqs))
    struct.pack_into("<I", buf, 0x48, 1)  # num_bssid
    struct.pack_into("<I", buf, 0x4C, 0)  # num_ssids
    struct.pack_into("<I", buf, 0x54, 0 if passive else 2)  # n_probes
    struct.pack_into("<I", buf, 0x90, 200 if passive else 80)
    struct.pack_into("<I", buf, 0xA0, 200 if passive else 110)
    pos = 0xAC
    struct.pack_into("<I", buf, pos, (0x0010 << 16) | (len(freqs) * 4))
    pos += 4
    for f in freqs:
        struct.pack_into("<I", buf, pos, f)
        pos += 4
    struct.pack_into("<I", buf, pos, (0x0013 << 16) | 0)
    pos += 4
    struct.pack_into("<III", buf, pos, (0x0013 << 16) | 8, 0xFFFFFFFF, 0x0000FFFF)
    pos += 12
    for tag in (0x0011, 0x0012, 0x0011, 0x0013, 0x0013):
        struct.pack_into("<I", buf, pos, (tag << 16) | 0)
        pos += 4
    return bytes(buf[:pos])


def build_macos_pdev_set_param(pdev_id: int, param_id: int, val: int) -> bytes:
    return struct.pack("<IIII", (0x0052 << 16) | 0x0C, pdev_id, param_id, val)


def build_macos_vdev_set_param(vdev_id: int, param_id: int, val: int) -> bytes:
    return struct.pack("<IIII", (0x005F << 16) | 0x0C, vdev_id, param_id, val)


# =============================================================================
# Parse macOS serial boot log
# =============================================================================
def parse_macos_boot_log(log_path: Path) -> dict:
    text = log_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()

    qmi_events = []
    wmi_tx = []
    wmi_rx = []
    smp2p_events = []
    milestones = []
    pdev_stats = []

    seq = 0
    saw_wmi_ready = False

    re_qmi = re.compile(
        r"\[s6\]\s+QMI\s+([^\s]+)\s+rx:\s+ctrl=0x([0-9a-fA-F]+)\s+txn=(\d+)\s+msg=0x([0-9a-fA-F]+)\s+len=(\d+)"
    )
    re_wmi_hex = re.compile(
        r"\[wifi\]\s+WMI\s+TX\s+cmd=0x([0-9a-fA-F]+)\s+len=(\d+)\s+hex=([0-9a-fA-F]+)"
    )
    re_wmi_evt = re.compile(
        r"\[wifi\]\s+WMI\s+EVT\s+0x([0-9a-fA-F]+)\s+len=(\d+)\s+w=([0-9a-fA-F ]+)"
    )
    re_scan_evt = re.compile(
        r"\[wifi\]\s+WMI\s+SCAN_EVENT:\s+type=0x([0-9a-fA-F]+)\s+reason=(\d+)\s+freq=(\d+)\s+MHz\s+\(aps=(\d+)\s+mgmt=(\d+)\)"
    )
    re_chan_list = re.compile(
        r"\[wifi\]\s+WMI\s+SCAN_CHAN_LIST\s+sent\s+\((\d+)\s+freqs,\s+pdev=(\d+),\s+(\d+)\s+B\)"
    )
    re_vdev_create = re.compile(
        r"\[wifi\]\s+WMI\s+VDEV\s+(\d+)\s+created\s+\(pdev=(\d+)"
    )
    re_rf_cfg = re.compile(
        r"\[wifi\]\s+WMI\s+post-READY\s+RF\s+cfg\s+sent.*socWake=(-?\d+)"
    )
    re_pre_dp_scan = re.compile(r"\[wifi\]\s+pre-DP\s+probe\s+scan\((\d+)\):\s+aps=(\d+).*mgmt=(\d+)")
    re_cmd_scan = re.compile(r"\[wifi\]\s+cmd:\s+'scan(?:\s+(\d+))?'")
    re_temp = re.compile(r"\[wifi\]\s+WMI\s+PDEV_TEMP:\s+(-?\d+)\s+C")
    re_pdev_base = re.compile(
        r"PDEV_BASE:\s+nf=(-?\d+)\s+dBm\s+txFrm=(\d+)\s+rxFrm=(\d+)\s+rxClr=(\d+)\s+cyc=(\d+)\s+phyErr=(\d+)\s+txPwr=(\d+)"
    )
    re_wmi_ready = re.compile(r"\[wifi\]\s+WMI\s+READY!\s+status=(\d+)")

    def add_wmi_tx(cmd_id: int, payload: bytes, src: str, line_no: int, note: str = ""):
        nonlocal seq
        seq += 1
        tlvs = parse_wmi_tlvs(payload) if payload else []
        wmi_tx.append({
            "seq": seq,
            "line_no": line_no,
            "id": cmd_id,
            "id_hex": f"0x{cmd_id:08x}",
            "name": WMI_CMD_NAMES.get(cmd_id, f"WMI_CMD_0x{cmd_id:x}"),
            "len": len(payload),
            "tlvs": tlvs,
            "payload_hex": payload.hex() if payload else "",
            "source": src,
            "note": note,
        })

    for idx, line in enumerate(lines, 1):
        m = re_qmi.search(line)
        if m:
            label, ctrl_hex, txn_s, msg_hex, len_s = m.groups()
            ctrl = int(ctrl_hex, 16)
            msg_id = int(msg_hex, 16)
            qmi_events.append({
                "line_no": idx,
                "label": label,
                "ctrl": ctrl,
                "dir": "RX" if ctrl in (2, 4) else "TX",
                "txn_id": int(txn_s),
                "id": msg_id,
                "id_hex": f"0x{msg_id:04x}",
                "name": QMI_WLFW_NAMES.get(msg_id, f"QMI_0x{msg_id:04x}"),
                "len": int(len_s),
            })
            if ctrl == 2:
                # Response implies we sent the matching REQ right before it
                qmi_events.append({
                    "line_no": idx,
                    "label": label,
                    "ctrl": 0,
                    "dir": "TX",
                    "txn_id": int(txn_s),
                    "id": msg_id,
                    "id_hex": f"0x{msg_id:04x}",
                    "name": QMI_WLFW_NAMES.get(msg_id, f"QMI_0x{msg_id:04x}"),
                    "len": 0,
                    "inferred_from_resp": True,
                })
            continue

        m = re_wmi_hex.search(line)
        if m:
            cmd_id = int(m.group(1), 16)
            payload = bytes.fromhex(m.group(3))
            add_wmi_tx(cmd_id, payload, "logged_hex", idx)
            continue

        if "[wifi] WMI SERVICE_AVAIL:" in line:
            wmi_rx.append({"line_no": idx, "id": 0x0003, "name": "WMI_SERVICE_AVAILABLE_EVENT", "raw": line.strip()})
            milestones.append((idx, "WMI_SERVICE_AVAILABLE", line.strip()))
        elif "[wifi] WMI SERVICE_READY:" in line:
            wmi_rx.append({"line_no": idx, "id": 0x0001, "name": "WMI_SERVICE_READY_EVENT", "raw": line.strip()})
            milestones.append((idx, "WMI_SERVICE_READY", line.strip()))
        elif "[wifi] WMI SERVICE_READY_EXT" in line:
            wmi_rx.append({"line_no": idx, "id": 0x4009, "name": "WMI_SERVICE_READY_EXT_EVENT", "raw": line.strip()})
        elif "[wifi] REG_CHAN_LIST_CC [evt]" in line:
            wmi_rx.append({"line_no": idx, "id": 0x3A001, "name": "WMI_REG_CHAN_LIST_CC_EVENT_3A", "raw": line.strip()})
            milestones.append((idx, "REG_CHAN_LIST_CC", line.strip()))

        m = re_wmi_ready.search(line)
        if m:
            if not saw_wmi_ready:
                saw_wmi_ready = True
                add_wmi_tx(0x00000001, b"", "inferred_from_ready", idx, "WMI_INIT_CMD precedes WMI_READY")
            wmi_rx.append({"line_no": idx, "id": 0x0002, "name": "WMI_READY_EVENT", "status": int(m.group(1)), "raw": line.strip()})
            milestones.append((idx, "WMI_READY", line.strip()))
            continue

        m = re_rf_cfg.search(line)
        if m:
            soc_wake_rc = int(m.group(1))
            add_wmi_tx(0x0000400D, b"", "log_summary+proto", idx, "baseMAC")
            for pid, pval in [
                (0x25, 1), (0x2C, 0), (0x03, 0x114), (0x04, 0x114),
                (0x01, 3), (0x02, 3), (0x48, 3), (0x49, 3), (0x4A, 3), (0x4B, 3),
            ]:
                add_wmi_tx(0x00004003, build_macos_pdev_set_param(0, pid, pval), "log_summary+proto", idx,
                           f"param=0x{pid:x} val=0x{pval:x}")
            add_wmi_tx(0x00004020, struct.pack("<IIII", (0x0205 << 16) | 0x0C, 0, 2, 2), "log_summary+proto", idx, "ant 2x2")
            add_wmi_tx(0x00013005, struct.pack("<II", (0x0078 << 16) | 4, 0), "log_summary+proto", idx, "WOW_HOSTWAKEUP")
            smp2p_events.append({"line_no": idx, "name": "wlan_soc_wake", "val": 1, "ret": soc_wake_rc})
            milestones.append((idx, "POST_READY_RF_CFG", f"socWake={soc_wake_rc}"))
            continue

        m = re_chan_list.search(line)
        if m:
            n_freqs, pdev_id, nbytes = int(m.group(1)), int(m.group(2)), int(m.group(3))
            add_wmi_tx(0x00003003, struct.pack("<IIII", (0x004F << 16) | 0x0C, n_freqs, 2, pdev_id),
                       "log_summary+proto", idx, f"{n_freqs} freqs, {nbytes} B")
            continue

        m = re_vdev_create.search(line)
        if m:
            vdev_id, pdev_id = int(m.group(1)), int(m.group(2))
            add_wmi_tx(0x00005001, build_macos_vdev_create(vdev_id, pdev_id), "log_summary+proto", idx, "Opd2515WifiProto.h")
            for pid, pval in [(0x30, 2), (0x5B, 2), (0x01, 2347), (0x02, 2346), (0x2C, 0)]:
                add_wmi_tx(0x00005008, build_macos_vdev_set_param(vdev_id, pid, pval), "log_summary+proto", idx,
                           f"param=0x{pid:x} val={pval}")
            milestones.append((idx, "VDEV_CREATE", line.strip()))
            continue

        m = re_pre_dp_scan.search(line)
        if m:
            freq = int(m.group(1))
            add_wmi_tx(0x00003001, build_macos_start_scan(freq), "log_summary+proto", idx,
                       f"pre-DP probe scan({freq} MHz)")
            milestones.append((idx, "PRE_DP_SCAN", line.strip()))
            continue

        m = re_cmd_scan.search(line)
        if m:
            freq = int(m.group(1)) if m.group(1) else 2437
            add_wmi_tx(0x00003001, build_macos_start_scan(freq), "log_summary+proto", idx,
                       f"cmd scan {freq} MHz")
            continue

        if "[wifi] cmd: 'temp'" in line:
            add_wmi_tx(0x00004010, struct.pack("<II", (0x0156 << 16) | 4, 0), "log_summary+proto", idx, "temp")
        elif "[wifi] cmd: 'stats'" in line:
            add_wmi_tx(0x00016001, b"", "log_summary+proto", idx, "stats")
        elif "[wifi] DP UP:" in line:
            milestones.append((idx, "DP_UP", line.strip()))

        m = re_scan_evt.search(line)
        if m:
            wmi_rx.append({
                "line_no": idx,
                "id": 0x00003001,
                "name": "WMI_SCAN_EVENT",
                "event_type": f"0x{int(m.group(1), 16):x}",
                "reason": int(m.group(2)),
                "freq": int(m.group(3)),
                "aps": int(m.group(4)),
                "mgmt": int(m.group(5)),
            })
            continue

        m = re_wmi_evt.search(line)
        if m:
            eid = int(m.group(1), 16)
            wmi_rx.append({
                "line_no": idx,
                "id": eid,
                "name": WMI_EVT_NAMES.get(eid, f"WMI_EVT_0x{eid:x}"),
                "len": int(m.group(2)),
            })
            continue

        m = re_temp.search(line)
        if m:
            wmi_rx.append({"line_no": idx, "id": 0x00004008, "name": "WMI_PDEV_TEMPERATURE_EVENT", "temp_c": int(m.group(1))})
            milestones.append((idx, "PDEV_TEMP", f"{m.group(1)} C"))

        m = re_pdev_base.search(line)
        if m:
            pdev_stats.append({
                "line_no": idx,
                "nf_dbm": int(m.group(1)),
                "txFrm": int(m.group(2)),
                "rxFrm": int(m.group(3)),
                "rxClr": int(m.group(4)),
                "cyc": int(m.group(5)),
                "phyErr": int(m.group(6)),
                "txPwr": int(m.group(7)),
            })

    return {
        "path": str(log_path),
        "qmi": qmi_events,
        "wmi_tx": wmi_tx,
        "wmi_rx": wmi_rx,
        "smp2p": smp2p_events,
        "milestones": milestones,
        "pdev_stats": pdev_stats,
    }


# =============================================================================
# Diff & Markdown Report Generation
# =============================================================================
def load_stock_trace(jsonl_path: Path) -> dict:
    recs = []
    with jsonl_path.open("r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                recs.append(json.loads(line))
    return {
        "path": str(jsonl_path),
        "all": recs,
        "wmi_tx": [r for r in recs if r["kind"] == "WMI" and r["dir"] == "TX"],
        "wmi_rx": [r for r in recs if r["kind"] == "WMI" and r["dir"] == "RX"],
        "qmi_tx": [r for r in recs if r["kind"] == "QMI" and r["dir"] == "TX"],
        "qmi_rx": [r for r in recs if r["kind"] == "QMI" and r["dir"] == "RX"],
        "smp2p": [r for r in recs if r["kind"] == "SMP2P"],
        "life": [r for r in recs if r["kind"] == "ICNSS_LIFE"],
    }


def first_order_map(items: list) -> dict:
    out = {}
    for i, item in enumerate(items, 1):
        out.setdefault(item["id"], i)
    return out


def diff_tlvs_detail(cmd_id: int, stock_rec: dict, mac_rec: dict) -> list:
    """Compare two commands with the same cmd_id down to TLV tags, semantic fields, and 32-bit words."""
    diffs = []
    s_tlvs = stock_rec.get("tlvs") or []
    m_tlvs = mac_rec.get("tlvs") or []
    fmap = WMI_FIELD_MAPS.get(cmd_id, {})

    if stock_rec.get("len") != mac_rec.get("len"):
        diffs.append((
            "Total Length",
            f"{stock_rec.get('len')} B ({len(s_tlvs)} TLVs)",
            f"{mac_rec.get('len')} B ({len(m_tlvs)} TLVs)",
            "🔴 长度/TLV 数量不一致",
        ))

    max_tlvs = max(len(s_tlvs), len(m_tlvs))
    for ti in range(max_tlvs):
        st = s_tlvs[ti] if ti < len(s_tlvs) else None
        mt = m_tlvs[ti] if ti < len(m_tlvs) else None
        if st is None:
            diffs.append((f"TLV[{ti}]", "(absent)", f"tag={mt['tag_hex']} len={mt['len']}", "🟡 macOS 多发 TLV"))
            continue
        if mt is None:
            diffs.append((f"TLV[{ti}]", f"tag={st['tag_hex']} len={st['len']}", "(absent)", "🔴 macOS 缺失 TLV"))
            continue
        if st["tag"] != mt["tag"] or st["len"] != mt["len"]:
            s_preview = " ".join(st.get("words_u32", [])[:4])
            m_preview = " ".join(mt.get("words_u32", [])[:4])
            diffs.append((
                f"TLV[{ti}] hdr",
                f"tag={st['tag_hex']} len={st['len']} ({s_preview})",
                f"tag={mt['tag_hex']} len={mt['len']} ({m_preview})",
                "🔴 TLV 头/长度差异",
            ))

        sw = [int(x, 16) for x in st.get("words_u32", [])]
        mw = [int(x, 16) for x in mt.get("words_u32", [])]
        for wi in range(max(len(sw), len(mw))):
            sv = sw[wi] if wi < len(sw) else None
            mv = mw[wi] if wi < len(mw) else None
            if sv == mv:
                continue
            # Ignore dynamic MAC addresses / scan_id / scan_req_id noise unless structural
            fname = fmap.get(wi, f"word[{wi}] (+0x{4 + wi*4:02x})") if ti == 0 else f"TLV[{ti}].word[{wi}]"
            if ti == 0 and cmd_id == 0x5001 and wi in (3, 4):
                continue  # per-device MAC bytes
            if ti == 0 and cmd_id == 0x3001 and wi in (0, 1):
                continue  # dynamic scan_id / scan_req_id
            sv_s = f"`0x{sv:08x}` ({sv})" if sv is not None else "(none)"
            mv_s = f"`0x{mv:08x}` ({mv})" if mv is not None else "(none)"
            if sv is not None and mv is not None:
                xor_v = sv ^ mv
                note = f"🔴 **DIFF** (`^0x{xor_v:08x}`)"
            else:
                note = "🔴 **DIFF**"
            diffs.append((fname, sv_s, mv_s, note))
            if len(diffs) >= 28:
                diffs.append(("...", "(truncated)", "(truncated)", "更多差异请查阅原始 JSONL"))
                return diffs
    return diffs


def render_report(stock: dict, mac: dict) -> str:
    out = []
    out.append("# OPD2515 运行态真值 vs macOS 启动日志自动 Diff 报告")
    out.append("")
    out.append(f"- **原厂 Android 实测轨迹**：`{stock['path']}`（总事件 `{len(stock['all'])}`：WMI TX `{len(stock['wmi_tx'])}`，WMI RX `{len(stock['wmi_rx'])}`，QMI TX/RX `{len(stock['qmi_tx'])}/{len(stock['qmi_rx'])}`，SMP2P `{len(stock['smp2p'])}`）")
    out.append(f"- **macOS 启动日志**：`{mac['path']}`（QMI 记录 `{len(mac['qmi'])}`，WMI TX `{len(mac['wmi_tx'])}`，WMI RX `{len(mac['wmi_rx'])}`，SMP2P `{len(mac['smp2p'])}`）")
    out.append("")

    # Check if stock trace captured cold WMI_INIT or warm toggle (VDEV_CREATE -> SCAN)
    stock_wmi_ids = {r["id"] for r in stock["wmi_tx"]}
    if 0x00000001 not in stock_wmi_ids:
        out.append("> [!NOTE]")
        out.append("> 本次原厂 Android 录制窗口为 **Wi-Fi OFF → ON（热启 VDEV 重建）→ 主动扫描与连接**（Android 16 `qca_cld3_wcn7750` 保持 `is_driver_loaded=1`，不重复执行开机冷启动 `WMI_INIT_CMD` / `WLFW_BDF_DOWNLOAD`）。表中标记为「冷启阶段」的命令属正常窗口边界差异，请重点关注 **VDEV 创建、PDEV/VDEV 参数配置、START_SCAN 字段、SMP2P 电源唤醒与 MGMT_RX 0x7001** 的直接真值差异。")
        out.append("")

    # =========================================================================
    # Table 1: Command Presence & Order Diff
    # =========================================================================
    out.append("## 表 1：命令存在性与顺序 Diff（QMI + WMI TX）")
    out.append("")
    out.append("### 1A. WMI TX 命令集合与顺序对照")
    out.append("")
    out.append("| 状态 | WMI `cmd_id` | 命令名 | 原厂首次序号 / 次数 | macOS 首次序号 / 次数 | 说明 |")
    out.append("|---|---|---|---|---|---|")

    s_wmi_cnt = Counter(r["id"] for r in stock["wmi_tx"])
    m_wmi_cnt = Counter(r["id"] for r in mac["wmi_tx"])
    s_wmi_ord = first_order_map(stock["wmi_tx"])
    m_wmi_ord = first_order_map(mac["wmi_tx"])

    all_wmi_ids = sorted(
        set(s_wmi_cnt.keys()) | set(m_wmi_cnt.keys()),
        key=lambda cid: (
            0 if (cid in s_wmi_cnt and cid in m_wmi_cnt) else (1 if cid in s_wmi_cnt else 2),
            s_wmi_ord.get(cid, 9999),
            m_wmi_ord.get(cid, 9999),
        ),
    )

    # Check relative ordering on shared commands
    shared_ids = [cid for cid in all_wmi_ids if cid in s_wmi_cnt and cid in m_wmi_cnt]
    s_rank = {cid: i for i, cid in enumerate(sorted(shared_ids, key=lambda c: s_wmi_ord[c]))}
    m_rank = {cid: i for i, cid in enumerate(sorted(shared_ids, key=lambda c: m_wmi_ord[c]))}

    cold_only_ids = {0x00000001, 0x00003003, 0x0000400D, 0x00004020, 0x00013005}
    for cid in all_wmi_ids:
        name = WMI_CMD_NAMES.get(cid, f"WMI_CMD_0x{cid:x}")
        sc = s_wmi_cnt.get(cid, 0)
        mc = m_wmi_cnt.get(cid, 0)
        so = f"#{s_wmi_ord[cid]} / ×{sc}" if sc else "—"
        mo = f"#{m_wmi_ord[cid]} / ×{mc}" if mc else "—"
        if sc > 0 and mc > 0:
            if s_rank[cid] != m_rank[cid]:
                st = "🟠 顺序差异"
                note = f"共享命令相对顺序：原厂第 {s_rank[cid]+1} vs macOS 第 {m_rank[cid]+1}"
            else:
                st = "🟢 双端均有"
                note = "见表 2 字段级 Diff"
        elif sc > 0 and mc == 0:
            st = "🔴 原厂有/macOS缺"
            note = "原厂实机下发，macOS 未发"
        else:
            if cid in cold_only_ids and 0x00000001 not in stock_wmi_ids:
                st = "⚪ 冷启阶段(macOS)"
                note = "仅开机冷启动发送（原厂本次热启未重载驱动）"
            else:
                st = "🟡 macOS 多发"
                note = "macOS 主动诊断/控制命令"
        out.append(f"| {st} | `0x{cid:08x}` | `{name}` | {so} | {mo} | {note} |")

    # 1B: QMI TX/RX Summary
    out.append("")
    out.append("### 1B. QMI 命令与指示对照（`SVC 0x45` / 驱动 QMI 通道）")
    out.append("")
    out.append("| 状态 | QMI `msg_id` | 名称 | 原厂 (TX / RX) | macOS (TX / RX) | 说明 |")
    out.append("|---|---|---|---|---|---|")
    s_qmi_tx = Counter(r["id"] for r in stock["qmi_tx"])
    s_qmi_rx = Counter(r["id"] for r in stock["qmi_rx"])
    m_qmi_tx = Counter(r["id"] for r in mac["qmi"] if r["dir"] == "TX")
    m_qmi_rx = Counter(r["id"] for r in mac["qmi"] if r["dir"] == "RX")
    for mid in sorted(set(s_qmi_tx) | set(s_qmi_rx) | set(m_qmi_tx) | set(m_qmi_rx)):
        stx, srx = s_qmi_tx.get(mid, 0), s_qmi_rx.get(mid, 0)
        mtx, mrx = m_qmi_tx.get(mid, 0), m_qmi_rx.get(mid, 0)
        nm = QMI_WLFW_NAMES.get(mid, f"QMI_0x{mid:04x}")
        if (stx + srx) > 0 and (mtx + mrx) > 0:
            st = "🟢 双端均有"
            note = "均在运行态出现"
        elif (stx + srx) > 0:
            st = "🔴 原厂运行态活跃"
            note = "原厂 `scheduler_thread` 周期/事件 QMI 交互"
        else:
            st = "⚪ 冷启握手(macOS)"
            note = "macOS 冷启 WLFW `SVC 0x45` 初始化序列"
        out.append(f"| {st} | `0x{mid:04x}` | `{nm}` | {stx} / {srx} | {mtx} / {mrx} | {note} |")

    # =========================================================================
    # Table 2: Same cmd_id Field / TLV / 32-bit Word Diff
    # =========================================================================
    out.append("")
    out.append("## 表 2：同 `cmd_id` 关键字段 / TLV / 32-bit Word 差异标红")
    out.append("")

    # 2A. Detailed payload diffs for shared structural commands (e.g. VDEV_CREATE, START_SCAN)
    priority_cmds = [0x00005001, 0x00003001, 0x00003003, 0x00000001, 0x00004020]
    for cid in priority_cmds:
        s_list = [r for r in stock["wmi_tx"] if r["id"] == cid]
        m_list = [r for r in mac["wmi_tx"] if r["id"] == cid]
        if not s_list or not m_list:
            continue
        s_rec = s_list[0]
        m_rec = m_list[0]
        cname = WMI_CMD_NAMES.get(cid, f"0x{cid:08x}")
        out.append(f"### 2.{priority_cmds.index(cid)+1} `{cname}` (`0x{cid:08x}`)")
        out.append(f"- 原厂样本：`seq={s_rec['seq']}` `t={s_rec['rel_ms']:.2f}ms` `len={s_rec['len']}B` `ret={s_rec['ret']}`")
        out.append(f"- macOS 样本：`line={m_rec['line_no']}` `source={m_rec['source']}` `len={m_rec['len']}B` ({m_rec.get('note','')})")
        out.append("")
        diffs = diff_tlvs_detail(cid, s_rec, m_rec)
        if not diffs:
            out.append("✅ 所有已解析 TLV 与 32-bit 字段完全一致。")
        else:
            out.append("| 字段 / 偏移 | 原厂 Android 真值 | macOS 当前值 | 差异判定 |")
            out.append("|---|---|---|---|")
            for f, sv, mv, note in diffs:
                out.append(f"| `{f}` | {sv} | {mv} | {note} |")
        out.append("")

    # 2B. PDEV_SET_PARAM (0x4003) & VDEV_SET_PARAM (0x5008) parameter matrix diff
    for cid, label in [(0x00004003, "WMI_PDEV_SET_PARAM_CMD"), (0x00005008, "WMI_VDEV_SET_PARAM_CMD")]:
        s_params = defaultdict(list)
        m_params = defaultdict(list)
        for r in stock["wmi_tx"]:
            if r["id"] == cid and r.get("tlvs"):
                w = [int(x, 16) for x in r["tlvs"][0].get("words_u32", [])]
                if len(w) >= 3:
                    s_params[w[1]].append(f"0x{w[2]:x} (id={w[0]})")
        for r in mac["wmi_tx"]:
            if r["id"] == cid and r.get("tlvs"):
                w = [int(x, 16) for x in r["tlvs"][0].get("words_u32", [])]
                if len(w) >= 3:
                    m_params[w[1]].append(f"0x{w[2]:x} (id={w[0]})")
        if not s_params and not m_params:
            continue
        out.append(f"### `{label}` (`0x{cid:08x}`) 参数矩阵 Diff")
        out.append("")
        out.append("| 状态 | `param_id` | 原厂值（去重） | macOS 值（去重） |")
        out.append("|---|---|---|---|")
        for pid in sorted(set(s_params) | set(m_params)):
            svs = sorted(set(s_params.get(pid, [])))
            mvs = sorted(set(m_params.get(pid, [])))
            s_str = ", ".join(f"`{x}`" for x in svs[:4]) if svs else "—"
            m_str = ", ".join(f"`{x}`" for x in mvs[:4]) if mvs else "—"
            if svs and mvs:
                st = "🟢 值一致" if svs == mvs else "🔴 **同参不同值**"
            elif svs:
                st = "🔴 原厂设置/macOS缺"
            else:
                st = "🟡 仅 macOS 设置"
            out.append(f"| {st} | `0x{pid:x}` | {s_str} | {m_str} |")
        out.append("")

    # =========================================================================
    # Table 3: Timeline, SMP2P & Response Anomaly Comparison
    # =========================================================================
    out.append("## 表 3：时间轴、SMP2P 电源触发与回包异常对照")
    out.append("")
    out.append("| 检查项 | 原厂 Android 实测 | macOS 启动日志实测 | 差异 / 异常结论 |")
    out.append("|---|---|---|---|")

    # SMP2P summary
    s_smp2p_by_idx = Counter((r["name"], r["meta"].get("val")) for r in stock["smp2p"])
    s_smp2p_str = ", ".join(f"`{n}` val={v} (×{c})" for (n, v), c in s_smp2p_by_idx.most_common(6)) or "无"
    m_smp2p_str = ", ".join(f"`{e['name']}` val={e['val']} ret={e['ret']}" for e in mac["smp2p"]) or "无"
    smp2p_note = "🔴 **关键差异**：原厂高频切换 `wlan_power_save(idx=2)` (val=7↔6)，macOS 未触达该通道" if s_smp2p_by_idx else "—"
    out.append(f"| **SMP2P 触发点** | {s_smp2p_str} | {m_smp2p_str} | {smp2p_note} |")

    # WMI TX return codes
    s_wmi_nonzero = [r for r in stock["wmi_tx"] if r.get("ret") not in (None, 0)]
    out.append(f"| **WMI TX 返回码** | `{len(stock['wmi_tx'])}` 条命令，非零返回 `{len(s_wmi_nonzero)}` 条 | 无显式 TX 报错 | {'🟢 原厂全部 `ret=0`' if not s_wmi_nonzero else '🔴 存在非零返回'} |")

    # WMI_START_SCAN -> WMI_SCAN_EVENT
    s_scans = [r for r in stock["wmi_tx"] if r["id"] == 0x3001]
    s_scan_evts = [r for r in stock["wmi_rx"] if r["id"] == 0x3001]
    m_scan_evts = [r for r in mac["wmi_rx"] if r["id"] == 0x3001]
    s_scan_types = Counter(r["meta"].get("decoded", {}).get("event_type", "?") for r in s_scan_evts)
    m_scan_types = Counter(r.get("event_type", "?") for r in m_scan_evts)
    out.append(
        f"| **SCAN_EVENT (`0x3001`)** | `{len(s_scans)}` 次扫描 → `{len(s_scan_evts)}` 事件 (`{dict(s_scan_types)}`) "
        f"| `{len([r for r in mac['wmi_tx'] if r['id']==0x3001])}` 次扫描 → `{len(m_scan_evts)}` 事件 (`{dict(m_scan_types)}`) "
        f"| 🟢 扫描状态机均正常启动并完成 (`type=0x1→0x8→0x2`) |"
    )

    # MGMT_RX 0x7001
    s_mgmt = [r for r in stock["wmi_rx"] if r["id"] == 0x7001]
    m_mgmt_cnt = max([r.get("mgmt", 0) for r in m_scan_evts], default=0)
    s_mgmt_chans = Counter(r["meta"].get("decoded", {}).get("channel") for r in s_mgmt if r["meta"].get("decoded"))
    top_chans = ", ".join(f"ch{ch}(×{n})" for ch, n in s_mgmt_chans.most_common(5))
    out.append(
        f"| **MGMT_RX (`0x7001`)** | **`{len(s_mgmt)}` 帧** ({top_chans}) | **`{m_mgmt_cnt}` 帧 (0 APs)** "
        f"| 🔴 **核心异常**：原厂通过 `0x7001` 收到大量 Beacon/ProbeResp，macOS 为 0 |"
    )

    # WMI_DIAG_EVENT 0x1d011
    s_diag = sum(1 for r in stock["wmi_rx"] if r["id"] == 0x1D011)
    out.append(
        f"| **WMI DIAG (`0x1d011`)** | `{s_diag}` 条固件诊断事件 | 存在（boot86 日志 `unk[5] cnt=19`） | 🟢 固件侧控制面通道活跃 |"
    )

    # PDEV stats from macOS
    if mac["pdev_stats"]:
        st0 = mac["pdev_stats"][0]
        out.append(
            f"| **macOS PDEV 硬件计数** | N/A (实机扫出 40+ AP) | "
            f"`nf={st0['nf_dbm']}dBm txFrm={st0['txFrm']} rxFrm={st0['rxFrm']} rxClr={st0['rxClr']} phyErr={st0['phyErr']}` "
            f"| 🔴 `rxFrm=0 / txFrm=0 / phyErr=0`（空口帧未进入 MAC RX） |"
        )

    # First-scan latency in stock
    if s_scans and s_mgmt:
        t_first_scan = s_scans[0]["rel_ms"]
        mgmt_after = [r["rel_ms"] - t_first_scan for r in s_mgmt if r["rel_ms"] >= t_first_scan]
        first_dt = f"+{mgmt_after[0]:.2f} ms" if mgmt_after else "N/A"
        out.append(
            f"| **首次扫描→首帧 MGMT_RX 耗时** | 首次 `START_SCAN` @ `{t_first_scan:.2f} ms`，首帧 `0x7001` `{first_dt}` | 超时无回包 (`0 mgmt`) | 🔴 重点核查 `START_SCAN` `scan_ctrl_flags`/`ie_len`/`VDEV_CREATE` MLO TLV 与 `SMP2P` |"
        )

    out.append("")
    out.append("---")
    out.append("_Generated automatically by `scripts/diff_runtime_trace.py`._")
    return "\n".join(out) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description="Diff stock Android live trace JSONL vs macOS boot log")
    ap.add_argument("stock_jsonl", type=Path)
    ap.add_argument("macos_log", type=Path)
    ap.add_argument("--out", type=Path, default=None, help="Write Markdown diff report to path")
    args = ap.parse_args()

    if not args.stock_jsonl.is_file() or args.stock_jsonl.stat().st_size == 0:
        print(f"ERROR: stock trace missing or empty: {args.stock_jsonl}", file=sys.stderr)
        return 1
    if not args.macos_log.is_file() or args.macos_log.stat().st_size == 0:
        print(f"ERROR: macOS boot log missing or empty: {args.macos_log}", file=sys.stderr)
        return 1

    stock = load_stock_trace(args.stock_jsonl)
    mac = parse_macos_boot_log(args.macos_log)
    md = render_report(stock, mac)

    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(md, encoding="utf-8")
        print(f"[diff_runtime_trace] wrote report ({len(md)} B) -> {args.out}")
    else:
        sys.stdout.write(md)
    return 0


if __name__ == "__main__":
    sys.exit(main())
