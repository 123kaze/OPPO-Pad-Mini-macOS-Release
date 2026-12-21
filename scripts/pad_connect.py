#!/usr/bin/env python3
"""Unified OPD2515 connection helper (status / ssh / scp / recover).

Always prefers the direct USB-C CDC-ECM IPv6 link-local interface (`en1` on pad,
auto-discovered on host via `ui_harness.discover_en1_ssh_target`) because it is
immune to Wi-Fi subnet mismatches, double-NAT, mDNS isolation, and VPN `utun`
routing, and delivers steady ~1.1 MB/s SCP with zero packet loss.

Zero third-party dependencies (Python 3 stdlib only).
"""
from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import re
import shlex
import socket
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
from ui_harness import discover_en1_ssh_target  # noqa: E402

CTL_DIR = Path("/tmp/opd-ssh-ctl")
DEFAULT_USER = os.environ.get("OPD2515_SSH_USER", "macos")
DEFAULT_IMG = ROOT / "out" / "opd2515-stage6b.img"


def run_capture(cmd: list[str], timeout: float = 5.0) -> tuple[int, str, str]:
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except FileNotFoundError:
        return 127, "", f"not found: {cmd[0]}"
    except subprocess.TimeoutExpired:
        return 124, "", f"timeout after {timeout}s"


def find_serial_ports() -> list[str]:
    return sorted(glob.glob("/dev/cu.usbmodem*"))


def find_fastboot_devices() -> list[str]:
    rc, out, _ = run_capture(["fastboot", "devices"], timeout=3.0)
    if rc != 0:
        return []
    return [line.strip() for line in out.splitlines() if "\t" in line]


def find_adb_devices() -> list[str]:
    rc, out, _ = run_capture(["adb", "devices"], timeout=3.0)
    if rc != 0:
        return []
    lines = [line.strip() for line in out.splitlines()[1:] if line.strip() and "\t" in line]
    return [l for l in lines if not l.endswith("offline")]


def host_wifi_ipv4() -> str | None:
    rc, out, _ = run_capture(["/usr/sbin/ipconfig", "getifaddr", "en0"], timeout=2.0)
    if rc == 0 and out.strip():
        return out.strip()
    return None


def is_ipv6_target(target: str) -> bool:
    return ":" in target


def split_user_host(spec: str) -> tuple[str, str]:
    spec = spec.strip()
    if "@" in spec:
        u, h = spec.split("@", 1)
        return u, h.strip("[]")
    return DEFAULT_USER, spec.strip("[]")


def resolve_ssh_target(explicit: str = "", wait_sec: float = 3.0) -> tuple[str | None, str | None, str]:
    """Return (user, host, transport) where transport is 'usb-ecm' | 'explicit' | 'env' | 'mdns' | 'none'."""
    if explicit:
        u, h = split_user_host(explicit)
        return u, h, "explicit"

    iface, ecm_addr = discover_en1_ssh_target(wait_sec=wait_sec)
    if ecm_addr:
        return DEFAULT_USER, ecm_addr, f"usb-ecm({iface})"

    env_host = os.environ.get("OPD2515_SSH_HOST", "").strip()
    if env_host:
        u, h = split_user_host(env_host)
        rc, out, _ = run_capture(
            ["ssh", "-o", "ConnectTimeout=2", "-o", "BatchMode=yes", f"{u}@{h}", "echo OK"],
            timeout=4.0,
        )
        if rc == 0 and "OK" in out:
            return u, h, "env"

    try:
        ip = socket.gethostbyname("OPPO-Pad-Mini.local")
        if ip:
            rc, out, _ = run_capture(
                ["ssh", "-o", "ConnectTimeout=2", "-o", "BatchMode=yes", f"{DEFAULT_USER}@{ip}", "echo OK"],
                timeout=4.0,
            )
            if rc == 0 and "OK" in out:
                return DEFAULT_USER, ip, "mdns"
    except OSError:
        pass

    return None, None, "none"


def ctl_path_for(host: str) -> str:
    CTL_DIR.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256(host.encode("utf-8")).hexdigest()[:12]
    return str(CTL_DIR / f"c-{digest}.sock")


