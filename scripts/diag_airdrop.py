#!/usr/bin/env python3
"""One-shot 5-layer AirDrop / AWDL / BLE Continuity health diagnostic for OPD2515.

Collects all 5 stack layers in a single pass (~8-12s, zero serial round-trip bloat):
  Layer 1 — Kernel Wi-Fi / AWDL / WPSS / SMMU (1 serial session)
  Layer 2 — Kernel BT MultiAdv / HCI errors + bluetoothd LE scan state
  Layer 3 — wifip2pd bind + awdl0 interface / NDP + optional active ping6/TCP probe
  Layer 4 — Apple userspace discovery (sharingd / rapportd / identityservicesd / mDNSResponder)
  Layer 5 — Host Mac awdl0 visibility & AirDrop/Rapport LISTEN ports

Supports:
  - Default read-only 5-layer dashboard (`python3 scripts/diag_airdrop.py`)
  - Single-turn E3 A/B ablation matrix (`--matrix [--sudo-file <pw>]`)
  - Offline parser & verdict self-test (`--self-test`, zero hardware needed)

Zero third-party dependencies (Python 3 stdlib only).
"""
from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass, field
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))


@dataclass
class LayerVerdict:
    layer: str
    status: str  # "GREEN" | "YELLOW" | "RED" | "SKIP"
    summary: str
    findings: list[str] = field(default_factory=list)
    metrics: dict[str, Any] = field(default_factory=dict)
    fanout_hint: str = ""


def _run(
    cmd: list[str],
    timeout: float = 20.0,
    stdin_bytes: bytes | None = None,
) -> tuple[int, str, str]:
    try:
        p = subprocess.run(
            cmd,
            input=stdin_bytes,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=timeout,
        )
        return (
            p.returncode,
            p.stdout.decode("utf-8", errors="replace"),
            p.stderr.decode("utf-8", errors="replace"),
        )
    except FileNotFoundError:
        return 127, "", f"not found: {cmd[0]}"
    except subprocess.TimeoutExpired:
        return 124, "", f"timeout after {timeout}s"


def collect_serial_snapshot(wait_sec: float = 5.0, no_lease: bool = False) -> tuple[bool, str]:
    """Run all read-only kernel status commands in ONE serial session."""
    cmd = [
        sys.executable,
        str(ROOT / "scripts" / "usb_console.py"),
        "--wait",
        str(wait_sec),
        "--step",
        "send:s6 wifi status",
        "--step",
        "sleep:0.35",
        "--step",
        "send:s6 wifi awdl status",
        "--step",
        "sleep:0.35",
        "--step",
        "send:s6 wifi diag",
        "--step",
        "sleep:0.35",
        "--step",
        "send:bt vsc",
        "--step",
        "sleep:0.35",
        "--step",
        "send:smmu status",
        "--step",
        "sleep:0.35",
        "--tail",
        "0.3",
    ]
    if no_lease:
        cmd.append("--no-lease")
    rc, out, err = _run(cmd, timeout=max(20.0, wait_sec + 12.0))
    combined = out + ("\n" + err if err else "")
    ok = rc == 0 and any(
        tok in combined for tok in ("[wifi]", "[awdl]", "[bt]", "smmu", "ble_madv")
    )
    return ok, combined


def collect_tablet_ssh_snapshot(window: str = "5m", ssh_host: str = "") -> tuple[bool, str]:
    """Run ONE batched SSH command on the tablet to grab interfaces, defaults, and unified logs."""
    pred = (
        'process == "wifip2pd" OR process == "bluetoothd" OR '
        'process == "sharingd" OR process == "rapportd" OR '
        'process == "identityservicesd" OR process == "mDNSResponder"'
    )
    remote = f"""
echo "===BUILD_INFO==="
sysctl -n kern.opd2515.build_info 2>/dev/null || uname -v
echo "===DISCOVERABLE==="
defaults read com.apple.sharingd DiscoverableMode 2>/dev/null || echo "(unset)"
echo "===IFCONFIG_AWDL0==="
ifconfig awdl0 2>&1
echo "===NDP_AWDL0==="
ndp -an 2>/dev/null | grep awdl0 || true
echo "===LOG_COUNTS==="
/usr/bin/log show --last {window} --info --style compact --predicate '{pred}' 2>/dev/null > /tmp/opd_airdrop_diag.log || true
grep -c 'because there is no Wi-Fi' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/wifip2pd_no_wifi=/'
grep -c 'Failed to bind to awdl0' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/wifip2pd_bind_fail=/'
grep -c 'Could not start LE scan' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/bt_le_scan_fail=/'
grep -c 'Waiting for scan state to settle' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/bt_scan_settle_wedge=/'
grep -c 'got a found event when scan is stopped' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/bt_found_while_stopped=/'
grep -c 'Local network prohibited' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/necp_local_net_prohibited=/'
grep -c 'Dropping legacy endpoint' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/sharingd_drop_legacy=/'
grep -c 'ServerRegistrationUnsupported' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/ids_reg_unsupported=/'
grep -c 'status = 6001' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/ids_status_6001=/'
grep -c 'Failed to add AWDL discovery client' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/mdns_awdl_client_fail=/'
grep -c 'PairVerify' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/rapport_pair_verify=/'
grep -c 'SameAccountDevice' /tmp/opd_airdrop_diag.log 2>/dev/null | sed 's/^/rapport_same_account=/'
echo "===LOG_SAMPLES==="
grep -E 'because there is no Wi-Fi|Failed to bind|Could not start LE scan|Waiting for scan state to settle|Local network prohibited|Dropping legacy endpoint|ServerRegistrationUnsupported|status = 6001|Failed to add AWDL discovery client|PairVerify|RPNWDiscoverySession|alloy\\.nearby' /tmp/opd_airdrop_diag.log 2>/dev/null | tail -n 30 || true
rm -f /tmp/opd_airdrop_diag.log
"""
    cmd = [sys.executable, str(ROOT / "scripts" / "pad_connect.py"), "ssh"]
    if ssh_host:
        cmd.extend(["--host", ssh_host])
    cmd.append(remote.strip())
    rc, out, err = _run(cmd, timeout=30.0)
    ok = rc == 0 and "===IFCONFIG_AWDL0===" in out
    return ok, out + ("\n" + err if err else "")


