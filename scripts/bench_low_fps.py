#!/usr/bin/env python3
"""OPD2515 Automated Low-FPS / Jank Benchmark & Full-Stack Root-Cause Bisector.

Dual-channel architecture (USB-C ACM serial // ECM en1 IPv6 SSH, Python 3 stdlib only):
  - Single persistent USB-C CDC-ACM serial session (zero DTR bounce) for kernel telemetry:
      fb perf, fb stats (fwaits/fsum/f8ms/fmax/maps/cpuBgra), gpu status/dcvs/ifpc,
      s6 freq, s6 thermal gov, s6 pm idle, sys snap, sys trace (100 ms time-series).
  - Persistent USB-C ECM en1 IPv6 SSH ControlMaster for Aqua GUI workloads (opd-jank-bench),
      real macOS desktop HID interaction, NATIVE_METAL_TIMING=1, and top CPU attribution.

Supports:
  - Daily-use scenario suite: metal_light, ca_motion, glass_blur, scroll_list,
    burst_sparse, gpu_shader_load (9 & 35 taps), real_desktop_drag.
  - Live zero-reboot A/B root-cause matrix (--ab-matrix):
      stock_stage7 vs no_ifpc_no_c4 vs pinned_mid vs pinned_max (3.8GHz + 1225MHz GPU)
    Cleanly separates hardware performance ceiling vs DVFS/IFPC/C4 vs driver/sync bugs.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import select
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
from ui_harness import TabletSsh, discover_en1_ssh_target  # noqa: E402
from usb_console import find_port, open_serial  # noqa: E402


class PersistentSerial:
    """Single-open CDC-ACM serial console session with regex command/wait helpers."""

    def __init__(self, port: str | None = None, log_path: Path | None = None):
        self.port = find_port(port)
        if not self.port:
            raise RuntimeError("No /dev/cu.usbmodem* serial port found")
        self.fd = open_serial(self.port)
        self.log_f = open(log_path, "wb") if log_path else None
        self.drain(0.25)

    def close(self) -> None:
        if self.fd >= 0:
            os.close(self.fd)
            self.fd = -1
        if self.log_f:
            self.log_f.close()
            self.log_f = None

    def drain(self, sec: float = 0.15) -> str:
        out = bytearray()
        deadline = time.monotonic() + sec
        while time.monotonic() < deadline:
            r, _, _ = select.select([self.fd], [], [], 0.03)
            if self.fd in r:
                try:
                    data = os.read(self.fd, 8192)
                except OSError:
                    break
                if data:
                    out.extend(data)
                    if self.log_f:
                        self.log_f.write(data)
        if self.log_f:
            self.log_f.flush()
        return out.decode("utf-8", errors="replace")

    def cmd(self, text: str, expect: str | None = None, timeout: float = 6.0, settle: float = 0.08) -> str:
        self.drain(0.05)
        os.write(self.fd, (text + "\n").encode("ascii"))
        buf = bytearray()
        rx = re.compile(expect) if expect else None
        deadline = time.monotonic() + timeout
        matched_at: float | None = None
        while time.monotonic() < deadline:
            wait = 0.03 if matched_at is not None else min(0.08, max(0.01, deadline - time.monotonic()))
            r, _, _ = select.select([self.fd], [], [], wait)
            if self.fd in r:
                try:
                    data = os.read(self.fd, 8192)
                except OSError:
                    break
                if data:
                    buf.extend(data)
                    if self.log_f:
                        self.log_f.write(data)
            decoded = buf.decode("utf-8", errors="replace")
            if "[s6] worker busy" in decoded and matched_at is None:
                time.sleep(0.2)
                buf.clear()
                os.write(self.fd, (text + "\n").encode("ascii"))
                continue
            if rx and matched_at is None and rx.search(decoded):
                matched_at = time.monotonic()
            if matched_at is not None and (time.monotonic() - matched_at) >= settle:
                break
        if self.log_f:
            self.log_f.flush()
        return buf.decode("utf-8", errors="replace")


def parse_kv_line(text: str, prefix: str) -> dict[str, str]:
    for line in reversed(text.splitlines()):
        s = line.strip()
        if prefix in s:
            s = s[s.index(prefix) + len(prefix):]
            return dict(re.findall(r"([A-Za-z0-9_]+)=([^\s]+)", s))
    return {}


def parse_int(d: dict[str, str], k: str, default: int = 0) -> int:
    v = d.get(k, "")
    m = re.match(r"-?\d+", v)
    return int(m.group(0)) if m else default


def parse_float(d: dict[str, str], k: str, default: float = 0.0) -> float:
    v = d.get(k, "")
    m = re.match(r"-?\d+(?:\.\d+)?", v)
    return float(m.group(0)) if m else default


def parse_fb_stats(text: str) -> dict[str, int]:
    res: dict[str, int] = {}
    m_fmt = re.search(
        r"\[fb\] formats:\s+bgra=(\d+)\s+cmp=(\d+)\s+half=(\d+)\s+rej=(\d+)\([^)]*\)\s+direct=(\d+)"
        r"\s+gpuBgra=(\d+)\s+gpuHalf=(\d+)\s+cpuBgra=(\d+)\s+cpuHalf=(\d+)",
        text,
    )
    if m_fmt:
        keys = ("bgra", "cmp", "half", "rej", "direct", "gpuBgra", "gpuHalf", "cpuBgra", "cpuHalf")
        for k, v in zip(keys, m_fmt.groups()):
            res[k] = int(v)
    m_dir = re.search(
        r"\[fb\] direct:\s+flips=(\d+)\s+maps=(\d+)\s+mapErr=(\d+)\s+latch50=(\d+)\s+lMax=(\d+)us"
        r"\s+fwaits=(\d+)\s+fsum=(\d+)us\s+fmax=(\d+)us\s+f250ms=(\d+)\s+f8ms=(\d+)",
        text,
    )
    if m_dir:
        keys = ("flips", "maps", "mapErr", "latch50", "lMax_us", "fwaits", "fsum_us", "fmax_us", "f250ms", "f8ms")
        for k, v in zip(keys, m_dir.groups()):
            res[k] = int(v)
    m_sw = re.search(r"\[fb\] swapstat:.*?\bbusy=(\d+).*?\bfwait=(\d+).*?\bmaxQ=(\d+)", text)
    if m_sw:
        res["sw_busy"] = int(m_sw.group(1))
        res["sw_fwait"] = int(m_sw.group(2))
        res["sw_maxQ"] = int(m_sw.group(3))
    return res


def parse_fb_perf(text: str) -> dict[str, Any]:
    kv = parse_kv_line(text, "[fb] perf:")
    if not kv:
        return {}
    return {
        "win_ms": parse_int(kv, "win"),
        "flips": parse_int(kv, "flips"),
        "distinct": parse_int(kv, "distinct"),
        "distinct_fps": parse_float(kv, "distinct_fps"),
        "fps": parse_float(kv, "fps"),
        "frame_p50_ms": parse_float(kv, "frame_p50_ms"),
        "frame_p95_ms": parse_float(kv, "frame_p95_ms"),
        "fps_p99_ms": parse_float(kv, "fps_p99_ms"),
        "idle_gaps": parse_int(kv, "idle_gaps"),
        "jank12ms": parse_int(kv, "jank12ms"),
        "jank16ms": parse_int(kv, "jank16ms"),
        "lag_late": parse_int(kv, "lag_late"),
        "fence_max_us": parse_int(kv, "fence_max_us"),
        "latch_max_us": parse_int(kv, "latch_max_us"),
        "in2photon_p95_ms": parse_float(kv, "in2photon_p95_ms"),
        "scan_ovl": parse_int(kv, "scan_ovl"),
        "drop": parse_int(kv, "drop"),
    }


def parse_gpu_bundle(ser: PersistentSerial) -> dict[str, int]:
    t1 = ser.cmd("gpu status", r"\[gpu\] rptr=", timeout=4.0)
    t2 = ser.cmd("gpu dcvs status", r"\[gpu\] dcvs=", timeout=4.0)
    t3 = ser.cmd("gpu ifpc status", r"\[gpu\] ifpc ", timeout=4.0)
    kv1 = parse_kv_line(t1, "[gpu] up=")
    kv1_full = dict(re.findall(r"([A-Za-z0-9_]+)=([^\s]+)", t1))
    kv2 = parse_kv_line(t2, "[gpu]")
    kv3 = parse_kv_line(t3, "[gpu]")
    out = {
        "gpu_mhz": parse_int(kv1_full, "gpu_mhz"),
        "opp": parse_int(kv1_full, "opp"),
        "gx": parse_int(kv1_full, "gx"),
        "busy_pct": parse_int(kv1_full, "busy_pct"),
        "issued": parse_int(kv1_full, "issued"),
        "retired": parse_int(kv1_full, "retired"),
        "irqs": parse_int(kv1_full, "irqs"),
        "lost": parse_int(kv1_full, "lost"),
        "dwake": parse_int(kv1_full, "dwake"),
        "dcvs_on": parse_int(kv2, "dcvs"),
        "dcvs_changes": parse_int(kv2, "changes"),
        "dcvs_tcap": parse_int(kv2, "tcap"),
        "ifpc_on": parse_int(kv3, "on"),
        "ifpc_collapses": parse_int(kv3, "collapses"),
        "ifpc_wakeups": parse_int(kv3, "wakeups"),
        "ifpc_pct": parse_int(kv3, "ifpc_pct"),
    }
    return out


def parse_sys_trace(text: str) -> dict[str, Any]:
    rows = []
    for line in text.splitlines():
        m = re.match(
            r"^\s*\[sys\]\s+T\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(-?\d+\.\d+)\s+(-?\d+)\s+(\d+)\s+(\d+)",
            line,
        )
        if m:
            rows.append({
                "ms": int(m.group(1)),
                "perf_mhz": int(m.group(2)),
                "prime_mhz": int(m.group(3)),
                "gpu_mhz": int(m.group(4)),
                "gpu_busy": int(m.group(5)),
                "tsens_c": float(m.group(6)),
                "bat_ma": int(m.group(7)),
                "ddr_k": int(m.group(8)),
                "flips": int(m.group(9)),
            })
    if not rows:
        return {"samples": 0}

    def stats(key: str) -> dict[str, float]:
        vals = [r[key] for r in rows]
        return {"min": min(vals), "avg": round(sum(vals) / len(vals), 1), "max": max(vals)}

    # Per-window flip rates (exclude 0-ms delta)
    win_fps = []
    for a, b in zip(rows, rows[1:]):
        dms = b["ms"] - a["ms"]
        if dms > 0:
            win_fps.append(round((b["flips"] - a["flips"]) * 1000.0 / dms, 1))
    return {
        "samples": len(rows),
        "perf_mhz": stats("perf_mhz"),
        "prime_mhz": stats("prime_mhz"),
        "gpu_mhz": stats("gpu_mhz"),
        "gpu_busy_pct": stats("gpu_busy"),
        "tsens_c": stats("tsens_c"),
        "win_fps_min": min(win_fps) if win_fps else 0.0,
        "win_fps_avg": round(sum(win_fps) / len(win_fps), 1) if win_fps else 0.0,
        "win_fps_max": max(win_fps) if win_fps else 0.0,
    }


def deploy_jank_bench(ssh: TabletSsh) -> None:
    src = ROOT / "tools/tablet/opd-jank-bench.m"
    bin_tmp = Path(tempfile.gettempdir()) / "opd-jank-bench"
    cmd = [
        "clang", "-arch", "arm64", "-O2", "-fobjc-arc",
        "-framework", "Cocoa", "-framework", "QuartzCore", "-framework", "Metal",
        str(src), "-o", str(bin_tmp),
    ]
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=30)
    if p.returncode != 0:
        raise RuntimeError(f"Failed to compile opd-jank-bench.m:\n{p.stderr}")
    ssh.exec("mkdir -p /Users/macos/bin", timeout=10)
    with open(bin_tmp, "rb") as f:
        up = subprocess.run(
            ssh.base_args() + ["cat > /Users/macos/bin/opd-jank-bench && chmod +x /Users/macos/bin/opd-jank-bench"],
            input=f.read(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20,
        )
        if up.returncode != 0:
            raise RuntimeError(f"Failed to upload opd-jank-bench: {up.stderr.decode()}")
    print("OK: compiled & deployed /Users/macos/bin/opd-jank-bench", flush=True)


def set_hw_profile(ser: PersistentSerial, profile: str) -> str:
    """Apply live hardware/governor profile (zero reboot)."""
    if profile == "stock_stage7":
        ser.cmd("s6 thermal gov on", r"\[thermal\]", timeout=5)
        ser.cmd("s6 freq gov on", r"\[freq\]", timeout=5)
        ser.cmd("gpu dcvs on", r"\[gpu\]", timeout=5)
        ser.cmd("gpu ifpc on", r"\[gpu\]", timeout=5)
        ser.cmd("s6 pm idle c4", r"\[pm\]", timeout=5)
    elif profile == "no_ifpc_no_c4":
        ser.cmd("s6 thermal gov on", r"\[thermal\]", timeout=5)
        ser.cmd("s6 freq gov on", r"\[freq\]", timeout=5)
        ser.cmd("gpu dcvs on", r"\[gpu\]", timeout=5)
        ser.cmd("gpu ifpc off", r"\[gpu\]", timeout=5)
        ser.cmd("s6 pm idle wfi", r"\[pm\]", timeout=5)
    elif profile == "pinned_mid":
        ser.cmd("s6 thermal gov off", r"\[thermal\]", timeout=5)
        ser.cmd("s6 freq gov off", r"\[freq\]", timeout=5)
        ser.cmd("s6 freq set 0 10", r"\[freq\]", timeout=5)   # 1651 MHz Perf
        ser.cmd("s6 freq set 1 9", r"\[freq\]", timeout=5)    # 1651 MHz Prime
        ser.cmd("gpu ifpc off", r"\[gpu\]", timeout=5)
        ser.cmd("gpu dcvs off", r"\[gpu\]", timeout=5)
        ser.cmd("gpu opp 5", r"\[gpu\]", timeout=5)           # 589 MHz GPU
        ser.cmd("s6 pm idle wfi", r"\[pm\]", timeout=5)
    elif profile == "pinned_max":
        ser.cmd("s6 thermal gov off", r"\[thermal\]", timeout=5)
        ser.cmd("s6 freq gov off", r"\[freq\]", timeout=5)
        ser.cmd("s6 freq set 0 23", r"\[freq\]", timeout=5)   # 3321 MHz Perf
        ser.cmd("s6 freq set 1 20", r"\[freq\]", timeout=5)   # 3436 MHz Prime sustained
        ser.cmd("gpu ifpc off", r"\[gpu\]", timeout=5)
        ser.cmd("gpu dcvs off", r"\[gpu\]", timeout=5)
        ser.cmd("gpu opp 17", r"\[gpu\]", timeout=5)          # 1225 MHz GPU
        ser.cmd("s6 pm idle wfi", r"\[pm\]", timeout=5)
    else:
        raise ValueError(f"Unknown profile: {profile}")
    time.sleep(0.3)
    return ser.cmd("sys snap", r"\[sys\] snap:", timeout=5).strip()


def run_one_scenario(
    ser: PersistentSerial,
    ssh: TabletSsh,
    scenario: str,
    seconds: int,
    shader_taps: int = 9,
    metal_timing: bool = False,
    profile_name: str = "stock_stage7",
) -> dict[str, Any]:
    label = f"{scenario}" + (f"_t{shader_taps}" if scenario == "gpu_shader_load" else "")
    print(f"\n>>> [{profile_name}] Running scenario: {label} ({seconds}s) ...", flush=True)

    # Pre-snapshots
    pre_fb = parse_fb_stats(ser.cmd("fb stats", r"\[fb\] direct:", timeout=5))
    pre_gpu = parse_gpu_bundle(ser)
    pre_therm = ser.cmd("s6 thermal gov", r"\[thermal\] gov=", timeout=4).strip()

    # Start kernel perf histogram + 100 ms silent time-series trace
    ser.cmd("fb perf reset", r"\[fb\] perf: reset ok", timeout=4)
    ser.cmd("sys trace start 100", r"\[sys\] trace: STARTED", timeout=4)

    app_json: dict[str, Any] = {}
    metal_lines: list[str] = []
    app_err = ""

    if scenario == "real_desktop_drag":
        # Open real System Settings Wi-Fi / General pane and scroll + drag via real kernel HID
        ssh.exec('open "x-apple.systempreferences:com.apple.SystemSettings.GeneralExtension" || true', timeout=10)
        time.sleep(1.2)
        ser.cmd("fb perf reset", r"\[fb\] perf: reset ok", timeout=4)
        # Perform repeated smooth HID drags & scrolls across screen
        end_t = time.monotonic() + seconds
        while time.monotonic() < end_t:
            ser.cmd("touch scroll 840 1260 -6 18 450", r"\[hid\] scroll", timeout=4)
            ser.cmd("touch scroll 840 1260 6 18 450", r"\[hid\] scroll", timeout=4)
            ser.cmd("touch drag 350 900 1300 1500 500", r"\[hid\] drag", timeout=4)
    else:
        env_prefix = "NATIVE_METAL_TIMING=1 " if metal_timing else ""
        taps_arg = f" --shader-taps {shader_taps}" if scenario == "gpu_shader_load" else ""
        remote_cmd = f"{env_prefix}/Users/macos/bin/opd-jank-bench --scenario {scenario} --seconds {seconds}{taps_arg} 2>&1"

        res_box: dict[str, Any] = {}

        def _worker() -> None:
            rc, out, err = ssh.exec(remote_cmd, timeout=seconds + 25)
            res_box["rc"] = rc
            res_box["out"] = out
            res_box["err"] = err

        th = threading.Thread(target=_worker, daemon=True)
        th.start()
        # Wait 0.6s for window open + warmup, then reset fb perf so steady-state kernel histogram aligns cleanly
        if scenario != "burst_sparse":
            time.sleep(0.6)
            ser.cmd("fb perf reset", r"\[fb\] perf: reset ok", timeout=4)
            pre_fb = parse_fb_stats(ser.cmd("fb stats", r"\[fb\] direct:", timeout=5))
            pre_gpu = parse_gpu_bundle(ser)
        # Inject one light HID pointer move mid-run for Input-to-Photon measurement (non-intrusive for burst_sparse)
        if scenario in ("ca_motion", "glass_blur", "scroll_list"):
            time.sleep(min(2.0, seconds * 0.3))
            ser.cmd("touch move 840 1260", r"\[hid\] move", timeout=4)
        th.join(timeout=seconds + 30)

        out_str = res_box.get("out", "")
        app_err = res_box.get("err", "")
        for line in out_str.splitlines():
            if "[opd-jank-bench] JSON " in line:
                jstr = line.split("[opd-jank-bench] JSON ", 1)[1].strip()
                try:
                    app_json = json.loads(jstr)
                except json.JSONDecodeError:
                    app_err += f"\nJSON parse err: {jstr[:120]}"
            elif any(k in line for k in ("T pipeline", "T compile", "T submit", "T library", "gpu_ms", "encode_ms", "wait", "metal")):
                metal_lines.append(line.strip())

    # Immediately dump kernel telemetry before anything cools/settles
    fb_perf_raw = ser.cmd("fb perf dump", r"\[fb\] perf:", timeout=5)
    post_fb = parse_fb_stats(ser.cmd("fb stats", r"\[fb\] direct:", timeout=5))
    post_gpu = parse_gpu_bundle(ser)
    sys_snap_raw = ser.cmd("sys snap", r"\[sys\] snap:", timeout=5)
    post_therm = ser.cmd("s6 thermal gov", r"\[thermal\] gov=", timeout=4).strip()
    trace_raw = ser.cmd("sys trace dump", r"\[sys\] trace: END", timeout=12)

    # Top processes snapshot
    _, top_out, _ = ssh.exec("ps -Arcwwwxo pid=,pcpu=,comm= | head -n 6", timeout=8)
    top_procs = [ln.strip() for ln in top_out.splitlines() if ln.strip()]

    fb_perf = parse_fb_perf(fb_perf_raw)
    trace = parse_sys_trace(trace_raw)

    d_flips = post_fb.get("flips", 0) - pre_fb.get("flips", 0)
    d_fwaits = post_fb.get("fwaits", 0) - pre_fb.get("fwaits", 0)
    d_fsum_us = post_fb.get("fsum_us", 0) - pre_fb.get("fsum_us", 0)
    d_f8ms = post_fb.get("f8ms", 0) - pre_fb.get("f8ms", 0)
    d_maps = post_fb.get("maps", 0) - pre_fb.get("maps", 0)
    d_cpu_bgra = post_fb.get("cpuBgra", 0) - pre_fb.get("cpuBgra", 0)
    d_half = post_fb.get("half", 0) - pre_fb.get("half", 0)
    d_issued = post_gpu.get("issued", 0) - pre_gpu.get("issued", 0)
    d_retired = post_gpu.get("retired", 0) - pre_gpu.get("retired", 0)
    d_dwake = post_gpu.get("dwake", 0) - pre_gpu.get("dwake", 0)
    d_dcvs_chg = post_gpu.get("dcvs_changes", 0) - pre_gpu.get("dcvs_changes", 0)
    d_ifpc_col = post_gpu.get("ifpc_collapses", 0) - pre_gpu.get("ifpc_collapses", 0)
    d_ifpc_wak = post_gpu.get("ifpc_wakeups", 0) - pre_gpu.get("ifpc_wakeups", 0)

    avg_fwait_ms = round((d_fsum_us / d_fwaits) / 1000.0, 2) if d_fwaits > 0 else 0.0
    fwait_pct = round(100.0 * d_fwaits / d_flips, 1) if d_flips > 0 else 0.0

    entry = {
        "profile": profile_name,
        "label": label,
        "scenario": scenario,
        "app": app_json,
        "app_err": app_err.strip(),
        "metal_timing_lines": metal_lines[:25],
        "fb_perf": fb_perf,
        "fb_delta": {
            "flips": d_flips,
            "fwaits": d_fwaits,
            "fwait_pct": fwait_pct,
            "avg_fwait_ms": avg_fwait_ms,
            "f8ms": d_f8ms,
            "maps": d_maps,
            "cpuBgra": d_cpu_bgra,
            "half": d_half,
        },
        "gpu_delta": {
            "issued": d_issued,
            "retired": d_retired,
            "dwake": d_dwake,
            "dcvs_changes": d_dcvs_chg,
            "ifpc_collapses": d_ifpc_col,
            "ifpc_wakeups": d_ifpc_wak,
            "end_gpu_mhz": post_gpu.get("gpu_mhz", 0),
            "end_ifpc_pct": post_gpu.get("ifpc_pct", 0),
        },
        "trace": trace,
        "thermal_pre": pre_therm,
        "thermal_post": post_therm,
        "sys_snap": sys_snap_raw.strip(),
        "top_procs": top_procs,
    }

    # Print immediate compact line
    a_fps = app_json.get("avg_fps", 0.0)
    low1 = app_json.get("low1_fps", 0.0)
    low01 = app_json.get("low01_fps", 0.0)
    p99 = app_json.get("p99_ms", 0.0)
    mx = app_json.get("max_ms", 0.0)
    k_fps = fb_perf.get("distinct_fps", 0.0)
    k_p99 = fb_perf.get("fps_p99_ms", 0.0)
    k_fmax = fb_perf.get("fence_max_us", 0) / 1000.0
    g_mhz = trace.get("gpu_mhz", {}).get("avg", 0)
    g_busy = trace.get("gpu_busy_pct", {}).get("avg", 0)
    c_perf = trace.get("perf_mhz", {}).get("avg", 0)
    print(
        f"    App: avg={a_fps:.1f} 1%low={low1:.1f} 0.1%low={low01:.1f} p99={p99:.2f}ms max={mx:.2f}ms | "
        f"Kern: dfps={k_fps:.1f} p99={k_p99:.2f}ms fwait={d_fwaits}/{d_flips}({fwait_pct}%) avg={avg_fwait_ms:.2f}ms f8ms={d_f8ms} fmax={k_fmax:.1f}ms dwake={d_dwake} | "
        f"HW: gpu={g_mhz:.0f}MHz({g_busy:.0f}%) perf={c_perf:.0f}MHz iss={d_issued} dcvs_chg={d_dcvs_chg} ifpc_w={d_ifpc_wak}",
        flush=True,
    )
    return entry


def write_markdown_report(results: list[dict[str, Any]], out_md: Path) -> None:
    lines = [
        f"# OPD2515 Automated Low-FPS & Root-Cause Attribution Report",
        f"",
        f"- Generated: `{datetime.now().isoformat(timespec='seconds')}`",
        f"- Runs: `{len(results)}`",
        f"",
        "## 1. Frame Rate & Low-FPS Summary",
        "",
        "| Profile | Scenario | App Avg FPS | 1% Low FPS | 0.1% Low FPS | App P99 / Max (ms) | Kern Distinct FPS | Kern P99 (ms) | Fence Waits (avg / f8ms / max) | GPU MHz (busy%) | Perf / Prime MHz | DCVS chg / IFPC wake |",
        "|---|---|---:|---:|---:|---:|---:|---:|---|---:|---:|---:|",
    ]
    for r in results:
        a = r.get("app", {})
        fp = r.get("fb_perf", {})
        fd = r.get("fb_delta", {})
        gd = r.get("gpu_delta", {})
        tr = r.get("trace", {})
        gm = tr.get("gpu_mhz", {})
        gb = tr.get("gpu_busy_pct", {})
        cp = tr.get("perf_mhz", {})
        cr = tr.get("prime_mhz", {})
        fmax_ms = fp.get("fence_max_us", 0) / 1000.0
        lines.append(
            f"| `{r['profile']}` | `{r['label']}` | {a.get('avg_fps', 0):.1f} | **{a.get('low1_fps', 0):.1f}** | "
            f"{a.get('low01_fps', 0):.1f} | {a.get('p99_ms', 0):.2f} / {a.get('max_ms', 0):.2f} | "
            f"{fp.get('distinct_fps', 0):.1f} | {fp.get('fps_p99_ms', 0):.2f} | "
            f"{fd.get('fwaits', 0)}/{fd.get('flips', 0)} ({fd.get('fwait_pct', 0)}%, {fd.get('avg_fwait_ms', 0):.2f}ms, f8={fd.get('f8ms', 0)}, max={fmax_ms:.1f}ms) | "
            f"{gm.get('avg', 0):.0f} ({gb.get('avg', 0):.0f}%) | {cp.get('avg', 0):.0f} / {cr.get('avg', 0):.0f} | "
            f"{gd.get('dcvs_changes', 0)} / {gd.get('ifpc_wakeups', 0)} |"
        )

    lines += [
        "",
        "## 2. Pipeline Stage Breakdown (App Metal / CA / Wakeup)",
        "",
        "| Profile | Scenario | DrawWait P95/Max | Encode P95/Max | Commit P95/Max | CB Wall P95/Max | GPU Exec P95/Max | Wake F1/F2/F3 P95 (ms) | Jank >12 / >16.7 / >33ms |",
        "|---|---|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for r in results:
        a = r.get("app", {})
        if not a:
            continue
        lines.append(
            f"| `{r['profile']}` | `{r['label']}` | "
            f"{a.get('draw_wait_p95_ms', 0):.2f}/{a.get('draw_wait_max_ms', 0):.2f} | "
            f"{a.get('encode_p95_ms', 0):.2f}/{a.get('encode_max_ms', 0):.2f} | "
            f"{a.get('commit_p95_ms', 0):.2f}/{a.get('commit_max_ms', 0):.2f} | "
            f"{a.get('cb_wall_p95_ms', 0):.2f}/{a.get('cb_wall_max_ms', 0):.2f} | "
            f"{a.get('gpu_exec_p95_ms', 0):.2f}/{a.get('gpu_exec_max_ms', 0):.2f} | "
            f"{a.get('wake_f1_p95_ms', 0):.1f} / {a.get('wake_f2_p95_ms', 0):.1f} / {a.get('wake_f3_p95_ms', 0):.1f} | "
            f"{a.get('jank12', 0)} / {a.get('jank16', 0)} / {a.get('jank33', 0)} |"
        )

    out_md.write_text("\n".join(lines) + "\n")


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 Automated Low-FPS / Jank Benchmark & Root-Cause Bisector")
    ap.add_argument("--deploy", action="store_true", help="Compile & deploy opd-jank-bench to tablet")
    ap.add_argument("--tag", default=datetime.now().strftime("lowfps-%Y%m%d-%H%M%S"), help="Output artifact tag")
    ap.add_argument("--seconds", type=int, default=7, help="Duration per scenario in seconds (default 7)")
    ap.add_argument(
        "--scenarios",
        default="metal_light,ca_motion,glass_blur,scroll_list,burst_sparse,gpu_shader_load",
        help="Comma-separated scenarios (or 'all' incl. real_desktop_drag)",
    )
    ap.add_argument("--shader-taps", default="9,35", help="Comma-separated shader tap counts for gpu_shader_load")
    ap.add_argument("--ab-matrix", action="store_true", help="Run live A/B hardware profile matrix (stock_stage7 vs no_ifpc_no_c4 vs pinned_mid vs pinned_max)")
    ap.add_argument("--profiles", default="stock_stage7,no_ifpc_no_c4,pinned_mid,pinned_max", help="Profiles for --ab-matrix")
    ap.add_argument("--metal-timing", action="store_true", help="Pass NATIVE_METAL_TIMING=1 to opd-jank-bench")
    ap.add_argument("--out-dir", default="out/bench", help="Output directory for JSON/MD/serial log")
    args = ap.parse_args()

    out_dir = ROOT / args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    serial_log = out_dir / f"{args.tag}-serial.log"
    out_json = out_dir / f"{args.tag}.json"
    out_md = out_dir / f"{args.tag}.md"

    iface, target = discover_en1_ssh_target(10.0)
    if not target:
        print(f"ERROR: Could not discover tablet en1 IPv6 SSH target (iface={iface})", file=sys.stderr)
        return 2
    print(f"OK: en1 SSH target = {target} ({iface})", flush=True)

    ssh = TabletSsh(target)
    ser = PersistentSerial(log_path=serial_log)
    results: list[dict[str, Any]] = []
    modified_profile = False
    try:
        if args.deploy:
            deploy_jank_bench(ssh)
        else:
            rc, _, _ = ssh.exec("test -x /Users/macos/bin/opd-jank-bench", timeout=6)
            if rc != 0:
                deploy_jank_bench(ssh)

        if args.scenarios == "all":
            scenarios = ["metal_light", "ca_motion", "glass_blur", "scroll_list", "burst_sparse", "gpu_shader_load", "real_desktop_drag"]
        else:
            scenarios = [s.strip() for s in args.scenarios.split(",") if s.strip()]
        tap_list = [int(x.strip()) for x in args.shader_taps.split(",") if x.strip()]

        if args.ab_matrix:
            profiles = [p.strip() for p in args.profiles.split(",") if p.strip()]
        else:
            profiles = ["current"]

        for prof in profiles:
            if prof != "current":
                modified_profile = True
                snap = set_hw_profile(ser, prof)
                print(f"\n================ PROFILE: {prof} ================\n{snap}", flush=True)
            for sc in scenarios:
                if sc == "gpu_shader_load":
                    for taps in tap_list:
                        results.append(run_one_scenario(ser, ssh, sc, args.seconds, taps, args.metal_timing, prof))
                else:
                    results.append(run_one_scenario(ser, ssh, sc, args.seconds, 9, args.metal_timing, prof))

        out_json.write_text(json.dumps({"tag": args.tag, "results": results}, indent=2) + "\n")
        write_markdown_report(results, out_md)
        print(f"\nDONE! Saved:\n  JSON: {out_json}\n  MD:   {out_md}\n  LOG:  {serial_log}", flush=True)
    finally:
        if modified_profile:
            try:
                print("\nRestoring stock_stage7 profile...", flush=True)
                set_hw_profile(ser, "stock_stage7")
            except Exception as e:
                print(f"WARNING: Failed to restore stock_stage7: {e}", file=sys.stderr)
        ser.close()
        ssh.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