def ssh_base_args(user: str, host: str, persist: bool = True) -> list[str]:
    args = ["ssh"]
    if is_ipv6_target(host):
        args.append("-6")
    args += [
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "LogLevel=ERROR",
        "-o", "ConnectTimeout=5",
        "-o", "ServerAliveInterval=5",
        "-o", "ServerAliveCountMax=3",
    ]
    if persist:
        args += [
            "-o", "ControlMaster=auto",
            "-o", f"ControlPath={ctl_path_for(host)}",
            "-o", "ControlPersist=120",
        ]
    args.append(f"{user}@{host}")
    return args


def parse_build_info(
    raw: str,
    boot_guard_raw: str = "",
    boottime_raw: str = "",
) -> dict[str, object]:
    """Parse `kern.opd2515.build_info` (+ optional `boot_guard` & `kern.boottime`) or `[opd-id]`."""
    info: dict[str, object] = {}
    text = (raw or "").strip()
    if not text or text == "NONE":
        return info

    # Extract `built=...` first because __DATE__ contains spaces (e.g. "Dec 21 2026_02:12:33").
    m_built = re.search(r"\bbuilt=([^\r\n]+?)(?=\s+[A-Za-z0-9_]+=|$)", text)
    if m_built:
        info["built"] = m_built.group(1).strip()
        scrubbed = text[: m_built.start()] + text[m_built.end() :]
    else:
        scrubbed = text

    for k, v in re.findall(r"\b([A-Za-z0-9_]+)=([^\s]+)", scrubbed):
        info[k] = v

    # Fallback for older kernels that only emitted `git=` / `sha=` without `build_id=`.
    if "build_id" not in info and "git" in info:
        info["build_id"] = info["git"]

    bg = (boot_guard_raw or "").strip()
    if bg and bg != "NONE":
        m_slot = re.search(r"\bslot=([^\s]+)", bg)
        if m_slot:
            info["boot_guard_slot"] = m_slot.group(1)
        m_conf = re.search(r"\bconfirmed=([01])", bg)
        if m_conf:
            info["boot_guard_confirmed"] = m_conf.group(1) == "1"

    if "slot" not in info or info.get("slot") in ("", "unknown", "none"):
        if info.get("boot") == "ramdisk":
            info["slot"] = "ramdisk"
        elif "boot_guard_slot" in info:
            info["slot"] = info["boot_guard_slot"]

    bt = (boottime_raw or "").strip()
    if bt and bt != "NONE":
        m_sec = re.search(r"sec\s*=\s*(\d+)", bt)
        if m_sec:
            info["boottime_sec"] = int(m_sec.group(1))
        m_str = re.search(r"\}\s*(.+)$", bt)
        if m_str:
            info["boottime_str"] = m_str.group(1).strip()

    info["raw"] = text
    return info


def load_image_meta(img_path: Path | str | None = None) -> dict[str, object] | None:
    """Load sidecar `<img_path>.meta.json` generated by `build_and_audit.sh`."""
    p = Path(img_path) if img_path else DEFAULT_IMG
    meta_p = Path(str(p) + ".meta.json")
    if not meta_p.is_file():
        return None
    try:
        data = json.loads(meta_p.read_text(encoding="utf-8"))
        if isinstance(data, dict):
            data["_meta_path"] = str(meta_p)
            return data
    except Exception:
        pass
    return None


def compare_build_identity(
    live: dict[str, object] | None,
    local_meta: dict[str, object] | None,
    *,
    expect_build_id: str = "",
    expect_boot: str = "",
) -> dict[str, object]:
    """Compare live kernel build identity against expected build_id / boot source / local `.meta.json`."""
    if not live:
        return {"status": "offline", "match": False, "reasons": ["live build_info unavailable"]}

    reasons: list[str] = []
    live_bid = str(live.get("build_id") or "")
    live_boot = str(live.get("boot") or "")

    target_bid = expect_build_id.strip()
    if not target_bid and local_meta:
        cand = str(local_meta.get("build_id") or "").strip()
        if cand and cand != "unknown":
            target_bid = cand

    if target_bid:
        if not live_bid:
            reasons.append(f"live missing build_id (expected {target_bid})")
        elif live_bid != target_bid:
            reasons.append(f"build_id mismatch: live={live_bid} expected={target_bid}")

    if expect_boot:
        if live_boot != expect_boot:
            reasons.append(f"boot source mismatch: live={live_boot or 'unknown'} expected={expect_boot}")

    if reasons:
        return {
            "status": "mismatch",
            "match": False,
            "expected_build_id": target_bid or None,
            "expected_boot": expect_boot or None,
            "reasons": reasons,
        }
    if not target_bid and not expect_boot:
        return {
            "status": "no_meta",
            "match": None,
            "expected_build_id": None,
            "expected_boot": None,
            "reasons": [],
        }
    return {
        "status": "match",
        "match": True,
        "expected_build_id": target_bid or None,
        "expected_boot": expect_boot or None,
        "reasons": [],
    }