def collect_host_snapshot() -> dict[str, Any]:
    """Read local Host Mac awdl0 address, NDP peers, and AirDrop/Rapport LISTEN ports."""
    info: dict[str, Any] = {
        "host_awdl_ll": None,
        "host_awdl_mac": None,
        "ndp_peers": [],
        "listen_ports": [],
    }
    rc, out, _ = _run(["ifconfig", "awdl0"], timeout=3.0)
    if rc == 0:
        m_mac = re.search(r"ether\s+([0-9a-f:]{17})", out, re.I)
        if m_mac:
            info["host_awdl_mac"] = m_mac.group(1).lower()
        m_ip = re.search(r"inet6\s+(fe80::[0-9a-f:]+)%awdl0", out, re.I)
        if m_ip:
            info["host_awdl_ll"] = m_ip.group(1).lower()

    rc, out, _ = _run(["ndp", "-an"], timeout=3.0)
    if rc == 0:
        for line in out.splitlines():
            if "awdl0" in line:
                parts = line.split()
                if len(parts) >= 2:
                    info["ndp_peers"].append({"ip": parts[0], "mac": parts[1].lower()})

    rc, out, _ = _run(["netstat", "-an", "-p", "tcp"], timeout=3.0)
    if rc == 0:
        ports: set[int] = set()
        for line in out.splitlines():
            if "LISTEN" not in line:
                continue
            for p in (8770, 56768, 56769):
                if f".{p} " in line or f".{p}\t" in line:
                    ports.add(p)
        info["listen_ports"] = sorted(ports)
    return info


def _split_sections(text: str) -> dict[str, str]:
    sections: dict[str, str] = {}
    cur = "_preamble"
    buf: list[str] = []
    for line in text.splitlines():
        m = re.match(r"^===([A-Z0-9_]+)===$", line.strip())
        if m:
            sections[cur] = "\n".join(buf)
            cur = m.group(1)
            buf = []
        else:
            buf.append(line)
    sections[cur] = "\n".join(buf)
    return sections


