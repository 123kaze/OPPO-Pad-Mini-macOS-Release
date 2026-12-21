#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-platform, zero-dependency, read-only diagnostic log collector for
OPPO Pad Mini (OPD2515) macOS 27.3.

Automatically detects how the tablet is currently connected and collects a
sanitized `opd2515-diag-<timestamp>.zip` + `SUMMARY.md`:
  1. SSH (explicit `--ssh user@host` or USB-C CDC-ECM `en1` IPv6 link-local)
  2. USB-C CDC-ACM serial (macOS `/dev/cu.usbmodem*`, Linux `/dev/ttyACM*`,
     Windows `COMx` via Win32 ctypes) — works even after a kernel panic!
  3. GBL / ABL Fastboot (strictly read-only `getvar`)
  4. Android ADB (strictly read-only `getprop` / partition / firmware check)

Never flashes, erases, modifies partitions, or uploads any data.
"""
from __future__ import annotations

import argparse
import base64
import datetime as _dt
import errno
import glob
import hashlib
import ipaddress
import json
import os
import platform
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile
from pathlib import Path
from typing import Callable, Iterable

REPO_DIR = Path(__file__).resolve().parents[1]

VALID_TOPICS = (
    "auto",
    "gpu",
    "wifi",
    "bluetooth",
    "usb",
    "audio",
    "touch",
    "power",
    "boot",
    "build",
    "crash",
    "other",
)


def _redact_ipv6(match: re.Match[str]) -> str:
    token = match.group(0)
    address = token.rstrip(".")
    try:
        parsed = ipaddress.IPv6Address(address)
    except ValueError:
        return token
    replacement = "<IPV6>"
    if parsed.is_link_local:
        zone = f"%{parsed.scope_id}" if parsed.scope_id else ""
        replacement = f"<LINK_LOCAL_V6{zone}>"
    return replacement + token[len(address):]


_SANITIZE_RULES: list[tuple[re.Pattern[str], str | Callable[[re.Match[str]], str]]] = [
    (re.compile(r"-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----[\s\S]*?-----END [A-Z0-9 ]*PRIVATE KEY-----"), "<REDACTED_PRIVATE_KEY>"),
    (re.compile(r"\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}\b"), "<REDACTED_GH_TOKEN>"),
    (re.compile(r"\bgithub_pat_[A-Za-z0-9_]{20,}\b"), "<REDACTED_GH_TOKEN>"),
    (re.compile(r"(?i)\b(Bearer\s+)[A-Za-z0-9._\-+/=]{16,}"), r"\1<REDACTED>"),
    (re.compile(r"\bsk-(?:proj-|live-|test-)?[A-Za-z0-9_\-]{20,}\b"), "<REDACTED_API_KEY>"),
    (re.compile(r'(?i)\b(psk|passphrase|password|passwd|secret|token|apikey|api_key)\s*([=:])\s*("[^"]*"|\'[^\']*\'|\S+)'), r"\1\2<REDACTED>"),
    (re.compile(r'(?i)\b(ssid|bssid)\s*([=:])\s*("[^"]*"|\'[^\']*\'|\S+)'), r"\1\2<REDACTED>"),
    (re.compile(r"(#\d+:[A-Z]+/\d+@\d+\([^)]*\))'[^']*'"), r"\1'<SSID>'"),
    (re.compile(r"(\bJOIN:?\s+)'[^']*'"), r"\1'<SSID>'"),
    (re.compile(r"(\bLink UP \()([^,\)]+)(,\s*\d+\s*MHz)"), r"\1<SSID>\3"),
    (re.compile(r'(?i)\b(serialno|serial-number|ro\.serialno|ro\.boot\.serialno|uniquechipid|unique-chip-id|ecid|mlbsn|mlb-serial-number)\s*([=:])\s*("[^"]*"|\'[^\']*\'|\S+)'), r"\1\2<REDACTED>"),
    (re.compile(r"[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}"), "<EMAIL>"),
    (re.compile(r"(?i)(\b[A-Z]:[\\/]Users[\\/])[^\\/\r\n<>\"']+(?=[\\/\r\n]|$)"), r"\1<user>"),
    (re.compile(r"/Users/(?!Shared(?:/|$))[A-Za-z0-9._\-]+"), "/Users/<user>"),
    (re.compile(r"/home/[A-Za-z0-9._\-]+"), "/home/<user>"),
    (re.compile(r"(?<![0-9A-Fa-f:])(?:[0-9A-Fa-f]{2}[:\-]){5}[0-9A-Fa-f]{2}(?![0-9A-Fa-f:])"), "<MAC>"),
    # Parse complete IPv6 candidates, including compressed/IPv4-mapped forms.
    # Validation avoids treating timestamps and other colon-delimited text as IPs.
    (re.compile(r"(?<![\w:])(?=[0-9A-Fa-f:.]*:)[0-9A-Fa-f:][0-9A-Fa-f:.]*(?:%[A-Za-z0-9._-]+)?(?![\w:])"), _redact_ipv6),
    (re.compile(r"\b(?:10\.\d{1,3}\.\d{1,3}\.\d{1,3}|192\.168\.\d{1,3}\.\d{1,3}|172\.(?:1[6-9]|2\d|3[01])\.\d{1,3}\.\d{1,3})\b"), "<LAN_IP>"),
    (re.compile(r"\b(?!127\.0\.0\.1\b)(?!0\.0\.0\.0\b)(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)(?:\.(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)){3}\b"), "<IP>"),
]


def sanitize_text(text: str) -> str:
    if not text:
        return text
    out = text
    for pat, repl in _SANITIZE_RULES:
        out = pat.sub(repl, out)
    return out


def _run_cmd_posix_spawn(cmd: list[str], timeout: float) -> tuple[int, str, str]:
    """Fallback executor using os.posix_spawn when Python 3.9 fork_exec hits EBADF on macOS 27.3."""
    if not cmd:
        return 127, "", "empty command"
    exe = cmd[0] if os.path.sep in cmd[0] else (shutil.which(cmd[0]) or "")
    if not exe or not os.path.isfile(exe):
        return 127, "", f"command not found: {cmd[0]}"
    with tempfile.TemporaryFile() as out_f, tempfile.TemporaryFile() as err_f:
        actions = [
            (os.POSIX_SPAWN_DUP2, out_f.fileno(), 1),
            (os.POSIX_SPAWN_DUP2, err_f.fileno(), 2),
        ]
        try:
            pid = os.posix_spawn(exe, cmd, os.environ, file_actions=actions)
        except FileNotFoundError:
            return 127, "", f"command not found: {cmd[0]}"
        except OSError as e:
            return 1, "", str(e)
        deadline = time.monotonic() + max(0.1, timeout)
        timed_out = False
        rc = 1
        while True:
            wpid, st = os.waitpid(pid, os.WNOHANG)
            if wpid == pid:
                rc = os.waitstatus_to_exitcode(st) if hasattr(os, "waitstatus_to_exitcode") else ((st >> 8) & 0xFF)
                break
            if time.monotonic() >= deadline:
                timed_out = True
                try:
                    os.kill(pid, 15)  # SIGTERM
                except OSError:
                    pass
                time.sleep(0.15)
                wpid, _ = os.waitpid(pid, os.WNOHANG)
                if wpid == 0:
                    try:
                        os.kill(pid, 9)  # SIGKILL
                    except OSError:
                        pass
                    try:
                        os.waitpid(pid, 0)
                    except OSError:
                        pass
                break
            time.sleep(0.02)
        out_f.seek(0)
        err_f.seek(0)
        out_s = out_f.read().decode("utf-8", "replace")
        err_s = err_f.read().decode("utf-8", "replace")
        if timed_out:
            return 124, out_s, err_s + f"\n[timeout after {timeout:.1f}s]"
        return rc, out_s, err_s


def run_cmd(cmd: list[str], timeout: float = 8.0) -> tuple[int, str, str]:
    try:
        p = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            errors="replace",
            timeout=timeout,
        )
        return p.returncode, p.stdout, p.stderr
    except FileNotFoundError:
        return 127, "", f"command not found: {cmd[0]}"
    except subprocess.TimeoutExpired as e:
        out = e.stdout.decode("utf-8", "replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        err = e.stderr.decode("utf-8", "replace") if isinstance(e.stderr, bytes) else (e.stderr or "")
        return 124, out, err + f"\n[timeout after {timeout:.1f}s]"
    except OSError as e:
        if e.errno == errno.EBADF and hasattr(os, "posix_spawn"):
            return _run_cmd_posix_spawn(cmd, timeout)
        return 1, "", str(e)


def discover_ecm_ssh_targets(user: str = "macos") -> list[str]:
    """Auto-discover OPD2515 USB-C CDC-ECM link-local IPv6 SSH targets.

    The OPD2515 USB-C ECM gadget uses deterministic locally-administered MACs
    (host side `02:4f:50:44:25:16`, tablet side `02:4f:50:44:25:17`).
    """
    sysname = platform.system()
    targets: list[str] = []
    if sysname == "Darwin":
        # macOS redacts `ifconfig` MAC addresses to 02:00:00:00:00:00 for unsigned Python processes,
        # so use `networksetup -listallhardwareports` to reliably locate the OPD2515 USB-C ECM device.
        ecm_ifaces: list[str] = []
        rc_ns, ns_out, _ = run_cmd(["/usr/sbin/networksetup", "-listallhardwareports"], timeout=3.0)
        if rc_ns == 0:
            cur_port = ""
            cur_dev = ""
            for line in ns_out.splitlines() + [""]:
                s = line.strip()
                if not s:
                    if cur_dev and ("opd2515" in cur_port.lower()):
                        if cur_dev not in ecm_ifaces:
                            ecm_ifaces.append(cur_dev)
                    cur_port = ""
                    cur_dev = ""
                elif s.startswith("Hardware Port:"):
                    cur_port = s.split(":", 1)[1].strip()
                elif s.startswith("Device:"):
                    cur_dev = s.split(":", 1)[1].strip()
                elif s.startswith("Ethernet Address:"):
                    mac = s.split(":", 1)[1].strip().lower()
                    if mac == "02:4f:50:44:25:16" and cur_dev and cur_dev not in ecm_ifaces:
                        ecm_ifaces.append(cur_dev)

        # Also gather host link-local addresses on those interfaces so we exclude our own loopback reply.
        rc_if, if_out, _ = run_cmd(["/sbin/ifconfig"], timeout=3.0)
        host_ll_addrs: set[str] = set()
        if rc_if == 0:
            cur_iface = ""
            for line in if_out.splitlines():
                if line and not line[0].isspace() and ":" in line:
                    cur_iface = line.split(":", 1)[0].strip()
                elif cur_iface:
                    low = line.lower()
                    if "ether 02:4f:50:44:25:16" in low and cur_iface not in ecm_ifaces:
                        ecm_ifaces.append(cur_iface)
                    elif cur_iface in ecm_ifaces and "inet6 fe80::" in low:
                        tok = line.split()[1].strip()
                        host_ll_addrs.add(tok.lower())

        ping_peers: list[str] = []
        for iface in ecm_ifaces:
            # -c 2 ensures we don't exit on the host's own 0.1ms loopback reply before the tablet replies (~10ms).
            _, p_out, _ = run_cmd(["/sbin/ping6", "-c", "2", "-i", "0.2", f"ff02::1%{iface}"], timeout=3.0)
            for m in re.finditer(r"from\s+(fe80::[0-9a-fA-F:]+%[^\s,]+)", p_out):
                addr = m.group(1).strip()
                if addr.lower() not in host_ll_addrs and addr not in ping_peers:
                    ping_peers.append(addr)

        ndp_bin = shutil.which("ndp") or "/usr/sbin/ndp"
        rc, out, _ = run_cmd([ndp_bin, "-an"], timeout=3.0)
        if rc == 0:
            for line in out.splitlines():
                low = line.lower()
                if "2:4f:50:44:25:17" in low or "02:4f:50:44:25:17" in low:
                    addr = line.split()[0].strip()
                    if addr.lower().startswith("fe80::") and "%" in addr:
                        cand = f"{user}@{addr}"
                        if cand not in targets:
                            targets.append(cand)
        for addr in ping_peers:
            cand = f"{user}@{addr}"
            if cand not in targets:
                targets.append(cand)
    elif sysname == "Linux":
        rc, out, _ = run_cmd(["ip", "-6", "neigh", "show"], timeout=3.0)
        if rc == 0:
            for line in out.splitlines():
                low = line.lower()
                if "02:4f:50:44:25:17" in low and " dev " in low:
                    parts = line.split()
                    addr = parts[0]
                    try:
                        dev = parts[parts.index("dev") + 1]
                    except (ValueError, IndexError):
                        continue
                    if addr.lower().startswith("fe80::"):
                        cand = f"{user}@{addr}%{dev}"
                        if cand not in targets:
                            targets.append(cand)
    return targets


def is_running_on_opd2515() -> bool:
    """Return True if this script is running directly on an OPD2515 macOS tablet."""
    if platform.system() != "Darwin":
        return False
    rc, out, _ = run_cmd(["sysctl", "-n", "kern.opd2515.build_info"], timeout=2.0)
    return rc == 0 and bool(out.strip())


def compute_klog_delta(
    before_text: str,
    after_text: str,
    before_head: int | None = None,
    after_head: int | None = None,
) -> str:
    """Compute newly appended klog bytes/lines between T0 and T1.

    Uses `klog_head` byte delta when available and trustworthy, falling back to
    longest suffix/prefix overlap on the captured ring buffer text.
    """
    if not after_text:
        return ""
    if not before_text:
        return after_text
    if before_head is not None and after_head is not None and after_head >= before_head:
        delta_bytes = after_head - before_head
        if delta_bytes == 0:
            return ""
        raw_after = after_text.encode("utf-8", "replace")
        if delta_bytes < len(raw_after):
            return raw_after[-delta_bytes:].decode("utf-8", "replace")
        return after_text

    if after_text.startswith(before_text):
        return after_text[len(before_text):]

    b_lines = before_text.splitlines(keepends=True)
    a_lines = after_text.splitlines(keepends=True)
    # Match the trailing anchor window of T0 inside T1 to handle ring wraparound.
    anchor_len = min(8, len(b_lines))
    while anchor_len > 0:
        anchor = b_lines[-anchor_len:]
        for idx in range(len(a_lines) - anchor_len, -1, -1):
            if a_lines[idx : idx + anchor_len] == anchor:
                return "".join(a_lines[idx + anchor_len :])
        anchor_len -= 1
    return after_text


def _topic_shell_script(topic: str) -> str:
    """Return a read-only shell snippet collecting extra subsystem context."""
    if topic == "gpu":
        return (
            "echo '=== SPDisplaysDataType ==='; system_profiler SPDisplaysDataType 2>&1; "
            "echo '=== gpu_metal_errors_agg ==='; "
            "/usr/bin/log show --last 15m --style compact --no-debug "
            "--predicate 'eventMessage CONTAINS \"native-metal:\" OR eventMessage CONTAINS \"NativeAdrenoMetal\"' 2>/dev/null "
            "| tail -n 200"
        )
    if topic == "wifi":
        return (
            "echo '=== ifconfig en0 awdl0 ==='; ifconfig en0 awdl0 2>&1; "
            "echo '=== wifi_diag ==='; sysctl -n kern.opd2515.wifi_diag 2>&1"
        )
    if topic == "bluetooth":
        return (
            "echo '=== SPBluetoothDataType ==='; system_profiler SPBluetoothDataType 2>&1; "
            "echo '=== qbt ==='; sysctl -a 2>/dev/null | grep -E '^kern\\.qbt' || true"
        )
    if topic == "usb":
        return (
            "echo '=== usb_status ==='; sysctl -n kern.opd2515.usb_status 2>&1; "
            "echo '=== SPDisplaysDataType ==='; system_profiler SPDisplaysDataType 2>&1; "
            "echo '=== SPUSBDataType ==='; system_profiler SPUSBDataType 2>&1"
        )
    if topic == "audio":
        return "echo '=== SPAudioDataType ==='; system_profiler SPAudioDataType 2>&1"
    if topic == "touch":
        return (
            "echo '=== penchg_status ==='; sysctl -n kern.opd2515_penchg_status 2>&1; "
            "echo '=== touch_sysctl ==='; sysctl -a 2>/dev/null | grep -iE 'opd2515.*(touch|pen|kbd|orient)' || true"
        )
    if topic == "power":
        return (
            "echo '=== pmset ==='; pmset -g batt; pmset -g assertions 2>&1 | head -n 60; "
            "echo '=== fastchg_log ==='; sysctl -n kern.opd2515_fastchg_log 2>&1"
        )
    return ""


def _parse_int_or_none(text: str) -> int | None:
    m = re.search(r"-?\d+", text or "")
    return int(m.group(0)) if m else None


def _run_remote_or_local(cmd_str: str, base_cmd: list[str] | None, timeout: float = 12.0) -> tuple[int, str, str]:
    if base_cmd is None:
        return run_cmd(["/bin/sh", "-c", cmd_str], timeout=timeout)
    return run_cmd(base_cmd + [cmd_str], timeout=timeout)


def _capture_repro_state(base_cmd: list[str] | None) -> dict[str, object]:
    """Capture a lightweight T0/T1 marker snapshot on the tablet (SSH or local)."""
    script = (
        "echo '@@ISO='$(date '+%Y-%m-%d %H:%M:%S'); "
        "echo '@@EPOCH='$(date +%s); "
        "echo '@@KLOG_HEAD='$(sysctl -n kern.opd2515.klog_head 2>/dev/null || echo ''); "
        "echo '@@SMMU='$(sysctl -n kern.opd2515.smmu_err 2>/dev/null || echo ''); "
        "echo '@@WIFI_BEGIN@@'; sysctl -n kern.opd2515.wifi_diag 2>/dev/null | head -n 20; echo '@@WIFI_END@@'; "
        "echo '@@USB_BEGIN@@'; sysctl -n kern.opd2515.usb_status 2>/dev/null | head -n 20; echo '@@USB_END@@'; "
        "echo '@@REPORTS_BEGIN@@'; "
        "ls -1 /Library/Logs/DiagnosticReports /Library/Logs/DiagnosticReports/Retired "
        "~/Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports/Retired 2>/dev/null | sort -u; "
        "echo '@@REPORTS_END@@'"
    )
    _, out, _ = _run_remote_or_local(script, base_cmd, timeout=10.0)
    _, klog_text, _ = _run_remote_or_local("sysctl -n kern.opd2515.klog 2>/dev/null", base_cmd, timeout=10.0)

    def _grab(prefix: str) -> str:
        for ln in out.splitlines():
            if ln.startswith(prefix):
                return ln[len(prefix):].strip()
        return ""

    def _section(tag: str) -> str:
        m = re.search(rf"@@{tag}_BEGIN@@\n(.*?)@@{tag}_END@@", out, re.S)
        return m.group(1).strip() if m else ""

    reports = {
        ln.strip()
        for ln in _section("REPORTS").splitlines()
        if ln.strip() and not ln.endswith(":")
    }
    return {
        "iso": _grab("@@ISO="),
        "epoch": _parse_int_or_none(_grab("@@EPOCH=")) or int(time.time()),
        "klog_head": _parse_int_or_none(_grab("@@KLOG_HEAD=")),
        "smmu_err": _parse_int_or_none(_grab("@@SMMU=")),
        "wifi_diag": _section("WIFI"),
        "usb_status": _section("USB"),
        "reports": reports,
        "klog": klog_text,
    }


def _collect_repro_window(
    stage: Path,
    base_cmd: list[str] | None,
    sanitizer: Callable[[str], str],
    repro_wait: float,
    repro_cmd: str,
) -> dict[str, str]:
    """Run Before (T0) -> Action -> After (T1) differential capture on tablet."""
    info: dict[str, str] = {"repro_mode": "ssh" if base_cmd is not None else "local"}
    print("[repro] Capturing T0 baseline on tablet...")
    t0 = _capture_repro_state(base_cmd)
    info["repro_t0"] = str(t0["iso"] or "")

    if repro_cmd:
        print(f"[repro] Running trigger command between T0 and T1...")
        rc, out, err = _run_remote_or_local(repro_cmd, base_cmd, timeout=max(15.0, repro_wait + 10.0))
        info["repro_cmd_rc"] = str(rc)
        if out or err:
            (stage / "repro-trigger-output.txt").write_text(
                sanitizer(f"rc={rc}\n--- stdout ---\n{out}\n--- stderr ---\n{err}\n"),
                encoding="utf-8",
            )
        if repro_wait > 0:
            time.sleep(repro_wait)
    elif repro_wait > 0:
        print(f"[repro] T0 marked. Reproduce the issue on the tablet now (waiting {repro_wait:.1f}s)...")
        time.sleep(repro_wait)
    else:
        print("[repro] T0 marked! Please reproduce the issue on the tablet now, then press Enter...")
        try:
            input()
        except EOFError:
            time.sleep(3.0)

    print("[repro] Capturing T1 delta on tablet...")
    t1 = _capture_repro_state(base_cmd)
    info["repro_t1"] = str(t1["iso"] or "")
    dur = max(0, int(t1["epoch"]) - int(t0["epoch"]))  # type: ignore[arg-type]
    info["repro_duration_sec"] = str(dur)

    delta_klog = compute_klog_delta(
        str(t0["klog"]),
        str(t1["klog"]),
        t0["klog_head"],  # type: ignore[arg-type]
        t1["klog_head"],  # type: ignore[arg-type]
    )
    (stage / "klog-delta.log").write_text(sanitizer(delta_klog), encoding="utf-8")
    info["repro_klog_delta_bytes"] = str(len(delta_klog))

    t0_reports: set[str] = t0["reports"]  # type: ignore[assignment]
    t1_reports: set[str] = t1["reports"]  # type: ignore[assignment]
    new_reports = sorted(t1_reports - t0_reports)
    info["repro_new_reports_count"] = str(len(new_reports))
    if new_reports:
        info["repro_new_reports"] = ", ".join(new_reports[:10])

    # Extract focused unified & GPU/Metal logs strictly for the [T0, T1] window.
    t0_iso = str(t0["iso"] or "")
    t1_iso = str(t1["iso"] or "")
    if t0_iso and t1_iso:
        pred_sq = UNIFIED_LOG_PREDICATE.replace("'", "'\\''")
        _, uout, _ = _run_remote_or_local(
            f"/usr/bin/log show --start '{t0_iso}' --end '{t1_iso}' --style compact --no-debug --no-info "
            f"--predicate '{pred_sq}' 2>/dev/null | tail -c 262144",
            base_cmd,
            timeout=12.0,
        )
        if uout:
            (stage / "unified-log-repro.txt").write_text(sanitizer(uout), encoding="utf-8")
            info["repro_unified_log_bytes"] = str(len(uout))

        gpu_sq = GPU_METAL_LOG_PREDICATE.replace("'", "'\\''")
        _, gout, _ = _run_remote_or_local(
            f"/usr/bin/log show --start '{t0_iso}' --end '{t1_iso}' --style compact --no-debug "
            f"--predicate '{gpu_sq}' 2>/dev/null | tail -c 131072",
            base_cmd,
            timeout=10.0,
        )
        if gout:
            (stage / "gpu-metal-log-repro.txt").write_text(sanitizer(gout), encoding="utf-8")
            info["repro_gpu_log_bytes"] = str(len(gout))

    diff_lines = [
        f"=== Repro Capture Window (T0 -> T1) ===",
        f"T0: {t0_iso or 'unknown'} (klog_head={t0['klog_head']}, smmu_err={t0['smmu_err']})",
        f"T1: {t1_iso or 'unknown'} (klog_head={t1['klog_head']}, smmu_err={t1['smmu_err']})",
        f"Duration: {dur}s",
        f"klog_delta_bytes: {len(delta_klog)}",
        f"New DiagnosticReports ({len(new_reports)}): " + (", ".join(new_reports) if new_reports else "(none)"),
    ]
    if t0["wifi_diag"] != t1["wifi_diag"]:
        diff_lines += ["", "--- wifi_diag changed ---", "[T0]", str(t0["wifi_diag"]), "[T1]", str(t1["wifi_diag"])]
    if t0["usb_status"] != t1["usb_status"]:
        diff_lines += ["", "--- usb_status changed ---", "[T0]", str(t0["usb_status"]), "[T1]", str(t1["usb_status"])]
    (stage / "repro-diff.txt").write_text(sanitizer("\n".join(diff_lines) + "\n"), encoding="utf-8")
    return info


def collect_local(stage: Path, topic: str = "auto") -> dict[str, str]:
    """Collect full macOS diagnostics directly on the OPD2515 tablet (no SSH)."""
    info: dict[str, str] = {"local_host": "opd2515-local"}
    remote_script = (
        "export PATH=\"$PATH:/usr/local/bin:$HOME/bin\"; "
        "echo '=== build_info ==='; sysctl -n kern.opd2515.build_info 2>&1; "
        "echo '=== kern.version ==='; sysctl -n kern.version 2>&1; "
        "echo '=== kern.bootargs ==='; sysctl -n kern.bootargs 2>&1; "
        "echo '=== opd-hw-check --doctor ==='; "
        "(command -v opd-hw-check >/dev/null 2>&1 && opd-hw-check --doctor --no-color || echo '(opd-hw-check not installed)') 2>&1; "
        "echo '=== wifi_diag ==='; sysctl -n kern.opd2515.wifi_diag 2>&1; "
        "echo '=== usb_status ==='; sysctl -n kern.opd2515.usb_status 2>&1; "
        "echo '=== fastchg_log ==='; sysctl -n kern.opd2515_fastchg_log 2>&1; "
        "echo '=== penchg_status ==='; sysctl -n kern.opd2515_penchg_status 2>&1; "
        "echo '=== qbt ==='; sysctl -n kern.qbt_boot kern.qbt_power_on kern.qbt_firmware 2>&1; "
        "echo '=== firmware ==='; ls -lan ~/Library/Firmware 2>&1; shasum -a 256 ~/Library/Firmware/* 2>&1; "
        "echo '=== ips ==='; ls -ltn /Library/Logs/DiagnosticReports /Library/Logs/DiagnosticReports/Retired ~/Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports/Retired 2>/dev/null | head -n 30"
    )
    rc, out, err = run_cmd(["/bin/sh", "-c", remote_script], timeout=15.0)
    info["local_rc"] = str(rc)
    (stage / "local-diag.txt").write_text(sanitize_text(out + "\n" + err), encoding="utf-8")

    _, kout, _ = run_cmd(["sysctl", "-n", "kern.opd2515.klog"], timeout=10.0)
    if kout:
        (stage / "klog-current.log").write_text(sanitize_text(kout), encoding="utf-8")
        info["klog_bytes"] = str(len(kout))

    prev_klog = Path.home() / "Library/Logs/OPD2515/klog-prev-1.log"
    if prev_klog.is_file():
        data = prev_klog.read_bytes()[-524288:].decode("utf-8", "replace")
        (stage / "klog-prev-1.log").write_text(sanitize_text(data), encoding="utf-8")
        info["prev_klog_bytes"] = str(len(data))

    _, cout, _ = run_cmd(
        ["/bin/sh", "-c", "tail -c 204800 /tmp/opd-touch-ui.log /var/log/opd-unlockd.err /tmp/opd-pen-bridge.log 2>/dev/null"],
        timeout=8.0,
    )
    if cout:
        (stage / "companion-logs.txt").write_text(sanitize_text(cout), encoding="utf-8")

    _, pout, _ = run_cmd(
        [
            "/bin/sh",
            "-c",
            "echo '=== ps (comm only, top CPU) ==='; ps -axo pid,ppid,state,%cpu,%mem,rss,etime,comm | head -n 1; "
            "ps -axo pid,ppid,state,%cpu,%mem,rss,etime,comm | tail -n +2 | sort -k4 -rn | head -n 40; "
            "echo '=== blocked (U/Z/T) ==='; ps -axo pid,ppid,state,%cpu,%mem,rss,etime,comm | awk 'NR>1 && $3 ~ /[UZT]/'; "
            "echo '=== vm_stat ==='; vm_stat",
        ],
        timeout=8.0,
    )
    if pout:
        (stage / "process-snapshot.txt").write_text(sanitize_text(pout), encoding="utf-8")

    pred_sq = UNIFIED_LOG_PREDICATE.replace("'", "'\\''")
    _, uout, _ = run_cmd(
        ["/bin/sh", "-c", f"/usr/bin/log show --last 5m --style compact --no-debug --no-info --predicate '{pred_sq}' 2>/dev/null | tail -c 524288"],
        timeout=12.0,
    )
    if uout:
        (stage / "unified-log-5m.txt").write_text(sanitize_text(uout), encoding="utf-8")
        info["unified_log_bytes"] = str(len(uout))

    gpu_sq = GPU_METAL_LOG_PREDICATE.replace("'", "'\\''")
    _, gout, _ = run_cmd(
        ["/bin/sh", "-c", f"/usr/bin/log show --last 15m --style compact --no-debug --predicate '{gpu_sq}' 2>/dev/null | tail -c 262144"],
        timeout=10.0,
    )
    if gout:
        (stage / "gpu-metal-log.txt").write_text(sanitize_text(gout), encoding="utf-8")
        info["gpu_metal_log_bytes"] = str(len(gout))

    _, rout, _ = run_cmd([sys.executable, "-c", _REMOTE_REPORTS_SCRIPT], timeout=15.0)
    if rout:
        try:
            payload = json.loads(rout)
            summary_txt = payload.get("summary", "")
            if summary_txt:
                (stage / "reports-summary.txt").write_text(sanitize_text(summary_txt), encoding="utf-8")
            raw_crashes = payload.get("raw_crashes") or {}
            if raw_crashes:
                crashes_dir = stage / "crashes"
                crashes_dir.mkdir(exist_ok=True)
                for fname, body in raw_crashes.items():
                    safe_name = os.path.basename(fname)
                    if safe_name:
                        (crashes_dir / safe_name).write_text(sanitize_text(body), encoding="utf-8")
                info["raw_crashes_count"] = str(len(raw_crashes))
        except Exception:
            (stage / "reports-summary.txt").write_text(sanitize_text(rout), encoding="utf-8")

    t_script = _topic_shell_script(topic)
    if t_script:
        _, tout, terr = run_cmd(["/bin/sh", "-c", t_script], timeout=12.0)
        if tout or terr:
            (stage / "topic-diag.txt").write_text(sanitize_text(tout + "\n" + terr), encoding="utf-8")
            info["topic_diag"] = topic
    return info


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(131072)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def collect_build_env(stage: Path, build_log: str = "", repo_dir: Path | None = None) -> dict[str, str]:
    """Collect read-only local build/source/pins state (NEVER copies proprietary binaries)."""
    repo = repo_dir or REPO_DIR
    info: dict[str, str] = {"build_env": "collected"}
    lines: list[str] = ["=== Git Repository State ==="]
    for label, cmd in (
        ("head", ["git", "-C", str(repo), "rev-parse", "HEAD"]),
        ("branch", ["git", "-C", str(repo), "rev-parse", "--abbrev-ref", "HEAD"]),
        ("status", ["git", "-C", str(repo), "status", "-sb"]),
        ("diff_stat", ["git", "-C", str(repo), "diff", "--stat"]),
        ("recent_commits", ["git", "-C", str(repo), "log", "-n", "5", "--oneline"]),
    ):
        rc, out, err = run_cmd(cmd, timeout=5.0)
        body = (out or err).strip()
        lines.append(f"--- {label} (rc={rc}) ---\n{body}")
        if label == "head" and rc == 0 and body:
            info["repo_head"] = body[:12]
        if label == "status" and rc == 0:
            dirty_lines = [l for l in body.splitlines()[1:] if l.strip()]
            info["repo_dirty"] = "true" if dirty_lines else "false"

    unixnu_dir = repo / "work" / "UniXNU"
    if unixnu_dir.is_dir():
        lines.append("\n=== work/UniXNU State ===")
        for label, cmd in (
            ("unixnu_head", ["git", "-C", str(unixnu_dir), "rev-parse", "HEAD"]),
            ("unixnu_status", ["git", "-C", str(unixnu_dir), "status", "-sb"]),
            ("unixnu_submodules", ["git", "-C", str(unixnu_dir), "submodule", "status"]),
        ):
            rc, out, err = run_cmd(cmd, timeout=5.0)
            body = (out or err).strip()
            lines.append(f"--- {label} (rc={rc}) ---\n{body}")
            if label == "unixnu_head" and rc == 0 and body:
                info["unixnu_head"] = body[:12]

    lines.append("\n=== Toolchain Versions ===")
    for tool, args in (
        ("python3", ["--version"]),
        ("clang", ["--version"]),
        ("swift", ["--version"]),
        ("zstd", ["--version"]),
        ("xcode-select", ["-p"]),
    ):
        if shutil.which(tool):
            rc, out, err = run_cmd([tool, *args], timeout=4.0)
            first = (out or err).strip().splitlines()[:2]
            lines.append(f"{tool}: {' | '.join(first)}")
        else:
            lines.append(f"{tool}: missing")

    # Audit .pins SHA-256 & byte length ONLY (strictly never copy or dump proprietary blobs).
    pins_dir = repo / "board" / "opd2515" / "configs"
    inputs_dir = repo / "inputs"
    pins_mismatches: list[str] = []
    pins_missing: list[str] = []
    if pins_dir.is_dir():
        lines.append("\n=== Firmware .pins Verification (hashes/sizes only) ===")
        for pin_file in sorted(pins_dir.glob("*.pins")):
            lines.append(f"-- {pin_file.name} --")
            for raw_ln in pin_file.read_text(encoding="utf-8", errors="replace").splitlines():
                ln = raw_ln.strip()
                if not ln or ln.startswith("#"):
                    continue
                parts = ln.split()
                if len(parts) < 2:
                    continue
                # Support both "<sha256> <relpath> [bytes]" and "<relpath> <sha256> [bytes]" formats.
                if re.fullmatch(r"[0-9a-fA-F]{64}", parts[0]):
                    exp_sha, rel = parts[0].lower(), parts[1]
                    exp_sz = int(parts[2]) if len(parts) >= 3 and parts[2].isdigit() else None
                elif re.fullmatch(r"[0-9a-fA-F]{64}", parts[1]):
                    rel, exp_sha = parts[0], parts[1].lower()
                    exp_sz = int(parts[2]) if len(parts) >= 3 and parts[2].isdigit() else None
                else:
                    continue
                cand = inputs_dir / rel
                if not cand.is_file():
                    cand = inputs_dir / Path(rel).name
                if not cand.is_file():
                    pins_missing.append(Path(rel).name)
                    lines.append(f"  MISSING  {rel} (expected sha={exp_sha[:12]}...)")
                    continue
                act_sz = cand.stat().st_size
                act_sha = _sha256_file(cand)
                sz_ok = (exp_sz is None) or (act_sz == exp_sz)
                if act_sha == exp_sha and sz_ok:
                    lines.append(f"  OK       {rel} ({act_sz} B, sha={act_sha[:12]}...)")
                else:
                    pins_mismatches.append(Path(rel).name)
                    lines.append(
                        f"  MISMATCH {rel} (actual={act_sz}B sha={act_sha[:16]}... "
                        f"expected={exp_sz or '?'}B sha={exp_sha[:16]}...)"
                    )
    if pins_mismatches:
        info["pins_mismatch"] = ",".join(pins_mismatches)
    if pins_missing:
        info["pins_missing"] = ",".join(pins_missing)

    out_dir = repo / "out"
    if out_dir.is_dir():
        metas = sorted(out_dir.glob("*.meta.json"), key=lambda p: p.stat().st_mtime, reverse=True)[:3]
        if metas:
            lines.append("\n=== Recent out/*.meta.json ===")
            for mp in metas:
                lines.append(f"-- {mp.name} --")
                lines.append(mp.read_text(encoding="utf-8", errors="replace")[:4096])

    (stage / "build-env.txt").write_text(sanitize_text("\n".join(lines) + "\n"), encoding="utf-8")

    if build_log:
        lp = Path(build_log).expanduser()
        if lp.is_file():
            raw = lp.read_bytes()[-204800:].decode("utf-8", "replace")
            (stage / "build-log-tail.txt").write_text(sanitize_text(raw), encoding="utf-8")
            info["build_log_bytes"] = str(len(raw))
        else:
            info["build_log_error"] = "file not found"
    return info


def discover_serial_ports() -> list[str]:
    sysname = platform.system()
    if sysname == "Darwin":
        return sorted(glob.glob("/dev/cu.usbmodem*"))
    if sysname == "Linux":
        return sorted(glob.glob("/dev/ttyACM*") + glob.glob("/dev/serial/by-id/*OPD2515*"))
    if sysname == "Windows":
        # Enumerate Windows COM ports via registry (stdlib only).
        try:
            import winreg  # type: ignore

            ports: list[str] = []
            with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, r"HARDWARE\DEVICEMAP\SERIALCOMM") as key:
                i = 0
                while True:
                    try:
                        _, val, _ = winreg.EnumValue(key, i)
                        if isinstance(val, str) and val.upper().startswith("COM"):
                            ports.append(val)
                        i += 1
                    except OSError:
                        break
            return sorted(ports, key=lambda s: int(s[3:]) if s[3:].isdigit() else 999)
        except Exception:
            return []
    return []


def _serial_session_posix(port: str, commands: Iterable[str], watch_sec: float) -> str:
    import termios

    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    chunks: list[bytes] = []
    try:
        attrs = termios.tcgetattr(fd)
        attrs[0] = 0
        attrs[1] = 0
        attrs[2] = (attrs[2] & ~(termios.CSIZE | termios.PARENB | termios.CSTOPB)) | termios.CS8 | termios.CLOCAL | termios.CREAD
        attrs[3] = 0
        attrs[4] = termios.B115200
        attrs[5] = termios.B115200
        attrs[6][termios.VMIN] = 0
        attrs[6][termios.VTIME] = 0
        termios.tcsetattr(fd, termios.TCSANOW, attrs)

        def drain(wait_s: float) -> None:
            end = time.monotonic() + wait_s
            while time.monotonic() < end:
                r, _, _ = select.select([fd], [], [], min(0.1, max(0.01, end - time.monotonic())))
                if not r:
                    continue
                try:
                    data = os.read(fd, 8192)
                except OSError:
                    break
                if not data:
                    break
                chunks.append(data)

        drain(0.6)
        for cmd in commands:
            os.write(fd, (cmd.strip() + "\n").encode("ascii", "ignore"))
            drain(1.4 if cmd.strip() in ("replay", "ips") else 0.7)
        if watch_sec > 0:
            drain(watch_sec)
    finally:
        os.close(fd)
    return b"".join(chunks).decode("utf-8", "replace")


def _serial_session_windows(port: str, commands: Iterable[str], watch_sec: float) -> str:
    import ctypes
    from ctypes import wintypes

    k32 = ctypes.windll.kernel32  # type: ignore[attr-defined]
    GENERIC_RW = 0x80000000 | 0x40000000
    OPEN_EXISTING = 3
    INVALID_HANDLE = wintypes.HANDLE(-1).value
    dev_path = port if port.startswith("\\\\.\\") else f"\\\\.\\{port}"

    class DCB(ctypes.Structure):
        _fields_ = [
            ("DCBlength", wintypes.DWORD),
            ("BaudRate", wintypes.DWORD),
            ("flags", wintypes.DWORD),
            ("wReserved", wintypes.WORD),
            ("XonLim", wintypes.WORD),
            ("XoffLim", wintypes.WORD),
            ("ByteSize", wintypes.BYTE),
            ("Parity", wintypes.BYTE),
            ("StopBits", wintypes.BYTE),
            ("XonChar", ctypes.c_char),
            ("XoffChar", ctypes.c_char),
            ("ErrorChar", ctypes.c_char),
            ("EofChar", ctypes.c_char),
            ("EvtChar", ctypes.c_char),
            ("wReserved1", wintypes.WORD),
        ]

    class COMMTIMEOUTS(ctypes.Structure):
        _fields_ = [
            ("ReadIntervalTimeout", wintypes.DWORD),
            ("ReadTotalTimeoutMultiplier", wintypes.DWORD),
            ("ReadTotalTimeoutConstant", wintypes.DWORD),
            ("WriteTotalTimeoutMultiplier", wintypes.DWORD),
            ("WriteTotalTimeoutConstant", wintypes.DWORD),
        ]

    h = k32.CreateFileW(dev_path, GENERIC_RW, 0, None, OPEN_EXISTING, 0, None)
    if h == INVALID_HANDLE:
        raise OSError(f"cannot open {port}")
    chunks: list[bytes] = []
    try:
        dcb = DCB()
        dcb.DCBlength = ctypes.sizeof(DCB)
        if k32.GetCommState(h, ctypes.byref(dcb)):
            dcb.BaudRate = 115200
            dcb.ByteSize = 8
            dcb.Parity = 0
            dcb.StopBits = 0
            # fBinary=1, fDtrControl=1 (ENABLE), fRtsControl=1 (ENABLE)
            dcb.flags = 0x0001 | (1 << 4) | (1 << 12)
            k32.SetCommState(h, ctypes.byref(dcb))
        to = COMMTIMEOUTS(50, 0, 100, 0, 1000)
        k32.SetCommTimeouts(h, ctypes.byref(to))
        buf = ctypes.create_string_buffer(8192)
        nread = wintypes.DWORD(0)
        nwrote = wintypes.DWORD(0)

        def drain(wait_s: float) -> None:
            end = time.monotonic() + wait_s
            while time.monotonic() < end:
                if k32.ReadFile(h, buf, 8192, ctypes.byref(nread), None) and nread.value > 0:
                    chunks.append(buf.raw[: nread.value])

        drain(0.6)
        for cmd in commands:
            payload = (cmd.strip() + "\n").encode("ascii", "ignore")
            k32.WriteFile(h, payload, len(payload), ctypes.byref(nwrote), None)
            drain(1.4 if cmd.strip() in ("replay", "ips") else 0.7)
        if watch_sec > 0:
            drain(watch_sec)
    finally:
        k32.CloseHandle(h)
    return b"".join(chunks).decode("utf-8", "replace")


def serial_session(port: str, commands: Iterable[str], watch_sec: float = 0.0) -> str:
    if platform.system() == "Windows":
        return _serial_session_windows(port, commands, watch_sec)
    return _serial_session_posix(port, commands, watch_sec)


def collect_host_info() -> str:
    lines = [
        f"os={platform.platform()}",
        f"arch={platform.machine()}",
        f"python={platform.python_version()}",
        f"repo={REPO_DIR}",
    ]
    for tool in ("fastboot", "adb", "zstd", "ssh"):
        lines.append(f"tool.{tool}={shutil.which(tool) or 'missing'}")
    rc, out, _ = run_cmd(["git", "-C", str(REPO_DIR), "rev-parse", "--short=8", "HEAD"], timeout=3.0)
    if rc == 0:
        lines.append(f"repo.sha={out.strip()}")
    return "\n".join(lines) + "\n"


def _sanitize_ssh_text(text: str, target: str) -> str:
    # OpenSSH may echo the whole destination or only its host/alias in errors.
    host = target.rsplit("@", 1)[-1]
    for endpoint in dict.fromkeys((target, host)):
        if endpoint:
            text = re.sub(r"(?<![\w.-])" + re.escape(endpoint) + r"(?![\w.-])",
                          "<SSH_ENDPOINT>", text)
    return sanitize_text(text)


UNIFIED_LOG_PREDICATE = (
    'eventType == logEvent AND ('
    'messageType >= 16 OR senderImagePath CONTAINS "kernel" '
    'OR eventMessage CONTAINS "native-metal:" '
    'OR eventMessage CONTAINS "NativeAdrenoMetal" '
    'OR process == "spindump"'
    ') AND NOT ('
    'process == "WindowServer" AND eventMessage CONTAINS "hid_event_callback: Invalid event type"'
    ') AND NOT ('
    'process == "powerd" AND subsystem == "com.apple.powerd" AND (category == "batteryHealth" OR category == "battery")'
    ') AND NOT ('
    '(subsystem == "com.apple.xnu.net.tcp" OR subsystem == "com.apple.xnu.net.udp") AND messageType < 16'
    ')'
)

GPU_METAL_LOG_PREDICATE = (
    'eventType == logEvent AND ('
    'eventMessage CONTAINS "native-metal:" '
    'OR eventMessage CONTAINS "NativeAdrenoMetal" '
    'OR process == "spindump" '
    'OR (process == "WindowServer" AND (eventMessage CONTAINS "Clearing datagram" OR eventMessage CONTAINS "NULL color space" OR eventMessage CONTAINS "GPU"))'
    ')'
)

_REMOTE_REPORTS_SCRIPT = r"""
import glob, json, os, sys
dirs = [
    "/Library/Logs/DiagnosticReports",
    "/Library/Logs/DiagnosticReports/Retired",
    os.path.expanduser("~/Library/Logs/DiagnosticReports"),
    os.path.expanduser("~/Library/Logs/DiagnosticReports/Retired"),
]
seen = set()
panics, ips_files, hang_files = [], [], []
for d in dirs:
    if not os.path.isdir(d):
        continue
    for fn in os.listdir(d):
        if fn in seen:
            continue
        p = os.path.join(d, fn)
        if not os.path.isfile(p):
            continue
        seen.add(fn)
        mt = os.path.getmtime(p)
        if fn.endswith(".ips"):
            low = fn.lower()
            if low.startswith("panic-") or low.startswith("panic_"):
                panics.append((mt, p))
            else:
                ips_files.append((mt, p))
        elif fn.endswith((".spin", ".hang", ".diag")):
            hang_files.append((mt, p))