def query_live_build_identity_ssh(user: str, host: str, timeout: float = 6.0) -> dict[str, object]:
    cmd = (
        "echo OK; "
        "echo \"BUILD_INFO:$(sysctl -n kern.opd2515.build_info 2>/dev/null || echo NONE)\"; "
        "echo \"BOOT_GUARD:$(sysctl -n kern.opd2515.boot_guard 2>/dev/null || echo NONE)\"; "
        "echo \"BOOTTIME:$(sysctl -n kern.boottime 2>/dev/null || echo NONE)\""
    )
    rc, out, _ = run_capture(ssh_base_args(user, host) + [cmd], timeout=timeout)
    if rc != 0:
        return {}
    binfo = bguard = btime = ""
    for line in out.splitlines():
        if line.startswith("BUILD_INFO:"):
            binfo = line[len("BUILD_INFO:"):].strip()
        elif line.startswith("BOOT_GUARD:"):
            bguard = line[len("BOOT_GUARD:"):].strip()
        elif line.startswith("BOOTTIME:"):
            btime = line[len("BOOTTIME:"):].strip()
    return parse_build_info(binfo, bguard, btime)


def cmd_status(args: argparse.Namespace) -> int:
    serials = find_serial_ports()
    fastboot = find_fastboot_devices()
    adb = find_adb_devices()
    iface, ecm_addr = discover_en1_ssh_target(wait_sec=args.wait)
    user, host, transport = resolve_ssh_target(explicit=args.host, wait_sec=0.1)
    host_ip = host_wifi_ipv4()

    pad_wifi_ip = None
    usbcon_reconnect_val = None
    live_build: dict[str, object] = {}
    ssh_ok = False
    hints: list[str] = []

    if host:
        probe_cmd = (
            "echo OK; "
            "echo \"WIFI:$(ipconfig getifaddr en0 2>/dev/null || echo NO_WIFI)\"; "
            "echo \"USBCON:$(sysctl -n kern.opd2515_usbcon_reconnect 2>/dev/null || echo NO_SYSCTL)\"; "
            "echo \"BUILD_INFO:$(sysctl -n kern.opd2515.build_info 2>/dev/null || echo NONE)\"; "
            "echo \"BOOT_GUARD:$(sysctl -n kern.opd2515.boot_guard 2>/dev/null || echo NONE)\"; "
            "echo \"BOOTTIME:$(sysctl -n kern.boottime 2>/dev/null || echo NONE)\""
        )
        rc, out, _ = run_capture(ssh_base_args(user, host) + [probe_cmd], timeout=6.0)
        lines = [l.strip() for l in out.splitlines() if l.strip()]
        if rc == 0 and lines and lines[0] == "OK":
            ssh_ok = True
            binfo = bguard = btime = ""
            for ln in lines[1:]:
                if ln.startswith("WIFI:"):
                    v = ln[5:].strip()
                    if v and v != "NO_WIFI":
                        pad_wifi_ip = v
                elif ln.startswith("USBCON:"):
                    v = ln[7:].strip()
                    if v and v != "NO_SYSCTL":
                        usbcon_reconnect_val = v
                elif ln.startswith("BUILD_INFO:"):
                    binfo = ln[11:].strip()
                elif ln.startswith("BOOT_GUARD:"):
                    bguard = ln[11:].strip()
                elif ln.startswith("BOOTTIME:"):
                    btime = ln[9:].strip()
            live_build = parse_build_info(binfo, bguard, btime)

    local_meta = load_image_meta(getattr(args, "img", None) or DEFAULT_IMG)
    img_cmp = compare_build_identity(live_build, local_meta) if ssh_ok else {"status": "offline", "match": None, "reasons": []}

    if not serials and not ecm_addr:
        if fastboot:
            hints.append(f"Tablet is in Fastboot ({fastboot[0]}). Boot macOS: python3 scripts/pad_connect.py recover")
        elif ssh_ok:
            hints.append(
                "USB serial & ECM are absent while SSH is reachable. "
                "If direct UFS boot skipped UEFI InitUsbControllerGuid, run: "
                f"python3 scripts/pad_connect.py recover --host {user}@{host}"
            )
        elif adb:
            hints.append("Tablet is in Android ADB. Boot macOS: python3 scripts/pad_connect.py recover")
        else:
            hints.append("No USB serial, ECM, Fastboot, ADB, or SSH detected. Check USB-C data cable or pass --host <user@ip>.")

    if host_ip and pad_wifi_ip:
        if host_ip.rsplit(".", 1)[0] != pad_wifi_ip.rsplit(".", 1)[0]:
            hints.append(
                f"Wi-Fi subnet mismatch: host={host_ip}, pad={pad_wifi_ip} (mDNS blocked, double-NAT). "
                "Use USB-C ECM via pad_connect.py ssh/scp, or move both to the same SSID/subnet."
            )

    if ssh_ok and img_cmp.get("status") == "mismatch":
        hints.append(
            "IMAGE MISMATCH: " + "; ".join(str(r) for r in img_cmp.get("reasons", [])) +
            f" (live boot={live_build.get('boot', '?')}/{live_build.get('slot', '?')}). "
            "Memory-boot latest image before testing."
        )
    elif ssh_ok and live_build.get("boot") == "esp" and local_meta:
        hints.append(
            f"Live kernel booted from ESP ({live_build.get('slot', '?')}), not ramdisk."
        )

    info = {
        "serial_ports": serials,
        "usb_ecm": {"iface": iface, "target": ecm_addr},
        "ssh": {"ok": ssh_ok, "user": user, "host": host, "transport": transport},
        "wifi": {"host_ipv4": host_ip, "pad_ipv4": pad_wifi_ip},
        "usbcon_reconnect_count": usbcon_reconnect_val,
        "build": live_build or None,
        "local_meta": local_meta,
        "image_match": img_cmp,
        "fastboot": fastboot,
        "adb": adb,
        "hints": hints,
    }
    if args.json:
        print(json.dumps(info, indent=2, ensure_ascii=False))
    else:
        print(f"Serial:   {serials[0] if serials else 'NONE'}")
        print(f"USB-ECM:  {ecm_addr or 'NONE'} (iface={iface or 'none'})")
        print(f"SSH:      {'OK' if ssh_ok else 'DOWN'} ({user}@{host} via {transport})" if host else "SSH:      DOWN")
        print(f"Wi-Fi:    host={host_ip or 'none'}  pad={pad_wifi_ip or 'unknown'}")
        if live_build:
            b_src = f"{live_build.get('boot', '?')}({live_build.get('slot', '?')})"
            bt_s = f"  booted={live_build['boottime_str']}" if live_build.get("boottime_str") else ""
            print(
                f"Live:     build_id={live_build.get('build_id', 'unknown')}  "
                f"rel={live_build.get('release', '?')}  boot={b_src}  "
                f"built={live_build.get('built', '?')}{bt_s}"
            )
        if local_meta:
            st_tag = str(img_cmp.get("status", "")).upper()
            print(
                f"Local:    build_id={local_meta.get('build_id', 'unknown')}  "
                f"img={Path(str(local_meta.get('bootimg_path', DEFAULT_IMG))).name}  "
                f"[{st_tag}]"
            )
        print(f"Fastboot: {', '.join(fastboot) if fastboot else 'NONE'}")
        print(f"ADB:      {', '.join(adb) if adb else 'NONE'}")
        for h in hints:
            print(f"HINT:     {h}")
    return 0 if (ssh_ok or serials) else 1