def parse_serial_layers(serial_text: str) -> tuple[LayerVerdict, LayerVerdict, dict[str, Any]]:
    """Parse Layer 1 (Wi-Fi/AWDL/SMMU) and kernel half of Layer 2 (BT) from serial output."""
    wifi_metrics: dict[str, Any] = {}
    wifi_findings: list[str] = []

    # en0 status (freq / bw / he / link)
    m_en0 = re.search(
        r"\[wifi\][^\n]*?freq=(\d+)[^\n]*?(?:bw=(\d+))?[^\n]*?(?:he=(\d+))?",
        serial_text,
    )
    if m_en0:
        wifi_metrics["en0_freq"] = int(m_en0.group(1))
        if m_en0.group(2):
            wifi_metrics["en0_bw"] = int(m_en0.group(2))
        if m_en0.group(3):
            wifi_metrics["en0_he"] = int(m_en0.group(3))

    # awdl status line
    m_awdl = re.search(
        r"\[awdl\]\s+en=(\d+)\s+vdev1\(cr=(\d+)\s+st=(\d+)\s+up=(\d+)\)\s+freq=(\d+)\(ch(\d+),bw=(\d+)\)\s+mac=([0-9a-f:]{17})",
        serial_text,
        re.I,
    )
    if m_awdl:
        wifi_metrics.update(
            {
                "awdl_en": int(m_awdl.group(1)),
                "vdev1_cr": int(m_awdl.group(2)),
                "vdev1_st": int(m_awdl.group(3)),
                "vdev1_up": int(m_awdl.group(4)),
                "awdl_freq": int(m_awdl.group(5)),
                "awdl_ch": int(m_awdl.group(6)),
                "awdl_bw": int(m_awdl.group(7)),
                "awdl_mac": m_awdl.group(8).lower(),
            }
        )
    else:
        m_awdl_off = re.search(
            r"\[awdl\]\s+en=(\d+)\s+vdev1\(cr=(\d+)\s+st=(\d+)\s+up=(\d+)\)",
            serial_text,
        )
        if m_awdl_off:
            wifi_metrics.update(
                {
                    "awdl_en": int(m_awdl_off.group(1)),
                    "vdev1_cr": int(m_awdl_off.group(2)),
                    "vdev1_st": int(m_awdl_off.group(3)),
                    "vdev1_up": int(m_awdl_off.group(4)),
                }
            )

    m_peers = re.search(r"\[awdl\]\s+elect:[^\n]*peers=(\d+)", serial_text)
    if m_peers:
        wifi_metrics["awdl_peers"] = int(m_peers.group(1))

    m_stats = re.search(
        r"\[awdl\]\s+stats:\s+rx_psf=(\d+)\s+rx_mif=(\d+)\s+tx_psf=(\d+)\s+tx_mif=(\d+)\s+tx_data=(\d+)\s+rx_data=(\d+)\s+comp=(\d+)/(\d+)\s+rec=(\d+)",
        serial_text,
    )
    if m_stats:
        wifi_metrics.update(
            {
                "rx_psf": int(m_stats.group(1)),
                "rx_mif": int(m_stats.group(2)),
                "tx_psf": int(m_stats.group(3)),
                "tx_mif": int(m_stats.group(4)),
                "tx_data": int(m_stats.group(5)),
                "rx_data": int(m_stats.group(6)),
                "comp_ok": int(m_stats.group(7)),
                "comp_err": int(m_stats.group(8)),
                "vdev1_rec": int(m_stats.group(9)),
            }
        )

    m_diag = re.search(r"\[wifi\]\s+diag:[^\n]*\bh=(0x[0-9a-fA-F]+)", serial_text)
    if m_diag:
        wifi_metrics["wifi_health"] = m_diag.group(1).lower()

    m_smmu = re.search(r"smmu_err=(\d+)", serial_text)
    if m_smmu:
        wifi_metrics["smmu_err"] = int(m_smmu.group(1))

    if "REJECT NotReady" in serial_text:
        wifi_findings.append("Saw newUserClient REJECT NotReady (cold-boot publish race)")
    if "WMI VDEV 1 BSS PEER_CREATE fail" in serial_text:
        wifi_findings.append("Saw WMI VDEV 1 BSS PEER_CREATE fail (vdev 1 WMI routing broken)")
    if "cmnos_assert" in serial_text:
        wifi_findings.append("Saw WPSS firmware assert (cmnos_assert)")

    l1_status = "GREEN"
    if not wifi_metrics:
        l1_status = "SKIP"
        wifi_findings.append("No [wifi]/[awdl] telemetry captured from serial")
    else:
        if wifi_metrics.get("smmu_err", 0) > 0:
            l1_status = "RED"
            wifi_findings.append(f"smmu_err={wifi_metrics['smmu_err']} (>0)")
        if wifi_metrics.get("awdl_en", 0) == 0 or wifi_metrics.get("vdev1_up", 0) == 0:
            l1_status = "RED"
            wifi_findings.append(
                f"AWDL vdev1 inactive: en={wifi_metrics.get('awdl_en')} "
                f"vdev1(cr={wifi_metrics.get('vdev1_cr')},st={wifi_metrics.get('vdev1_st')},up={wifi_metrics.get('vdev1_up')})"
            )
        if wifi_metrics.get("wifi_health") and wifi_metrics["wifi_health"] != "0xffff":
            l1_status = "RED"
            wifi_findings.append(f"wifi diag health={wifi_metrics['wifi_health']} (!= 0xffff)")
        rec = wifi_metrics.get("vdev1_rec", 0)
        comp_ok = wifi_metrics.get("comp_ok", 0)
        comp_err = wifi_metrics.get("comp_err", 0)
        if rec >= 3:
            l1_status = "RED"
            wifi_findings.append(f"Frequent vdev1 auto-recover (rec={rec}, comp={comp_ok}/{comp_err})")
        elif comp_ok + comp_err > 20 and comp_err * 10 > (comp_ok + comp_err):
            if l1_status == "GREEN":
                l1_status = "YELLOW"
            wifi_findings.append(f"High AWDL Mgmt TX error rate (comp={comp_ok}/{comp_err})")
        if (
            wifi_metrics.get("en0_freq")
            and wifi_metrics.get("awdl_freq")
            and wifi_metrics["en0_freq"] != wifi_metrics["awdl_freq"]
        ):
            wifi_metrics["cross_chan_mcc"] = True
            if l1_status == "GREEN" and wifi_metrics.get("tx_data", 0) > 0 and wifi_metrics.get("rx_data", 0) == 0:
                l1_status = "YELLOW"
                wifi_findings.append(
                    f"Cross-channel MCC ({wifi_metrics['en0_freq']} vs {wifi_metrics['awdl_freq']} MHz) with tx_data>0 & rx_data=0"
                )
        if wifi_findings and l1_status == "GREEN":
            l1_status = "RED"

    l1_summary = (
        f"awdl en={wifi_metrics.get('awdl_en', '?')} vdev1_up={wifi_metrics.get('vdev1_up', '?')} "
        f"freq={wifi_metrics.get('awdl_freq', '?')} peers={wifi_metrics.get('awdl_peers', '?')} "
        f"rec={wifi_metrics.get('vdev1_rec', '?')} comp={wifi_metrics.get('comp_ok', '?')}/{wifi_metrics.get('comp_err', '?')} "
        f"smmu_err={wifi_metrics.get('smmu_err', '?')}"
    )
    l1 = LayerVerdict(
        layer="L1 Kernel Wi-Fi/AWDL/SMMU",
        status=l1_status,
        summary=l1_summary,
        findings=wifi_findings,
        metrics=wifi_metrics,
        fanout_hint="Subagent B: audit Opd2515Wifi.cpp vdev1 / MCC / fw_cache.py WPSS WMI" if l1_status in ("RED", "YELLOW") else "",
    )

    # Layer 2 (kernel BT portion)
    bt_metrics: dict[str, Any] = {}
    bt_findings: list[str] = []
    m_madv = re.search(
        r"ble_madv:\s+enSlots=(\d+)\s+hwOn=(\d+)\s+tx=(\d+)\s+ccOk=(\d+)\s+ccErr=(\d+)",
        serial_text,
    )
    if m_madv:
        bt_metrics.update(
            {
                "madv_enSlots": int(m_madv.group(1)),
                "madv_hwOn": int(m_madv.group(2)),
                "madv_tx": int(m_madv.group(3)),
                "madv_ccOk": int(m_madv.group(4)),
                "madv_ccErr": int(m_madv.group(5)),
            }
        )

    hci_errs: list[dict[str, Any]] = []
    for m in re.finditer(
        r"err\[\d+\]\s+op=(0x[0-9a-fA-F]+)\s+st=(0x[0-9a-fA-F]+)\s+cnt=(\d+)",
        serial_text,
    ):
        entry = {"op": m.group(1).lower(), "st": m.group(2).lower(), "cnt": int(m.group(3))}
        hci_errs.append(entry)
    if hci_errs:
        bt_metrics["hci_errs"] = hci_errs

    l2_status = "GREEN" if (m_madv or hci_errs) else "SKIP"
    for e in hci_errs:
        if e["op"] == "0x200b" and e["st"] == "0x0c" and e["cnt"] > 0:
            l2_status = "RED"
            bt_findings.append(
                f"BT HCI 0x200B (LE Set Scan Params) rejected with 0x0C Command Disallowed x{e['cnt']} (0x200C/0x200B race)"
            )
        elif e["op"] == "0x2005" and e["st"] == "0x0c" and e["cnt"] >= 5:
            l2_status = "RED"
            bt_findings.append(
                f"BT HCI 0x2005 (LE Set Random Addr) rejected with 0x0C x{e['cnt']} (HW scan stuck ON)"
            )
    if bt_metrics.get("madv_ccErr", 0) > 0:
        if l2_status != "RED":
            l2_status = "YELLOW"
        bt_findings.append(f"ble_madv ccErr={bt_metrics['madv_ccErr']}")

    l2 = LayerVerdict(
        layer="L2 BT/BLE Continuity",
        status=l2_status,
        summary=f"madv(enSlots={bt_metrics.get('madv_enSlots', '?')}, ccErr={bt_metrics.get('madv_ccErr', '?')}, hciErrs={len(hci_errs)})",
        findings=bt_findings,
        metrics=bt_metrics,
        fanout_hint="Subagent A: audit Opd2515BtProto.h / Opd2515Bluetooth.c & bluetoothd scan state" if l2_status in ("RED", "YELLOW") else "",
    )
    return l1, l2, {"awdl_mac": wifi_metrics.get("awdl_mac")}


