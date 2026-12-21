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
import datetime as _dt
import glob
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


def collect_ssh(target: str, stage: Path) -> dict[str, str]:
    info: dict[str, str] = {"ssh_target": "<SSH_ENDPOINT>"}
    base_cmd = ["ssh", "-o", "ConnectTimeout=4", "-o", "BatchMode=yes", target]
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
        "echo '=== ips ==='; ls -ltn /Library/Logs/DiagnosticReports ~/Library/Logs/DiagnosticReports 2>/dev/null | head -n 15"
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


def build_summary(stamp: str, mode: str, meta: dict[str, str], stage: Path, note: str) -> str:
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

    ssh_p = stage / "ssh-diag.txt"
    if ssh_p.is_file():
        st = ssh_p.read_text(encoding="utf-8", errors="replace")
        if "[FAIL]" in st:
            flags.append("`opd-hw-check --doctor` 存在 `[FAIL]` 项")
        for fw in ("vpu40_1v.mbn", "sensors_registry.bin"):
            if fw not in st:
                flags.append(f"可能缺少外置固件 `{fw}`")

    if mode == "none":
        flags.append("未检测到在线设备（仅收集了宿主机环境与前置条件信息）")

    lines = [
        f"# OPD2515 诊断摘要 ({stamp})",
        "",
        f"- **采集通道**: `{mode}`",
        f"- **宿主机**: `{platform.platform()}` ({platform.machine()})",
        f"- **脱敏状态**: 已自动脱敏（SSID/BSSID/MAC/IP/用户名/序列号/邮箱；排除输入法日志）",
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


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Collect sanitized OPD2515 diagnostic logs into a .zip archive.")
    ap.add_argument("--ssh", default="", help="Explicit SSH target (e.g. macos@fe80::...%%en5 or macos@192.168.x.x)")
    ap.add_argument("--port", default="", help="Explicit serial port (/dev/cu.usbmodem*, /dev/ttyACM*, COMx)")
    ap.add_argument("--watch", type=float, default=0.0, help="Extra seconds to keep listening on serial")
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

        if args.ssh and not args.serial_only:
            print(f"[1/3] Collecting via SSH ({args.ssh})...")
            meta.update(collect_ssh(args.ssh, stage))
            modes.append("ssh")

        port = args.port
        if not port:
            ports = discover_serial_ports()
            if ports:
                port = ports[0]
        if port:
            print(f"[2/3] Collecting via USB-C serial ({port})...")
            try:
                meta.update(collect_serial(port, stage, watch_sec=args.watch))
                modes.append("serial")
            except Exception as e:
                meta["serial_error"] = str(e)

        if not args.serial_only:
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

        mode_str = "+".join(modes) if modes else "none"
        summary = build_summary(stamp, mode_str, meta, stage, args.note)
        (stage / "SUMMARY.md").write_text(summary, encoding="utf-8")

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