def cmd_id(args: argparse.Namespace) -> int:
    user, host, transport = resolve_ssh_target(explicit=args.host, wait_sec=args.wait)
    live_build: dict[str, object] = {}
    via = "none"
    if host:
        live_build = query_live_build_identity_ssh(user, host)
        if live_build:
            via = f"ssh({transport})"

    if not live_build:
        serials = find_serial_ports()
        if serials:
            rc, out, _ = run_capture(
                [sys.executable, str(ROOT / "scripts" / "usb_console.py"),
                 "--port", serials[0], "--wait", "2", "--seconds", "2.0",
                 "--send", "sys id"],
                timeout=8.0,
            )
            for ln in out.splitlines():
                if "[opd-id]" in ln:
                    live_build = parse_build_info(ln.split("[opd-id]", 1)[1].strip())
                    via = f"serial({serials[0]})"
                    break

    local_meta = load_image_meta(args.img) if args.img else load_image_meta(DEFAULT_IMG)
    cmp_res = compare_build_identity(
        live_build,
        local_meta,
        expect_build_id=args.expect_build_id,
        expect_boot=args.expect_boot,
    )
    payload = {
        "via": via,
        "live": live_build or None,
        "local_meta": local_meta,
        "comparison": cmp_res,
    }
    if args.json:
        print(json.dumps(payload, indent=2, ensure_ascii=False))
    else:
        if not live_build:
            print("ERROR: unable to read live build identity over SSH or serial", file=sys.stderr)
        else:
            print(
                f"via={via} build_id={live_build.get('build_id', 'unknown')} "
                f"release={live_build.get('release', '?')} "
                f"boot={live_build.get('boot', '?')} slot={live_build.get('slot', '?')} "
                f"built={live_build.get('built', '?')} status={cmp_res['status']}"
            )
            if cmp_res["status"] == "mismatch":
                for r in cmp_res.get("reasons", []):
                    print(f"MISMATCH: {r}", file=sys.stderr)
    if not live_build:
        return 1
    if cmp_res["status"] == "mismatch":
        return 4
    return 0