def parse_ssh_layers(
    ssh_text: str, l2: LayerVerdict
) -> tuple[LayerVerdict, LayerVerdict, dict[str, Any]]:
    """Augment Layer 2 with bluetoothd logs, and build Layer 3 (wifip2pd/awdl0) & Layer 4 (Apple stack)."""
    sec = _split_sections(ssh_text)
    counts: dict[str, int] = {}
    for line in sec.get("LOG_COUNTS", "").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            try:
                counts[k.strip()] = int(v.strip())
            except ValueError:
                pass

    # Merge bluetoothd log signals into Layer 2
    l2.metrics.update(
        {
            "bt_le_scan_fail": counts.get("bt_le_scan_fail", 0),
            "bt_scan_settle_wedge": counts.get("bt_scan_settle_wedge", 0),
            "bt_found_while_stopped": counts.get("bt_found_while_stopped", 0),
        }
    )
    if counts.get("bt_le_scan_fail", 0) > 0 or counts.get("bt_scan_settle_wedge", 0) > 0:
        l2.status = "RED"
        l2.findings.append(
            f"bluetoothd LE scan wedged: leScanFail={counts.get('bt_le_scan_fail', 0)}, "
            f"settleWedge={counts.get('bt_scan_settle_wedge', 0)}, "
            f"foundWhileStopped={counts.get('bt_found_while_stopped', 0)}"
        )
        l2.fanout_hint = "Subagent A: audit Opd2515BtProto.h / Opd2515Bluetooth.c & bluetoothd scan state"
    elif l2.status == "SKIP" and sec.get("LOG_COUNTS"):
        l2.status = "GREEN"
    l2.summary += (
        f" | bluetoothd(scanFail={counts.get('bt_le_scan_fail', 0)}, "
        f"wedge={counts.get('bt_scan_settle_wedge', 0)})"
    )

    # Layer 3: wifip2pd & awdl0 interface / NDP
    if_out = sec.get("IFCONFIG_AWDL0", "")
    ndp_lines = [l.strip() for l in sec.get("NDP_AWDL0", "").splitlines() if l.strip()]
    l3_metrics: dict[str, Any] = {
        "awdl0_up_running": ("UP" in if_out and "RUNNING" in if_out),
        "awdl0_ll": None,
        "awdl0_mac": None,
        "ndp_peer_count": len(ndp_lines),
        "wifip2pd_no_wifi": counts.get("wifip2pd_no_wifi", 0),
        "wifip2pd_bind_fail": counts.get("wifip2pd_bind_fail", 0),
    }
    m_ll = re.search(r"inet6\s+(fe80::[0-9a-f:]+)%awdl0", if_out, re.I)
    if m_ll:
        l3_metrics["awdl0_ll"] = m_ll.group(1).lower()
    m_mac = re.search(r"ether\s+([0-9a-f:]{17})", if_out, re.I)
    if m_mac:
        l3_metrics["awdl0_mac"] = m_mac.group(1).lower()

    l3_findings: list[str] = []
    l3_status = "GREEN"
    if not l3_metrics["awdl0_up_running"] or not l3_metrics["awdl0_ll"]:
        l3_status = "RED"
        l3_findings.append("awdl0 not UP,RUNNING or missing fe80:: link-local address")
    if l3_metrics["wifip2pd_no_wifi"] > 0 or l3_metrics["wifip2pd_bind_fail"] > 0:
        l3_status = "RED"
        l3_findings.append(
            f"wifip2pd bind failure: no_wifi={l3_metrics['wifip2pd_no_wifi']}, "
            f"bind_fail={l3_metrics['wifip2pd_bind_fail']}"
        )
    if l3_status == "GREEN" and l3_metrics["ndp_peer_count"] == 0:
        l3_status = "YELLOW"
        l3_findings.append("awdl0 UP/RUNNING but 0 peers in ndp -an")

    l3 = LayerVerdict(
        layer="L3 wifip2pd & awdl0 Link",
        status=l3_status,
        summary=(
            f"up_running={l3_metrics['awdl0_up_running']} ll={l3_metrics['awdl0_ll'] or 'none'} "
            f"ndp_peers={l3_metrics['ndp_peer_count']} no_wifi={l3_metrics['wifip2pd_no_wifi']}"
        ),
        findings=l3_findings,
        metrics=l3_metrics,
        fanout_hint="Subagent B: audit Opd2515Ethernet.cpp publish race & wifip2pd bind" if l3_status in ("RED", "YELLOW") else "",
    )

    # Layer 4: Apple userspace discovery stack
    disc_mode = sec.get("DISCOVERABLE", "").strip()
    l4_metrics: dict[str, Any] = {
        "build_info": sec.get("BUILD_INFO", "").strip(),
        "discoverable_mode": disc_mode,
        "necp_local_net_prohibited": counts.get("necp_local_net_prohibited", 0),
        "sharingd_drop_legacy": counts.get("sharingd_drop_legacy", 0),
        "ids_reg_unsupported": counts.get("ids_reg_unsupported", 0),
        "ids_status_6001": counts.get("ids_status_6001", 0),
        "mdns_awdl_client_fail": counts.get("mdns_awdl_client_fail", 0),
        "rapport_pair_verify": counts.get("rapport_pair_verify", 0),
        "rapport_same_account": counts.get("rapport_same_account", 0),
    }
    l4_findings: list[str] = []
    l4_status = "GREEN"
    if disc_mode.lower() in ("off", "no one", "(unset)"):
        l4_status = "YELLOW"
        l4_findings.append(f"AirDrop DiscoverableMode={disc_mode!r}")
    if l4_metrics["necp_local_net_prohibited"] > 0:
        l4_status = "RED"
        l4_findings.append(
            f"NECP Local Network Privacy blocking rapportd ({l4_metrics['necp_local_net_prohibited']} hits — check on-screen Allow prompt)"
        )
    if l4_metrics["mdns_awdl_client_fail"] > 0:
        l4_status = "RED"
        l4_findings.append(f"mDNSResponder failed to add AWDL client x{l4_metrics['mdns_awdl_client_fail']}")
    if l4_metrics["ids_reg_unsupported"] > 0 or l4_metrics["ids_status_6001"] > 0:
        if l4_status != "RED":
            l4_status = "YELLOW"
        l4_findings.append(
            f"IDS ServerRegistrationUnsupported/6001 detected (reg={l4_metrics['ids_reg_unsupported']}, 6001={l4_metrics['ids_status_6001']}); "
            "SameAccountDevice requires Sharing.framework updateWithRPIdentity fixup"
        )
    if l4_metrics["sharingd_drop_legacy"] > 0:
        l4_findings.append(
            f"sharingd dropped legacy _airdrop._tcp ({l4_metrics['sharingd_drop_legacy']} hits — PIN-pair/Rapport path active)"
        )

    l4 = LayerVerdict(
        layer="L4 Apple Discovery Stack",
        status=l4_status,
        summary=(
            f"mode={disc_mode} necpBlock={l4_metrics['necp_local_net_prohibited']} "
            f"ids6001={l4_metrics['ids_status_6001']} dropLegacy={l4_metrics['sharingd_drop_legacy']} "
            f"pairVerify={l4_metrics['rapport_pair_verify']}"
        ),
        findings=l4_findings,
        metrics=l4_metrics,
        fanout_hint="Subagent C: audit sharingd / rapportd / Sharing.framework & NECP/IDS" if l4_status in ("RED", "YELLOW") else "",
    )
    return l3, l4, {"pad_awdl_mac": l3_metrics["awdl0_mac"], "pad_awdl_ll": l3_metrics["awdl0_ll"]}