panics.sort(reverse=True)
ips_files.sort(reverse=True)
hang_files.sort(reverse=True)

ordered_ips = panics[:4] + ips_files[:60]
out = []
raw_crashes = {}

def fmt_arm64_state(ts):
    parts = []
    for k in ("pc", "lr", "sp", "fp", "esr", "far"):
        v = ts.get(k)
        if isinstance(v, dict) and isinstance(v.get("value"), int):
            parts.append(f"{k}=0x{v['value']:x}")
    xs = ts.get("x")
    if isinstance(xs, list):
        for i, item in enumerate(xs[:8]):
            if isinstance(item, dict) and isinstance(item.get("value"), int):
                parts.append(f"x{i}=0x{item['value']:x}")
    return " ".join(parts)

groups = {}
order = []
raw_panic_cnt = 0
raw_user_cnt = 0

for _, p in ordered_ips:
    fn = os.path.basename(p)
    try:
        raw = open(p, "r", errors="replace").read(8 * 1024 * 1024)
    except Exception:
        continue
    low = fn.lower()
    is_panic = low.startswith("panic-") or low.startswith("panic_") or '"bug_type":"210"' in raw[:512] or '"bug_type" : "210"' in raw[:512]
    parts = raw.split("\n", 1)
    body = parts[1] if len(parts) == 2 else raw
    try:
        obj = json.loads(body)
    except Exception:
        obj = None
    if is_panic:
        key = f"KERNEL_PANIC::{fn}"
        if isinstance(obj, dict):
            pstr = obj.get("panicString", "")
            first = pstr.splitlines()[0][:120] if pstr else "kernel panic"
            detail = [f"=== [KERNEL PANIC] {fn} ===", f"date={obj.get('date', obj.get('captureTime', '?'))} build={obj.get('build', '?')}"]
            if pstr:
                detail.append("--- panicString ---")
                detail.extend(pstr.splitlines()[:60])
        else:
            first = "kernel panic"
            detail = [f"=== [KERNEL PANIC] {fn} ==="] + raw.splitlines()[:60]
        order.append(key)
        groups[key] = ["KERNEL_PANIC", 1, fn, first, "\n".join(detail)]
        if raw_panic_cnt < 2:
            raw_crashes[fn] = raw[:2 * 1024 * 1024]
            raw_panic_cnt += 1
        continue
    if not isinstance(obj, dict):
        proc = fn.split("-", 1)[0]
        if proc not in groups:
            order.append(proc)
            groups[proc] = [proc, 1, fn, "non-json", f"=== {fn} ===\n{raw[:1024]}"]
        else:
            groups[proc][1] += 1
        continue
    proc = obj.get("procName") or fn.split("-", 1)[0]
    if proc in groups:
        groups[proc][1] += 1
        continue
    exc = obj.get("exception") or {}
    excs = (exc.get("type", "?") + " " + exc.get("signal", "")).strip()
    detail = [f"=== {fn} ==="]
    hdr = f"proc={proc}"
    if obj.get("pid") is not None:
        hdr += f" pid={obj['pid']}"
    if obj.get("captureTime"):
        hdr += f" time={obj['captureTime']}"
    detail.append(hdr)
    if obj.get("procPath"):
        detail.append(f"path={obj['procPath']}")
    eline = f"exc={excs}"
    if exc.get("subtype"):
        eline += f" subtype={exc['subtype']}"
    if exc.get("codes"):
        eline += f" codes={exc['codes']}"
    detail.append(eline)
    term = obj.get("termination") or {}
    tparts = []
    for k in ("namespace", "code", "indicator"):
        if term.get(k) not in (None, ""):
            tparts.append(f"{k}={term[k]}")
    if tparts:
        detail.append("termination: " + " ".join(tparts))
    if isinstance(term.get("reasons"), list) and term["reasons"]:
        detail.append("termination reasons: " + " | ".join(str(r) for r in term["reasons"][:5]))
    asi = obj.get("asi")
    if isinstance(asi, dict) and asi:
        detail.append("asi:")
        for k in sorted(asi.keys())[:8]:
            vals = asi[k]
            if isinstance(vals, list):
                for v in vals[:4]:
                    detail.append(f"  [{k}] " + str(v).replace("\n", " "))
    vm = obj.get("vmRegionInfo")
    if isinstance(vm, str) and vm:
        detail.append("vmRegionInfo: " + " | ".join(vm.splitlines()[:2]))
    imgs = obj.get("usedImages") or []
    ref_idxs = []
    ref_set = set()
    def add_frames(frames, title, limit):
        detail.append(f"{title} (top {min(len(frames), limit)}):")
        for i, f in enumerate(frames[:limit]):
            idx = f.get("imageIndex", -1)
            off = f.get("imageOffset", 0)
            sym = f.get("symbol")
            loc = f.get("symbolLocation", 0)
            iname = imgs[idx].get("name", f"img{idx}") if 0 <= idx < len(imgs) else f"img{idx}"
            if 0 <= idx < len(imgs) and idx not in ref_set:
                ref_set.add(idx)
                ref_idxs.append(idx)
            if sym:
                detail.append(f"  #{i:02d} {iname} + 0x{off:x} ({sym} + {loc})")
            else:
                detail.append(f"  #{i:02d} {iname} + 0x{off:x}")
    if isinstance(obj.get("lastExceptionBacktrace"), list) and obj["lastExceptionBacktrace"]:
        add_frames(obj["lastExceptionBacktrace"], "lastExceptionBacktrace", 20)
    for t in (obj.get("threads") or []):
        if t.get("triggered"):
            if t.get("queue"):
                detail.append(f"triggered queue: {t['queue']}")
            if isinstance(t.get("threadState"), dict):
                ts_str = fmt_arm64_state(t["threadState"])
                if ts_str:
                    detail.append(f"threadState: {ts_str}")
            add_frames(t.get("frames") or [], "triggered frames", 25)
            break
    if ref_idxs:
        detail.append(f"referenced images ({len(ref_idxs)}):")
        for idx in ref_idxs[:20]:
            im = imgs[idx]
            ver = im.get("CFBundleShortVersionString", "")
            ver_s = f" v{ver}" if ver else ""
            detail.append(f"  [{idx}] {im.get('name', f'img{idx}')}{ver_s} uuid={im.get('uuid', '?')} path={im.get('path', '')}")
    order.append(proc)
    groups[proc] = [proc, 1, fn, excs, "\n".join(detail)]
    if raw_user_cnt < 3:
        raw_crashes[fn] = raw[:2 * 1024 * 1024]
        raw_user_cnt += 1