def cmd_target(args: argparse.Namespace) -> int:
    user, host, _ = resolve_ssh_target(explicit=args.host, wait_sec=args.wait)
    if not host:
        print("ERROR: no reachable OPD2515 SSH target found", file=sys.stderr)
        return 1
    print(f"{user}@{host}" if args.with_user else host)
    return 0


def cmd_ssh(args: argparse.Namespace) -> int:
    user, host, transport = resolve_ssh_target(explicit=args.host, wait_sec=args.wait)
    if not host:
        print("ERROR: no reachable OPD2515 SSH target found. Run `python3 scripts/pad_connect.py status`.", file=sys.stderr)
        return 1
    if args.verbose:
        print(f"==> ssh {user}@{host} ({transport})", file=sys.stderr)
    remote = list(args.remote_cmd)
    if remote and remote[0] == "--":
        remote = remote[1:]
    cmd = ssh_base_args(user, host, persist=not args.no_persist)
    if args.tty:
        cmd.insert(1, "-t")
    cmd += remote
    return subprocess.call(cmd)


def format_scp_arg(arg: str, user: str, host: str) -> str:
    if arg.startswith("pad:"):
        path = arg[4:]
        if is_ipv6_target(host):
            return f"{user}@[{host}]:{path}"
        return f"{user}@{host}:{path}"
    return arg


def cmd_scp(args: argparse.Namespace) -> int:
    user, host, transport = resolve_ssh_target(explicit=args.host, wait_sec=args.wait)
    if not host:
        print("ERROR: no reachable OPD2515 SSH target found. Run `python3 scripts/pad_connect.py status`.", file=sys.stderr)
        return 1
    if args.verbose:
        print(f"==> scp via {user}@{host} ({transport})", file=sys.stderr)
    cmd = ["scp", "-O"]
    if is_ipv6_target(host):
        cmd.append("-6")
    if args.recursive:
        cmd.append("-r")
    cmd += [
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "LogLevel=ERROR",
        "-o", "ConnectTimeout=5",
        "-o", "ControlMaster=auto",
        "-o", f"ControlPath={ctl_path_for(host)}",
        "-o", "ControlPersist=120",
    ]
    cmd += [format_scp_arg(p, user, host) for p in args.paths]
    return subprocess.call(cmd)