def evaluate_host_layer(host_info: dict[str, Any], pad_mac: str | None) -> LayerVerdict:
    findings: list[str] = []
    status = "GREEN"
    peers = host_info.get("ndp_peers", [])
    pad_seen = bool(pad_mac and any(p["mac"] == pad_mac for p in peers))
    if not host_info.get("host_awdl_ll"):
        status = "YELLOW"
        findings.append("Host Mac awdl0 has no active fe80:: link-local (open AirDrop/Finder on Host)")
    if pad_mac and not pad_seen:
        status = "YELLOW"
        findings.append(f"Host Mac ndp -an does not list tablet MAC {pad_mac} ({len(peers)} awdl0 peers seen)")
    if 8770 not in host_info.get("listen_ports", []):
        findings.append("Host Mac TCP 8770 (AirDrop) not currently LISTEN")
    return LayerVerdict(
        layer="L5 Host Mac Visibility",
        status=status,
        summary=(
            f"host_ll={host_info.get('host_awdl_ll') or 'none'} "
            f"pad_in_host_ndp={pad_seen} host_ndp_peers={len(peers)} "
            f"listen={host_info.get('listen_ports', [])}"
        ),
        findings=findings,
        metrics={**host_info, "pad_seen_in_host_ndp": pad_seen},
    )


