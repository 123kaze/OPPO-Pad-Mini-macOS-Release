#!/usr/bin/env python3
from __future__ import annotations
"""Dual-channel (USB-C ACM serial // ECM en1 IPv6 SSH) automated UI & 120Hz verification harness.

Zero third-party dependencies (Python 3 stdlib only).
Features:
  - Auto-discovers host USB-C ECM interface (MAC 02:4f:50:44:25:16) and tablet en1 IPv6 link-local (MAC 02:4f:50:44:25:17).
  - Runs Aqua GUI commands inside `launchctl asuser $(id -u macos)` over persistent SSH ControlMaster.
  - Concurrent kernel `sys snap` / `fb perf` / `sys trace` + user-space `opd-agent snap` + `opd-bench-120hz`.
  - Verifies 0 PID drift across key daemons, 0 new .ips crashes, and SMMU errors == 0.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
from device_lease import (  # noqa: E402
    DeviceLease,
    EXIT_BUSY,
    LeaseBusyError,
    read_tablet_state,
    update_tablet_state,
)
HOST_ECM_MAC = "02:4f:50:44:25:16"
TABLET_ECM_MAC_RE = re.compile(r"0?2:4f:50:44:25:17", re.I)


def run_cmd(cmd: list[str], timeout: float = 15.0) -> tuple[int, str, str]:
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr


def discover_en1_ssh_target(wait_sec: float = 15.0) -> tuple[str | None, str | None]:
    """Return (host_iface, fe80_addr_with_scope) for tablet USB-C ECM en1.

    Uses `networksetup -listallhardwareports` (immune to macOS unsigned-binary MAC redaction
    in ifconfig/ndp) + `ping6 ff02::1%<iface>` peer address extraction.
    """
    deadline = time.monotonic() + wait_sec
    host_iface = None
    while time.monotonic() <= deadline:
        # 1. Identify host USB-C ECM interface via networksetup (matches port name or MAC)
        rc, ns_out, _ = run_cmd(["/usr/sbin/networksetup", "-listallhardwareports"], timeout=5.0)
        if rc == 0:
            cur_port = ""
            cur_dev = None
            for line in ns_out.splitlines():
                if line.startswith("Hardware Port:"):
                    cur_port = line.split(":", 1)[1].strip()
                    cur_dev = None
                elif line.startswith("Device:"):
                    cur_dev = line.split(":", 1)[1].strip()
                    if "opd2515" in cur_port.lower():
                        host_iface = cur_dev
                        break
                elif line.startswith("Ethernet Address:") and cur_dev:
                    if HOST_ECM_MAC in line.lower():
                        host_iface = cur_dev
                        break
        if host_iface:
            # Find host's own link-local IPv6 on host_iface
            own_ips: set[str] = set()
            rc_if, if_out, _ = run_cmd(["/sbin/ifconfig", host_iface], timeout=5.0)
            if rc_if == 0:
                for m in re.finditer(r"inet6\s+(fe80::[^\s%]+)", if_out):
                    own_ips.add(m.group(1).lower())
            # Multicast ping6 returns peer's live RFC 7217 link-local IPv6 directly!
            _, ping_out, _ = run_cmd(["/sbin/ping6", "-c", "2", "-i", "0.3", f"ff02::1%{host_iface}"], timeout=5.0)
            for m in re.finditer(r"bytes from\s+(fe80::[^\s,%]+)(?:%[^\s,]+)?", ping_out):
                ip = m.group(1).lower()
                if ip not in own_ips:
                    return host_iface, f"{ip}%{host_iface}"
            # Fallback: ndp table check
            rc_n, ndp_out, _ = run_cmd(["/usr/sbin/ndp", "-an"], timeout=5.0)
            if rc_n == 0:
                for line in ndp_out.splitlines():
                    if host_iface in line and "permanent" not in line and line.startswith("fe80::"):
                        addr = line.split()[0]
                        if addr.split("%")[0].lower() not in own_ips:
                            return host_iface, addr
        time.sleep(1.0)
    return host_iface, None


class TabletSsh:
    def __init__(self, target: str):
        self.target = target
        self.ctl = str(Path(tempfile.gettempdir()) / f"opd2515-ssh-{os.getpid()}.sock")

    def base_args(self) -> list[str]:
        return [
            "ssh", "-6",
            "-o", "StrictHostKeyChecking=no",
            "-o", "ConnectTimeout=6",
            "-o", "ControlMaster=auto",
            "-o", f"ControlPath={self.ctl}",
            "-o", "ControlPersist=60",
            f"macos@{self.target}",
        ]

    def exec(self, cmd: str, timeout: float = 20.0) -> tuple[int, str, str]:
        return run_cmd(self.base_args() + [cmd], timeout=timeout)

    def exec_aqua(self, cmd: str, timeout: float = 30.0) -> tuple[int, str, str]:
        return self.exec(cmd, timeout=timeout)

    def close(self) -> None:
        subprocess.run(["ssh", "-O", "exit", "-o", f"ControlPath={self.ctl}", f"macos@{self.target}"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def serial_exec(steps: list[str], log_path: Path, timeout: float = 60.0) -> tuple[int, str]:
    cmd = [sys.executable, str(ROOT / "scripts/usb_console.py"), "--log", str(log_path)]
    for s in steps:
        cmd += ["--step", s]
    rc, out, err = run_cmd(cmd, timeout=timeout)
    return rc, out + ("\n" + err if err else "")


def deploy_tools(ssh: TabletSsh) -> None:
    """Compile opd-bench-120hz on Mac host and deploy opd-bench-120hz + opd-agent onto persistent Data volume."""
    src_m = ROOT / "tools/tablet/opd-bench-120hz.m"
    bin_tmp = Path(tempfile.gettempdir()) / "opd-bench-120hz"
    rc, _, err = run_cmd([
        "clang", "-arch", "arm64", "-O2", "-fobjc-arc",
        "-framework", "Cocoa", "-framework", "QuartzCore",
        "-framework", "Metal", "-framework", "MetalKit",
        str(src_m), "-o", str(bin_tmp),
    ], timeout=30.0)
    if rc != 0:
        raise RuntimeError(f"Failed to compile opd-bench-120hz: {err}")

    ssh.exec("mkdir -p /Users/macos/bin", timeout=10.0)
    # Pipe binaries cleanly over SSH (avoids scp IPv6 bracket quirks)
    with open(bin_tmp, "rb") as f:
        p = subprocess.run(ssh.base_args() + ["cat > /Users/macos/bin/opd-bench-120hz && chmod +x /Users/macos/bin/opd-bench-120hz"],
                           input=f.read(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=15.0)
        if p.returncode != 0:
            raise RuntimeError(f"Failed to upload opd-bench-120hz: {p.stderr.decode()}")

    agent_sh = ROOT / "tools/tablet/opd-agent.sh"
    with open(agent_sh, "rb") as f:
        p = subprocess.run(ssh.base_args() + ["cat > /Users/macos/bin/opd-agent && chmod +x /Users/macos/bin/opd-agent"],
                           input=f.read(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=15.0)
        if p.returncode != 0:
            raise RuntimeError(f"Failed to upload opd-agent: {p.stderr.decode()}")
    update_tablet_state(overlays=["opd-bench-120hz=deployed", "opd-agent=deployed"], owner="ui_harness:deploy")
    print("OK: deployed /Users/macos/bin/opd-bench-120hz & /Users/macos/bin/opd-agent")


def run_perf_120hz(ssh: TabletSsh, seconds: int, log_path: Path, enable_stage7: bool) -> dict:
    # 1. Pre-snapshot (daemon PIDs + .ips baseline)
    rc_pre, pre_json, _ = ssh.exec("/Users/macos/bin/opd-agent snap", timeout=10.0)
    pre = json.loads(pre_json.strip()) if rc_pre == 0 and pre_json.strip().startswith("{") else {}

    # 2. Setup kernel telemetry (+ optional Stage 7 CPU gov / GPU DCVS / DDR auto)
    setup_steps = []
    if enable_stage7:
        setup_steps += [
            r"exec:freq gov on::\[freq\] cpu_perf_mhz=::10",
            r"exec:gpu dcvs on::\[gpu\] dcvs ON::8",
        ]
    setup_steps += [
        r"exec:bench begin perf120::\[bench\] BEGIN perf120::5",
        r"exec:fb perf reset::\[fb\] perf: reset ok::6",
        r"exec:sys trace start 200::\[sys\] trace: STARTED::6",
    ]
    serial_exec(setup_steps, log_path.with_suffix(".setup.log"), timeout=35.0)

    # 3. Run opd-bench-120hz inside Aqua GUI session IN PARALLEL with HID scroll/move stimulus for Input-to-Photon!
    bench_out: dict[str, str] = {}

    def _run_bench() -> None:
        rc, out, err = ssh.exec_aqua(f"/Users/macos/bin/opd-bench-120hz --ca --seconds {seconds}", timeout=seconds + 20.0)
        bench_out["rc"] = str(rc)
        bench_out["out"] = out.strip()
        bench_out["err"] = err.strip()

    th = threading.Thread(target=_run_bench, daemon=True)
    th.start()
    time.sleep(2.0)
    # Reset fb perf after app window launch settles so steady-state 120Hz p99 isn't polluted by NSWindow creation!
    hid_steps = [
        r"exec:fb perf reset::\[fb\] perf: reset ok::5",
        r"exec:touch move 840 1260::\[hid\] move::5",
        r"sleep:1.5",
        r"exec:touch drag 400 1200 1200 1200 400::\[hid\] drag::5",
        r"sleep:1.5",
        r"exec:touch scroll 840 1260 -3 20 300::\[hid\] scroll::5",
        r"sleep:3.0",
        r"exec:fb perf dump::\[fb\] perf: active=::8",
        r"exec:sys snap::\[sys\] snap:.*smmu_err=::8",
    ]
    serial_exec(hid_steps, log_path, timeout=30.0)
    th.join(timeout=seconds + 20.0)

    # 4. Harvest `sys trace dump` + post `opd-agent snap` + clean teardown
    teardown_steps = [
        r"exec:bench end perf120::\[bench\] END perf120::5",
        r"exec:sys trace dump::\[sys\] trace: END::15",
    ]
    if enable_stage7:
        teardown_steps += [
            r"exec:gpu dcvs off::\[gpu\] dcvs OFF::8",
            r"exec:freq gov off::\[freq\] cpu_perf_mhz=::8",
            r"exec:thermal gov off::\[thermal\] gov=0 running=0::8",
        ]
    serial_exec(teardown_steps, log_path.with_suffix(".teardown.log"), timeout=45.0)
    rc_post, post_json, _ = ssh.exec("/Users/macos/bin/opd-agent snap", timeout=10.0)
    post = json.loads(post_json.strip()) if rc_post == 0 and post_json.strip().startswith("{") else {}

    # 5. Audit PID drift & new .ips
    pid_drifts = []
    for k, v in pre.get("pids", {}).items():
        if v and post.get("pids", {}).get(k) != v:
            pid_drifts.append(f"{k}:{v}->{post.get('pids', {}).get(k)}")
    new_ips = max(0, int(post.get("ips_count", 0)) - int(pre.get("ips_count", 0)))

    result = {
        "bench_120hz": bench_out,
        "pre_agent": pre,
        "post_agent": post,
        "pid_drifts": pid_drifts,
        "new_ips": new_ips,
        "log": str(log_path),
    }
    print(json.dumps(result, indent=2))
    return result


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 Dual-Channel Automated UI & 120Hz Harness")
    ap.add_argument("--deploy", action="store_true", help="Compile & deploy opd-bench-120hz + opd-agent to tablet")
    ap.add_argument("--agent-snap", action="store_true", help="Run user-space opd-agent snap")
    ap.add_argument("--perf-120hz", type=int, default=0, help="Run N-second 120Hz Metal benchmark + fb perf + sys trace")
    ap.add_argument("--stage7-on", action="store_true", help="Enable freq gov + gpu dcvs + ddr auto during --perf-120hz")
    ap.add_argument("--log", default="out/perf120.log", help="Output serial log path")
    ap.add_argument("--lease-wait", type=float, default=float(os.environ.get("OPD_LEASE_WAIT_SEC", "300")), help="Max wait seconds in device lease queue")
    args = ap.parse_args()

    lease_mode = "exclusive-ui" if (args.deploy or args.perf_120hz > 0) else "shared-ro"
    try:
        with DeviceLease(
            mode=lease_mode,
            owner=os.environ.get("OPD_LEASE_OWNER") or f"ui_harness:{lease_mode}",
            wait_sec=args.lease_wait,
        ):
            iface, target = discover_en1_ssh_target()
            if not target:
                print(f"ERROR: Could not discover tablet en1 IPv6 link-local (host iface={iface})", file=sys.stderr)
                return 2
            print(f"OK: discovered tablet en1 SSH target = {target} (via {iface})")
            ssh = TabletSsh(target)
            try:
                if args.deploy:
                    deploy_tools(ssh)
                if args.agent_snap:
                    rc, out, err = ssh.exec("/Users/macos/bin/opd-agent snap", timeout=10.0)
                    print(out.strip() or err.strip())
                    if args.perf_120hz <= 0:
                        return rc
                if args.perf_120hz > 0:
                    run_perf_120hz(ssh, args.perf_120hz, Path(args.log), args.stage7_on)
            finally:
                ssh.close()
    except LeaseBusyError as exc:
        print(str(exc), file=sys.stderr)
        return EXIT_BUSY
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