def cmd_recover(args: argparse.Namespace) -> int:
    img = Path(args.img)
    if not img.is_file():
        print(f"ERROR: boot image not found: {img}", file=sys.stderr)
        return 2

    serials = find_serial_ports()
    _, ecm_addr = discover_en1_ssh_target(wait_sec=2.0)
    if serials and ecm_addr and not args.force:
        print(f"OK: USB serial ({serials[0]}) and ECM ({ecm_addr}) are already online.")
        return 0

    user, host, transport = resolve_ssh_target(explicit=args.host, wait_sec=1.0)
    if host and not args.force and not ecm_addr:
        print(f"==> Attempting in-place USB soft-reconnect via {user}@{host} ({transport})...")
        rc, out, err = run_capture(
            ssh_base_args(user, host, persist=False) + ["sysctl -w kern.opd2515_usbcon_reconnect=1"],
            timeout=6.0,
        )
        msg = (out + " " + err).strip()
        if rc == 0:
            _, ecm_addr2 = discover_en1_ssh_target(wait_sec=8.0)
            if find_serial_ports() and ecm_addr2:
                print(f"OK: Soft-reconnect succeeded ({find_serial_ports()[0]}, {ecm_addr2}).")
                return 0
            print("WARN: soft-reconnect returned 0 but USB did not enumerate; falling back to 0-button GBL reboot.")
        else:
            print(f"==> Soft-reconnect unavailable ({msg}); usbcon is in S_FAIL (likely direct UFS boot skipped InitUsbControllerGuid).")

    log_path = ROOT / "out" / "boot-recover-usb.log"
    boot_cmd = [
        "bash", str(ROOT / "scripts" / "boot_and_probe.sh"),
        "--reboot-from-serial",
        "--reboot-from-adb",
    ]
    if host:
        boot_cmd += ["--reboot-from-ssh", f"{user}@{host}"]
    boot_cmd += [
        str(img),
        str(log_path),
        "--step", "wait:usbcon:|\\[usbnet\\]::25",
        "--step", "wait:\\[dpu\\] DIRECT SCANOUT::20",
    ]
    print(f"==> Running: {shlex.join(boot_cmd)}")
    rc = subprocess.call(boot_cmd)
    if rc != 0:
        return rc
    _, ecm_addr3 = discover_en1_ssh_target(wait_sec=12.0)
    print(f"==> Post-boot: serial={find_serial_ports() or 'NONE'}  ecm={ecm_addr3 or 'NONE'}")
    return 0 if (find_serial_ports() and ecm_addr3) else 1


def main() -> int:
    ap = argparse.ArgumentParser(description="Unified OPD2515 connection helper")
    ap.add_argument("--host", default="", help="Override SSH target (e.g. macos@<pad-ip>)")
    ap.add_argument("--wait", type=float, default=3.0, help="Seconds to wait for USB-C ECM discovery (default: 3)")
    ap.add_argument("-v", "--verbose", action="store_true", help="Print selected transport")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_st = sub.add_parser("status", help="Show all OPD2515 channels, live build identity, and diagnostic hints")
    p_st.add_argument("--img", default="", help=f"Compare against this image's .meta.json (default: {DEFAULT_IMG})")
    p_st.add_argument("--json", action="store_true")
    p_st.set_defaults(func=cmd_status)

    p_id = sub.add_parser("id", help="Fast live build_id/boot check against local .meta.json (rc=4 on mismatch)")
    p_id.add_argument("--img", default="", help=f"Image path whose .meta.json to compare against (default: {DEFAULT_IMG})")
    p_id.add_argument("--expect-build-id", default="", help="Require exact live build_id")
    p_id.add_argument("--expect-boot", default="", choices=["", "ramdisk", "esp"], help="Require boot source")
    p_id.add_argument("--json", action="store_true")
    p_id.set_defaults(func=cmd_id)

    p_tgt = sub.add_parser("target", help="Print best SSH target host")
    p_tgt.add_argument("--with-user", action="store_true")
    p_tgt.set_defaults(func=cmd_target)

    p_ssh = sub.add_parser("ssh", help="Open SSH or run remote command over best transport")
    p_ssh.add_argument("-t", "--tty", action="store_true")
    p_ssh.add_argument("--no-persist", action="store_true")
    p_ssh.add_argument("remote_cmd", nargs=argparse.REMAINDER)
    p_ssh.set_defaults(func=cmd_ssh)

    p_scp = sub.add_parser("scp", help="Copy files using `pad:/path` over best transport")
    p_scp.add_argument("-r", "--recursive", action="store_true")
    p_scp.add_argument("paths", nargs="+")
    p_scp.set_defaults(func=cmd_scp)

    p_rec = sub.add_parser("recover", help="Recover USB-C serial + ECM (soft-reconnect or 0-button GBL boot)")
    p_rec.add_argument("--img", default=str(DEFAULT_IMG), help=f"Boot image path (default: {DEFAULT_IMG})")
    p_rec.add_argument("--force", action="store_true", help="Force 0-button GBL reboot even if online")
    p_rec.set_defaults(func=cmd_recover)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    raise SystemExit(main())