def run_active_probe(
    host_awdl_ll: str,
    sudo_file: str = "",
    ssh_host: str = "",
    ports: tuple[int, ...] = (8770, 56768),
) -> dict[str, Any]:
    """Single batched Pad->Host ping6 + TCP connect test over awdl0."""
    inner = (
        f"ping6 -c 5 -i 0.25 {host_awdl_ll}%awdl0 2>&1; "
        + "; ".join(
            f"echo ---TCP_{p}---; nc -6 -v -z -G 3 {host_awdl_ll}%awdl0 {p} 2>&1"
            for p in ports
        )
    )
    if sudo_file:
        remote = f'sudo -S -p "" bash -c {json.dumps(inner)}'
        stdin_bytes = Path(sudo_file).read_bytes()
    else:
        remote = inner
        stdin_bytes = None

    cmd = [sys.executable, str(ROOT / "scripts" / "pad_connect.py"), "ssh"]
    if ssh_host:
        cmd.extend(["--host", ssh_host])
    cmd.append(remote)
    rc, out, err = _run(cmd, timeout=25.0, stdin_bytes=stdin_bytes)
    text = out + ("\n" + err if err else "")

    m_loss = re.search(r"(\d+)\s+packets transmitted,\s+(\d+)\s+packets received", text)
    tx, rx = (int(m_loss.group(1)), int(m_loss.group(2))) if m_loss else (0, 0)
    m_rtt = re.search(r"min/avg/max/[^\n]*=\s*([0-9.]+)/([0-9.]+)/([0-9.]+)", text)
    avg_ms = float(m_rtt.group(2)) if m_rtt else None
    tcp_ok = {
        str(p): (f"port {p} (tcp) succeeded" in text or f"port {p} [tcp/*] succeeded" in text)
        for p in ports
    }
    return {
        "rc": rc,
        "ping_tx": tx,
        "ping_rx": rx,
        "ping_avg_ms": avg_ms,
        "tcp_ok": tcp_ok,
        "raw": text,
    }


def run_ab_matrix(
    host_awdl_ll: str,
    sudo_file: str = "",
    ssh_host: str = "",
    no_lease: bool = False,
) -> list[dict[str, Any]]:
    """Single-turn E3 A/B matrix across key Wi-Fi/AWDL knobs (always restores defaults)."""
    cases = [
        ("baseline", []),
        ("txmode=1 (offchan)", ["s6 wifi awdl txmode 1"]),
        ("ps=off + txmode=0", ["s6 wifi awdl txmode 0", "s6 wifi ps off"]),
    ]
    rows: list[dict[str, Any]] = []
    try:
        for name, scmds in cases:
            if scmds:
                cmd = [sys.executable, str(ROOT / "scripts" / "usb_console.py"), "--wait", "5"]
                if no_lease:
                    cmd.append("--no-lease")
                for sc in scmds:
                    cmd.extend(["--step", f"send:{sc}", "--step", "sleep:0.5"])
                cmd.extend(["--tail", "0.2"])
                _run(cmd, timeout=15.0)
                time.sleep(0.5)
            res = run_active_probe(host_awdl_ll, sudo_file=sudo_file, ssh_host=ssh_host)
            rows.append(
                {
                    "case": name,
                    "ping": f"{res['ping_rx']}/{res['ping_tx']}",
                    "avg_ms": res["ping_avg_ms"],
                    "tcp_ok": res["tcp_ok"],
                }
            )
    finally:
        # Always restore safe defaults
        restore = [
            sys.executable,
            str(ROOT / "scripts" / "usb_console.py"),
            "--wait",
            "5",
            "--step",
            "send:s6 wifi awdl txmode 0",
            "--step",
            "sleep:0.3",
            "--step",
            "send:s6 wifi ps on",
            "--step",
            "sleep:0.3",
            "--tail",
            "0.2",
        ]
        if no_lease:
            restore.append("--no-lease")
        _run(restore, timeout=12.0)
    return rows