out.append(f"=== .ips Crash Overview (total={len(ordered_ips)}, panics={len(panics)}, distinct={len(order)}) ===")
for key in order:
    proc, cnt, fn, excs, _ = groups[key]
    out.append(f"  - {proc:28s} count={cnt:<3d} latest={fn} ({excs})")
out.append("")
for key in order[:12]:
    out.append(groups[key][4])
    out.append("")

h_groups = {}
h_order = []
hdr_keys = ("Date/Time:", "End time:", "Command:", "Path:", "PID:", "Event:", "Reason:", "Duration:", "Steps:", "Action taken:")
for _, p in hang_files[:32]:
    fn = os.path.basename(p)
    try:
        lines = open(p, "r", errors="replace").read(2 * 1024 * 1024).splitlines()
    except Exception:
        continue
    cmd = fn.split("_", 1)[0].split("-", 1)[0]
    ev, rs = "", ""
    hdrs, stk = [], []
    in_stk = False
    cur_proc = None
    procs_cap = 0
    lines_in_cur = 0
    for i, ln in enumerate(lines):
        if i < 80:
            for k in hdr_keys:
                if ln.startswith(k):
                    hdrs.append(ln)
                    val = ln[len(k):].strip()
                    if k == "Command:" and val: cmd = val
                    elif k == "Event:" and val: ev = val
                    elif k == "Reason:" and val: rs = val
                    break
        if ln.startswith("Binary Images:"):
            break
        if ln.startswith("Process:"):
            in_stk = False
            lines_in_cur = 0
            cur_proc = ln
            continue
        if ln.startswith(("Heaviest stack", "Powerstats for:")) or (procs_cap == 0 and not in_stk and ln.startswith("  Thread 0x")):
            if procs_cap >= 3 or len(stk) >= 90:
                break
            procs_cap += 1
            in_stk = True
            lines_in_cur = 0
            if cur_proc:
                stk.append(cur_proc)
                cur_proc = None
            stk.append(ln)
            lines_in_cur += 1
            continue
        if in_stk:
            if len(stk) >= 90 or lines_in_cur >= 30:
                in_stk = False
                continue
            stk.append(ln)
            lines_in_cur += 1
    reason = f"{ev} ({rs})" if (ev and rs) else (rs or ev or os.path.splitext(fn)[1].lstrip("."))
    key = f"{cmd}|{reason}"
    if key in h_groups:
        h_groups[key][0] += 1
    else:
        h_order.append(key)
        h_groups[key] = [1, cmd, reason, fn, hdrs, stk]