def print_dashboard(verdicts: list[LayerVerdict], matrix_rows: list[dict[str, Any]] | None = None) -> None:
    badge = {"GREEN": "[PASS]", "YELLOW": "[WARN]", "RED": "[FAIL]", "SKIP": "[SKIP]"}
    print("=== OPD2515 5-Layer AirDrop Full-Stack Diagnostic ===")
    for v in verdicts:
        print(f"{badge.get(v.status, '[????]')} {v.layer}: {v.summary}")
        for f in v.findings:
            print(f"       - {f}")
    fanouts = [v.fanout_hint for v in verdicts if v.fanout_hint]
    if fanouts:
        print("\n--- Suggested Parallel Subagent Fan-Out ---")
        for h in dict.fromkeys(fanouts):
            print(f"  * {h}")
    if matrix_rows:
        print("\n--- Single-Turn E3 A/B Matrix (Pad -> Host awdl0) ---")
        print(f"{'Case':<22} {'Ping6':<8} {'Avg(ms)':<9} {'TCP'}")
        for r in matrix_rows:
            avg = f"{r['avg_ms']:.1f}" if r["avg_ms"] is not None else "-"
            tcp = " ".join(f"{k}:{'OK' if ok else 'FAIL'}" for k, ok in r["tcp_ok"].items())
            print(f"{r['case']:<22} {r['ping']:<8} {avg:<9} {tcp}")


def run_self_test() -> int:
    """Offline unit test covering Bugs #1-#5 parsers with zero hardware access."""
    sample_serial = """
[wifi] connected CMCC-mmhr-5G freq=5280 bw=160 he=1
[wifi] diag: h=0xffff smmu_err=0
[awdl] en=1 vdev1(cr=1 st=1 up=1) freq=5745(ch149,bw=80) mac=c2:ef:10:ba:d4:80 tsfCal=1
[awdl] elect: master=0 top=62:aa:7d:ee:47:a9(m=518 dist=1 off=0us) peers=2
[awdl] stats: rx_psf=5 rx_mif=37 tx_psf=115 tx_mif=74 tx_data=31 rx_data=4 comp=3990/579 rec=15
[bt] ble_madv: enSlots=1 hwOn=1 tx=10 ccOk=10 ccErr=0
[bt] err[00] op=0x2005 st=0x0c cnt=1317
[bt] err[01] op=0x200b st=0x0c cnt=1
"""
    sample_ssh = """===BUILD_INFO===
release=v0.3.2 sha=abc123
===DISCOVERABLE===
Everyone
===IFCONFIG_AWDL0===
awdl0: flags=8943<UP,BROADCAST,RUNNING,PROMISC,SIMPLEX,MULTICAST> mtu 1500
\tether c2:ef:10:ba:d4:80
\tinet6 fe80::c0ef:10ff:feba:d480%awdl0 prefixlen 64 scopeid 0xe
===NDP_AWDL0===
fe80::60aa:7dff:feee:47a9%awdl0 62:aa:7d:ee:47:a9 awdl0 permanent R
===LOG_COUNTS===
wifip2pd_no_wifi=0
wifip2pd_bind_fail=0
bt_le_scan_fail=1
bt_scan_settle_wedge=4
bt_found_while_stopped=12
necp_local_net_prohibited=3
sharingd_drop_legacy=2
ids_reg_unsupported=1
ids_status_6001=1
mdns_awdl_client_fail=0
rapport_pair_verify=1
rapport_same_account=2
===LOG_SAMPLES===
"""
    l1, l2, _ = parse_serial_layers(sample_serial)
    l3, l4, _ = parse_ssh_layers(sample_ssh, l2)
    l5 = evaluate_host_layer(
        {
            "host_awdl_ll": "fe80::d0a5:92ff:fee0:2858",
            "ndp_peers": [{"ip": "fe80::c0ef:10ff:feba:d480%awdl0", "mac": "c2:ef:10:ba:d4:80"}],
            "listen_ports": [8770, 56768],
        },
        "c2:ef:10:ba:d4:80",
    )
    assert l1.status == "RED" and l1.metrics["vdev1_rec"] == 15, f"L1 unexpected: {l1}"
    assert l2.status == "RED" and l2.metrics["bt_le_scan_fail"] == 1, f"L2 unexpected: {l2}"
    assert l3.status == "GREEN" and l3.metrics["awdl0_up_running"], f"L3 unexpected: {l3}"
    assert l4.status == "RED" and l4.metrics["ids_status_6001"] == 1, f"L4 unexpected: {l4}"
    assert l5.status == "GREEN" and l5.metrics["pad_seen_in_host_ndp"], f"L5 unexpected: {l5}"

    # Verify clean healthy case produces all GREEN
    clean_serial = """
[wifi] connected CMCC-mmhr-5G freq=5280 bw=80 he=1
[wifi] diag: h=0xffff smmu_err=0
[awdl] en=1 vdev1(cr=1 st=1 up=1) freq=5745(ch149,bw=80) mac=c2:ef:10:ba:d4:80 tsfCal=1
[awdl] elect: master=0 top=62:aa:7d:ee:47:a9(m=518 dist=1 off=0us) peers=2
[awdl] stats: rx_psf=10 rx_mif=40 tx_psf=50 tx_mif=40 tx_data=20 rx_data=20 comp=500/2 rec=0
[bt] ble_madv: enSlots=1 hwOn=1 tx=10 ccOk=10 ccErr=0
"""
    clean_ssh = sample_ssh.replace("bt_le_scan_fail=1", "bt_le_scan_fail=0").replace(
        "bt_scan_settle_wedge=4", "bt_scan_settle_wedge=0"
    ).replace("necp_local_net_prohibited=3", "necp_local_net_prohibited=0").replace(
        "ids_reg_unsupported=1", "ids_reg_unsupported=0"
    ).replace("ids_status_6001=1", "ids_status_6001=0")
    cl1, cl2, _ = parse_serial_layers(clean_serial)
    cl3, cl4, _ = parse_ssh_layers(clean_ssh, cl2)
    assert all(v.status == "GREEN" for v in (cl1, cl2, cl3, cl4)), f"Clean case failed: {(cl1, cl2, cl3, cl4)}"

    print_dashboard([l1, l2, l3, l4, l5])
    print("\nSELF-TEST PASS (Bugs #1-#5 detection + clean healthy baseline verified)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 5-layer AirDrop/AWDL/BLE full-stack diagnostic")
    ap.add_argument("--window", default="5m", help="macOS unified log lookback window (default: 5m)")
    ap.add_argument("--host", default="", help="Optional explicit SSH user@host (default: auto USB-C ECM)")
    ap.add_argument("--skip-serial", action="store_true", help="Skip USB-C serial collection")
    ap.add_argument("--skip-ssh", action="store_true", help="Skip tablet SSH collection")
    ap.add_argument("--ping-host", action="store_true", help="Run active Pad->Host awdl0 ping6 + TCP 8770/56768")
    ap.add_argument("--matrix", action="store_true", help="Run single-turn E3 A/B matrix over awdl0 knobs")
    ap.add_argument("--sudo-file", default="", help="Path to sudo password file (for root ping6/nc bypassing NECP)")
    ap.add_argument("--no-lease", action="store_true", help="Pass --no-lease to usb_console.py")
    ap.add_argument("--out-dir", default="", help="Save raw serial/ssh outputs and summary JSON to this directory")
    ap.add_argument("--json", dest="json_out", default="", help="Write structured verdict JSON to this path")
    ap.add_argument("--self-test", action="store_true", help="Run offline parser self-test (no hardware needed)")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    serial_text = ""
    if args.skip_serial:
        l1 = LayerVerdict("L1 Kernel Wi-Fi/AWDL/SMMU", "SKIP", "skipped (--skip-serial)")
        l2 = LayerVerdict("L2 BT/BLE Continuity", "SKIP", "skipped serial")
        serial_meta: dict[str, Any] = {}
    else:
        ok, serial_text = collect_serial_snapshot(no_lease=args.no_lease)
        l1, l2, serial_meta = parse_serial_layers(serial_text if ok else "")
        if not ok:
            l1.findings.append("USB-C serial unavailable or timed out")

    ssh_text = ""
    if args.skip_ssh:
        l3 = LayerVerdict("L3 wifip2pd & awdl0 Link", "SKIP", "skipped (--skip-ssh)")
        l4 = LayerVerdict("L4 Apple Discovery Stack", "SKIP", "skipped (--skip-ssh)")
        ssh_meta: dict[str, Any] = {}
    else:
        ok, ssh_text = collect_tablet_ssh_snapshot(window=args.window, ssh_host=args.host)
        if ok:
            l3, l4, ssh_meta = parse_ssh_layers(ssh_text, l2)
        else:
            l3 = LayerVerdict("L3 wifip2pd & awdl0 Link", "RED", "tablet SSH unreachable", [ssh_text.strip()[:200]])
            l4 = LayerVerdict("L4 Apple Discovery Stack", "SKIP", "tablet SSH unreachable")
            ssh_meta = {}

    host_info = collect_host_snapshot()
    pad_mac = ssh_meta.get("pad_awdl_mac") or serial_meta.get("awdl_mac")
    l5 = evaluate_host_layer(host_info, pad_mac)
    verdicts = [l1, l2, l3, l4, l5]

    matrix_rows: list[dict[str, Any]] | None = None
    if args.matrix and host_info.get("host_awdl_ll"):
        matrix_rows = run_ab_matrix(
            host_info["host_awdl_ll"],
            sudo_file=args.sudo_file,
            ssh_host=args.host,
            no_lease=args.no_lease,
        )
    elif args.ping_host and host_info.get("host_awdl_ll"):
        probe = run_active_probe(host_info["host_awdl_ll"], sudo_file=args.sudo_file, ssh_host=args.host)
        matrix_rows = [
            {
                "case": "active_probe",
                "ping": f"{probe['ping_rx']}/{probe['ping_tx']}",
                "avg_ms": probe["ping_avg_ms"],
                "tcp_ok": probe["tcp_ok"],
            }
        ]

    print_dashboard(verdicts, matrix_rows)

    payload = {
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S"),
        "verdicts": [asdict(v) for v in verdicts],
        "matrix": matrix_rows,
    }
    if args.out_dir:
        out_dir = Path(args.out_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        if serial_text:
            (out_dir / "diag_serial.log").write_text(serial_text, encoding="utf-8")
        if ssh_text:
            (out_dir / "diag_ssh.log").write_text(ssh_text, encoding="utf-8")
        (out_dir / "diag_summary.json").write_text(json.dumps(payload, indent=2), encoding="utf-8")
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(payload, indent=2), encoding="utf-8")

    return 2 if any(v.status == "RED" for v in verdicts) else 0


if __name__ == "__main__":
    raise SystemExit(main())