out.append(f"=== Hang / Spin / Diag Overview (total={len(hang_files[:32])}, distinct={len(h_order)}) ===")
for k in h_order:
    cnt, cmd, rs, fn, _, _ = h_groups[k]
    out.append(f"  - {cmd} x{cnt} | {rs} | latest={fn}")
out.append("")
for k in h_order[:8]:
    _, _, _, fn, hdrs, stk = h_groups[k]
    out.append(f"=== {fn} ===")
    out.extend(hdrs)
    if stk:
        out.append("--- stack excerpt ---")
        out.extend(stk)
    out.append("")

print(json.dumps({"summary": "\n".join(out), "raw_crashes": raw_crashes}))
"""


def _build_ssh_base_cmd(target: str) -> list[str]:
    host = target.rsplit("@", 1)[-1].strip("[]")
    cmd = ["ssh", "-o", "ConnectTimeout=4", "-o", "BatchMode=yes"]
    if host.lower().startswith("fe80:"):
        cmd += ["-6", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null"]
    else:
        cmd += ["-o", "StrictHostKeyChecking=accept-new"]
    cmd.append(target)
    return cmd


def collect_ssh(target: str, stage: Path, topic: str = "auto") -> dict[str, str]:
    info: dict[str, str] = {"ssh_target": "<SSH_ENDPOINT>"}
    base_cmd = _build_ssh_base_cmd(target)
    remote_script = (
        "export PATH=\"$PATH:/usr/local/bin\"; "
        "echo '=== build_info ==='; sysctl -n kern.opd2515.build_info 2>&1; "
        "echo '=== kern.version ==='; sysctl -n kern.version 2>&1; "
        "echo '=== kern.bootargs ==='; sysctl -n kern.bootargs 2>&1; "
        "echo '=== opd-hw-check --doctor ==='; "
        "(command -v opd-hw-check >/dev/null 2>&1 && opd-hw-check --doctor --no-color || echo '(opd-hw-check not installed)') 2>&1; "
        "echo '=== wifi_diag ==='; sysctl -n kern.opd2515.wifi_diag 2>&1; "
        "echo '=== fastchg_log ==='; sysctl -n kern.opd2515_fastchg_log 2>&1; "
        "echo '=== penchg_status ==='; sysctl -n kern.opd2515_penchg_status 2>&1; "
        "echo '=== qbt ==='; sysctl -n kern.qbt_boot kern.qbt_power_on kern.qbt_firmware 2>&1; "
        "echo '=== firmware ==='; ls -lan ~/Library/Firmware 2>&1; shasum -a 256 ~/Library/Firmware/* 2>&1; "
        "echo '=== ips ==='; ls -ltn /Library/Logs/DiagnosticReports /Library/Logs/DiagnosticReports/Retired ~/Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports/Retired 2>/dev/null | head -n 30"
    )
    rc, out, err = run_cmd(base_cmd + [remote_script], timeout=15.0)
    info["ssh_rc"] = str(rc)
    (stage / "ssh-diag.txt").write_text(_sanitize_ssh_text(out + "\n" + err, target), encoding="utf-8")
    if rc == 0:
        _, kout, _ = run_cmd(base_cmd + ["sysctl -n kern.opd2515.klog 2>/dev/null"], timeout=10.0)
        if kout:
            (stage / "klog-current.log").write_text(_sanitize_ssh_text(kout, target), encoding="utf-8")
            info["klog_bytes"] = str(len(kout))
        _, cout, _ = run_cmd(
            base_cmd + ["tail -c 204800 /tmp/opd-touch-ui.log /var/log/opd-unlockd.err /tmp/opd-pen-bridge.log 2>/dev/null"],
            timeout=10.0,
        )
        if cout:
            (stage / "companion-logs.txt").write_text(_sanitize_ssh_text(cout, target), encoding="utf-8")
        _, pout, _ = run_cmd(
            base_cmd + [
                "echo '=== ps (comm only, top CPU) ==='; ps -axo pid,ppid,state,%cpu,%mem,rss,etime,comm | head -n 1; "
                "ps -axo pid,ppid,state,%cpu,%mem,rss,etime,comm | tail -n +2 | sort -k4 -rn | head -n 40; "
                "echo '=== blocked (U/Z/T) ==='; ps -axo pid,ppid,state,%cpu,%mem,rss,etime,comm | awk 'NR>1 && $3 ~ /[UZT]/'; "
                "echo '=== vm_stat ==='; vm_stat"
            ],
            timeout=8.0,
        )
        if pout:
            (stage / "process-snapshot.txt").write_text(_sanitize_ssh_text(pout, target), encoding="utf-8")
        pred_sq = UNIFIED_LOG_PREDICATE.replace("'", "'\\''")
        _, uout, _ = run_cmd(
            base_cmd + [
                f"/usr/bin/log show --last 5m --style compact --no-debug --no-info --predicate '{pred_sq}' 2>/dev/null | tail -c 524288"
            ],
            timeout=12.0,
        )
        if uout:
            (stage / "unified-log-5m.txt").write_text(_sanitize_ssh_text(uout, target), encoding="utf-8")
            info["unified_log_bytes"] = str(len(uout))
        gpu_sq = GPU_METAL_LOG_PREDICATE.replace("'", "'\\''")
        _, gout, _ = run_cmd(
            base_cmd + [
                f"/usr/bin/log show --last 15m --style compact --no-debug --predicate '{gpu_sq}' 2>/dev/null | tail -c 262144"
            ],
            timeout=10.0,
        )
        if gout:
            (stage / "gpu-metal-log.txt").write_text(_sanitize_ssh_text(gout, target), encoding="utf-8")
            info["gpu_metal_log_bytes"] = str(len(gout))
        b64_py = base64.b64encode(_REMOTE_REPORTS_SCRIPT.encode("utf-8")).decode("ascii")
        _, rout, _ = run_cmd(
            base_cmd + [f"python3 -c 'import base64; exec(base64.b64decode(\"{b64_py}\"))' 2>/dev/null"],
            timeout=15.0,
        )
        if rout:
            try:
                payload = json.loads(rout)
                summary_txt = payload.get("summary", "")
                if summary_txt:
                    (stage / "reports-summary.txt").write_text(_sanitize_ssh_text(summary_txt, target), encoding="utf-8")
                raw_crashes = payload.get("raw_crashes") or {}
                if raw_crashes:
                    crashes_dir = stage / "crashes"
                    crashes_dir.mkdir(exist_ok=True)
                    for fname, body in raw_crashes.items():
                        safe_name = os.path.basename(fname)
                        if safe_name:
                            (crashes_dir / safe_name).write_text(_sanitize_ssh_text(body, target), encoding="utf-8")
                    info["raw_crashes_count"] = str(len(raw_crashes))
            except Exception:
                (stage / "reports-summary.txt").write_text(_sanitize_ssh_text(rout, target), encoding="utf-8")
        t_script = _topic_shell_script(topic)
        if t_script:
            _, tout, terr = run_cmd(base_cmd + [t_script], timeout=12.0)
            if tout or terr:
                (stage / "topic-diag.txt").write_text(_sanitize_ssh_text(tout + "\n" + terr, target), encoding="utf-8")
                info["topic_diag"] = topic
    return info


def collect_serial(port: str, stage: Path, watch_sec: float = 0.0) -> dict[str, str]:
    info: dict[str, str] = {"serial_port": port}
    cmds = ["status", "sys snap", "ips ls", "ips", "ws status", "replay"]
    raw = serial_session(port, cmds, watch_sec=watch_sec)
    (stage / "serial-console.log").write_text(sanitize_text(raw), encoding="utf-8")
    info["serial_bytes"] = str(len(raw))
    return info


def collect_fastboot(stage: Path) -> dict[str, str]:
    info: dict[str, str] = {}
    rc, devs, _ = run_cmd(["fastboot", "devices"], timeout=4.0)
    if rc != 0 or not devs.strip():
        return info
    lines = [l for l in devs.splitlines() if l.strip()]
    info["fastboot_count"] = str(len(lines))
    _, prod_out, prod_err = run_cmd(["fastboot", "getvar", "product"], timeout=4.0)
    m = re.search(r"product:\s*(\S+)", prod_out + "\n" + prod_err)
    if m:
        info["fastboot_product"] = m.group(1).strip()
    _, all_out, all_err = run_cmd(["fastboot", "getvar", "all"], timeout=6.0)
    # Strip serialno lines before saving
    filtered = "\n".join(
        l for l in (all_out + "\n" + all_err).splitlines() if "serialno" not in l.lower()
    )
    (stage / "fastboot-getvar.txt").write_text(sanitize_text(filtered), encoding="utf-8")
    return info


def collect_adb(stage: Path) -> dict[str, str]:
    info: dict[str, str] = {}
    rc, devs, _ = run_cmd(["adb", "devices"], timeout=4.0)
    online = [l for l in devs.splitlines()[1:] if "\tdevice" in l]
    if rc != 0 or not online:
        return info
    info["adb_count"] = str(len(online))
    _, out, err = run_cmd(
        [
            "adb",
            "shell",
            "getprop ro.product.model; getprop ro.product.device; getprop ro.build.display.id; "
            "getprop ro.boot.flash.locked; getprop ro.boot.verifiedbootstate; "
            "ls -l /dev/block/by-name/unixnu /dev/block/by-name/unixnu_esp 2>&1; "
            "ls -l /vendor/firmware/vpu40_1v.mbn 2>&1",
        ],
        timeout=8.0,
    )
    (stage / "adb-ro-check.txt").write_text(sanitize_text(out + "\n" + err), encoding="utf-8")
    return info


def _extract_triage_flags(mode: str, meta: dict[str, str], stage: Path) -> list[str]:
    flags: list[str] = []
    prod = meta.get("fastboot_product")
    if prod and prod != "canoe":
        flags.append(f"Fastboot `product={prod}`（不是 `canoe`，误进了原厂 ABL Fastboot）")

    serial_p = stage / "serial-console.log"
    if serial_p.is_file():
        st = serial_p.read_text(encoding="utf-8", errors="replace")
        if "PANIC" in st or "panic(" in st:
            flags.append("串口日志检测到 **PANIC**")
        m = re.search(r"smmu_err=(\d+)", st)
        if m and int(m.group(1)) > 0:
            flags.append(f"`smmu_err={m.group(1)}`")

    for diag_name in ("ssh-diag.txt", "local-diag.txt"):
        diag_p = stage / diag_name
        if diag_p.is_file():
            st = diag_p.read_text(encoding="utf-8", errors="replace")
            if "[FAIL]" in st:
                flags.append("`opd-hw-check --doctor` 存在 `[FAIL]` 项")
            for fw in ("vpu40_1v.mbn", "sensors_registry.bin"):
                if fw not in st:
                    flags.append(f"可能缺少外置固件 `{fw}`")
            if "dirty=1" in st or "-dirty" in st:
                flags.append("检测到本地未提交改动构建（`dirty build`）")
            break

    rep_p = stage / "reports-summary.txt"
    if rep_p.is_file():
        rt = rep_p.read_text(encoding="utf-8", errors="replace")
        if "KERNEL_PANIC" in rt:
            flags.append("检测到内核 Panic 报告（`panic-*.ips`）")

    if meta.get("pins_mismatch"):
        flags.append(f"本地固件与 `.pins` 校验不一致：`{meta['pins_mismatch']}`")
    if meta.get("repro_new_reports_count") and int(meta["repro_new_reports_count"]) > 0:
        flags.append(f"复现窗口 `[T0, T1]` 新增崩溃/卡死报告：`{meta.get('repro_new_reports', meta['repro_new_reports_count'])}`")

    if mode == "none":
        flags.append("未检测到在线设备（仅收集了宿主机环境与前置条件信息）")
    return flags


def build_summary(stamp: str, mode: str, meta: dict[str, str], stage: Path, note: str) -> str:
    flags = _extract_triage_flags(mode, meta, stage)

    lines = [
        f"# OPD2515 诊断摘要 ({stamp})",
        "",
        f"- **采集通道**: `{mode}`",
        f"- **宿主机**: `{platform.platform()}` ({platform.machine()})",
        f"- **脱敏状态**: 已自动脱敏（SSID/BSSID/MAC/IP/用户名/序列号/邮箱/Token；排除输入法日志）",
    ]
    if note.strip():
        lines.append(f"- **用户备注**: {sanitize_text(note.strip())}")
    for k, v in sorted(meta.items()):
        lines.append(f"- **{k}**: `{sanitize_text(v)}`")
    lines.append(
        "- **自动分诊标记**: "
        + ("无自动告警" if not flags else " · ".join(flags))
    )
    return "\n".join(lines) + "\n"


def _extract_build_info_from_stage(stage: Path) -> str:
    for fname in ("ssh-diag.txt", "local-diag.txt"):
        p = stage / fname
        if p.is_file():
            txt = p.read_text(encoding="utf-8", errors="replace")
            m = re.search(r"=== build_info ===\s*\n([^\n]+)", txt)
            if m and m.group(1).strip() and "unknown oid" not in m.group(1).lower():
                return m.group(1).strip()
    ser = stage / "serial-console.log"
    if ser.is_file():
        txt = ser.read_text(encoding="utf-8", errors="replace")
        m = re.search(r"\[opd-id\]\s*([^\r\n]+)", txt)
        if m:
            return m.group(1).strip()
    return ""


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Collect sanitized OPD2515 diagnostic logs into a .zip archive.")
    ap.add_argument("--ssh", default="", help="Explicit SSH target (e.g. macos@fe80::...%%en5 or macos@192.168.x.x)")
    ap.add_argument("--auto-ecm-ssh", action="store_true", help="Auto-discover USB-C ECM link-local IPv6 SSH if --ssh is omitted")
    ap.add_argument("--local", action="store_true", help="Collect diagnostics directly on the OPD2515 tablet (no SSH)")
    ap.add_argument("--port", default="", help="Explicit serial port (/dev/cu.usbmodem*, /dev/ttyACM*, COMx)")
    ap.add_argument("--watch", type=float, default=0.0, help="Extra seconds to keep listening on serial")
    ap.add_argument("--topic", choices=VALID_TOPICS, default="auto", help="Subsystem focus for targeted extra diagnostics")
    ap.add_argument("--repro", action="store_true", help="Capture T0 -> reproduce -> T1 differential window (klog delta + new crashes)")
    ap.add_argument("--repro-wait", type=float, default=0.0, help="Non-interactive seconds to wait between T0 and T1 in --repro mode")
    ap.add_argument("--repro-cmd", default="", help="Optional command executed between T0 and T1 in --repro mode")
    ap.add_argument("--build-env", action="store_true", help="Collect read-only local repo, toolchain, and .pins verification state")
    ap.add_argument("--build-log", default="", help="Optional path to a failed build/audit log file (sanitized tail included)")
    ap.add_argument("--note", default="", help="Optional 1-line description of what happened")
    ap.add_argument("--out", default="", help="Output .zip path (default: ./opd2515-diag-<ts>.zip)")
    ap.add_argument("--serial-only", action="store_true", help="Skip SSH/Fastboot/ADB and only capture serial")
    args = ap.parse_args(argv)

    stamp = _dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    folder = f"opd2515-diag-{stamp}"
    out_zip = Path(args.out).expanduser() if args.out else Path.cwd() / f"{folder}.zip"

    with tempfile.TemporaryDirectory(prefix="opd-collect-") as td:
        stage = Path(td) / folder
        stage.mkdir(parents=True)
        (stage / "host-info.txt").write_text(sanitize_text(collect_host_info()), encoding="utf-8")

        meta: dict[str, str] = {}
        modes: list[str] = []
        if args.topic and args.topic != "auto":
            meta["topic"] = args.topic

        repro_done = False

        if args.local and not args.serial_only:
            print("[1/3] Collecting directly on local OPD2515 tablet...")
            if args.repro:
                meta.update(_collect_repro_window(stage, None, sanitize_text, args.repro_wait, args.repro_cmd))
                repro_done = True
            meta.update(collect_local(stage, topic=args.topic))
            modes.append("local")
        else:
            ssh_target = args.ssh
            if not ssh_target and args.auto_ecm_ssh and not args.serial_only:
                cands = discover_ecm_ssh_targets()
                if cands:
                    ssh_target = cands[0]
                    print(f"[auto] Discovered USB-C ECM SSH target: {ssh_target}")
            if ssh_target and not args.serial_only:
                print(f"[1/3] Collecting via SSH ({ssh_target})...")
                if args.repro:
                    base_cmd = _build_ssh_base_cmd(ssh_target)
                    meta.update(
                        _collect_repro_window(
                            stage,
                            base_cmd,
                            lambda t, tgt=ssh_target: _sanitize_ssh_text(t, tgt),
                            args.repro_wait,
                            args.repro_cmd,
                        )
                    )
                    repro_done = True
                meta.update(collect_ssh(ssh_target, stage, topic=args.topic))
                modes.append("ssh")

        port = args.port
        if not port and not args.local:
            ports = discover_serial_ports()
            if ports:
                port = ports[0]
        if port:
            print(f"[2/3] Collecting via USB-C serial ({port})...")
            try:
                watch_s = args.watch
                if args.repro and not repro_done:
                    watch_s = max(watch_s, args.repro_wait if args.repro_wait > 0 else 8.0)
                    print(f"[repro] Monitoring serial stream for {watch_s:.1f}s during reproduction...")
                    repro_done = True
                meta.update(collect_serial(port, stage, watch_sec=watch_s))
                modes.append("serial")
            except Exception as e:
                meta["serial_error"] = str(e)

        if not args.serial_only and not args.local:
            if shutil.which("fastboot"):
                fb = collect_fastboot(stage)
                if fb:
                    print("[2/3] Collected read-only Fastboot state.")
                    meta.update(fb)
                    modes.append("fastboot")
            if shutil.which("adb"):
                ab = collect_adb(stage)
                if ab:
                    print("[2/3] Collected read-only ADB state.")
                    meta.update(ab)
                    modes.append("adb")

        if args.build_env or args.build_log or args.topic == "build":
            print("[2/3] Collecting read-only build/repo/.pins state...")
            meta.update(collect_build_env(stage, build_log=args.build_log))
            modes.append("build-env")

        mode_str = "+".join(modes) if modes else "none"
        flags = _extract_triage_flags(mode_str, meta, stage)
        summary = build_summary(stamp, mode_str, meta, stage, args.note)
        (stage / "SUMMARY.md").write_text(summary, encoding="utf-8")

        build_info = _extract_build_info_from_stage(stage)
        manifest = {
            "schema": "opd2515-diag-v2",
            "stamp": stamp,
            "mode": mode_str,
            "modes": modes,
            "topic": args.topic,
            "repro": bool(args.repro),
            "note": sanitize_text(args.note.strip()) if args.note.strip() else "",
            "build_info": sanitize_text(build_info),
            "triage_flags": flags,
            "meta": {k: sanitize_text(v) for k, v in sorted(meta.items())},
            "files": sorted(p.relative_to(stage).as_posix() for p in stage.rglob("*") if p.is_file()),
        }
        (stage / "manifest.json").write_text(
            json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8",
        )

        out_zip.parent.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            for p in sorted(stage.rglob("*")):
                if p.is_file():
                    zf.write(p, arcname=f"{folder}/{p.relative_to(stage).as_posix()}")

    print("\n" + summary)
    print(f"[3/3] Saved sanitized diagnostic bundle -> {out_zip} ({out_zip.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
