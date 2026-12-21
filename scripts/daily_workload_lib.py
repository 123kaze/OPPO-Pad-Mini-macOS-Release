#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Core data model, parsers, aggregation, and root-cause attribution for OPD2515
daily-usage automated testing & workload monitoring (zero third-party deps).

All code here runs on the Mac host (Python 3.10+ stdlib only) and works both
online (during `daily_workload.py run|watch`) and offline (`analyze|diff`).
"""
from __future__ import annotations

import json
import math
import re
import statistics
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

# ---------------------------------------------------------------------------
# Serial & CLI telemetry parsers
# ---------------------------------------------------------------------------

_SYS_SNAP_RE = re.compile(r"\[sys\]\s+snap:(.*)")
_PM_IDLE_RE = re.compile(
    r"\[pm\]\s+idle\s+mode=(\d+).*?wfi=(\d+)\((\d+)%\)\s+c4=(\d+)\((\d+)%\)"
    r"\s+cl5=(\d+)\((\d+)%\)\s+ss3=(\d+)\((\d+)%\)\s+ui_skip=(\d+)\s+fail=(\d+)\s+err=(\d+)"
)
_THERMAL_GOV_RE = re.compile(
    r"\[thermal\]\s+gov=(\d+)\s+running=(\d+)\s+pressure=(\d+)\(die=(\d+),shell=(\d+)\)"
    r"\s+shell_gear=(\d+)\s+shell=([0-9.\-]+)C\s+peak_die=([0-9.\-]+)C"
    r"\s+ceil=d0:(\d+)/(\d+)\s+d1:(\d+)/(\d+)\s+sd_latch=(\d+)"
)
_GPU_STATUS_RE = re.compile(
    r"\[gpu\]\s+up=(\d+).*?gpu_mhz=(\d+)\s+opp=(\d+)\s+gx=(\d+)\s+busy=(\d+)"
    r"\s+busy_pct=(\d+)%\s+dcvs=(\d+)\s+ifpc=(\d+)\((\d+)%\).*?"
    r"issued=(\d+)\s+retired=(\d+)\s+irqs=(\d+)\s+lost=(\d+)"
)
_GPU_DWAKE_RE = re.compile(r"dwake=(\d+)")
_FB_PERF_RE = re.compile(r"\[fb\]\s+perf:(.*)")
_WIFI_STATUS_RE = re.compile(
    r"\[wifi\]\s+state=(\d+).*?ssid='([^']*)'\s+freq=(\d+)\s+bw=(\d+).*?"
    r"rssi=(-?\d+).*?tx=(\d+)/(\d+)\s+rx=(\d+)"
)
_WIFI_RX_RE = re.compile(
    r"\[wifi\]\s+RX stats:\s+ce2=(\d+)\s+ep0=(\d+)\s+otherEp=(\d+)\s+short=(\d+)"
    r"\s+bundle=(\d+)\s+scan=(\d+)\s+mgmt=(\d+)\s+unkWmi=(\d+)"
)
_WIFI_UNK_RE = re.compile(r"unk\[\d+\]\s+id=(0x[0-9a-fA-F]+)\s+cnt=(\d+)")
_SYS_TRACE_LINE_RE = re.compile(
    r"\[sys\]\s+T\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+(\d+)\s+([0-9.\-]+)\s+(-?\d+)\s+(\d+)\s+(\d+)"
)
_MEM_SIZE_RE = re.compile(r"^\s*([+-]?\d+(?:\.\d+)?)\s*([BKMGT]?)\s*$")
_PS_LINE_RE = re.compile(
    r"^\s*(\d+)\s+(\d+)\s+([0-9.]+)\s+(\d+)\s+([0-9:.+\-]+)\s+(.*)$"
)
_MEMP_RE = re.compile(r"(\d+)%")


def parse_kv_numbers(text: str) -> dict[str, float | int | str]:
    out: dict[str, float | int | str] = {}
    for m in re.finditer(r"\b([a-zA-Z0-9_]+)=(-?0x[0-9a-fA-F]+|-?\d+(?:\.\d+)?)", text):
        k, v = m.group(1), m.group(2)
        if v.startswith(("0x", "-0x")):
            out[k] = int(v, 16)
        elif "." in v:
            out[k] = float(v)
        else:
            out[k] = int(v)
    return out


def parse_size_bytes(raw: str) -> int:
    m = _MEM_SIZE_RE.match(raw.strip().rstrip("+-"))
    if not m:
        return 0
    val = float(m.group(1))
    unit = m.group(2).upper()
    mult = {"": 1, "B": 1, "K": 1024, "M": 1024**2, "G": 1024**3, "T": 1024**4}.get(unit, 1)
    return int(val * mult)


def parse_cputime_sec(raw: str) -> float:
    """Parse BSD `ps` / `top` TIME column like `09:57.38`, `1:23:45`, `1-02:03:04`."""
    s = raw.strip()
    if not s:
        return 0.0
    days = 0
    if "-" in s:
        d_part, s = s.split("-", 1)
        try:
            days = int(d_part)
        except ValueError:
            days = 0
    parts = s.split(":")
    try:
        if len(parts) == 3:
            return days * 86400 + int(parts[0]) * 3600 + int(parts[1]) * 60 + float(parts[2])
        if len(parts) == 2:
            return days * 86400 + int(parts[0]) * 60 + float(parts[1])
        return days * 86400 + float(parts[0])
    except ValueError:
        return 0.0


def parse_sys_snap(text: str) -> dict[str, Any]:
    m = _SYS_SNAP_RE.search(text)
    if not m:
        return {}
    return parse_kv_numbers(m.group(1))


def parse_pm_idle(text: str) -> dict[str, int]:
    m = _PM_IDLE_RE.search(text)
    if not m:
        return {}
    g = [int(x) for x in m.groups()]
    return {
        "mode": g[0],
        "wfi": g[1],
        "wfi_pct": g[2],
        "c4": g[3],
        "c4_pct": g[4],
        "cl5": g[5],
        "cl5_pct": g[6],
        "ss3": g[7],
        "ss3_pct": g[8],
        "ui_skip": g[9],
        "fail": g[10],
        "err": g[11],
    }


def diff_pm_idle(before: dict[str, int], after: dict[str, int]) -> dict[str, Any]:
    if not before or not after:
        return {}
    dwfi = max(0, after.get("wfi", 0) - before.get("wfi", 0))
    dc4 = max(0, after.get("c4", 0) - before.get("c4", 0))
    dcl5 = max(0, after.get("cl5", 0) - before.get("cl5", 0))
    dss3 = max(0, after.get("ss3", 0) - before.get("ss3", 0))
    dui = max(0, after.get("ui_skip", 0) - before.get("ui_skip", 0))
    total = dwfi + dc4 + dcl5 + dss3
    denom_ui = dwfi if dwfi > 0 else total
    return {
        "wfi": dwfi,
        "c4": dc4,
        "cl5": dcl5,
        "ss3": dss3,
        "ui_skip": dui,
        "ui_skip_of_wfi_pct": round((dui / denom_ui) * 100.0, 2) if denom_ui else 0.0,
        "c4_count_share_pct": round((dc4 / total) * 100.0, 2) if total else 0.0,
        "fail": max(0, after.get("fail", 0) - before.get("fail", 0)),
        "err": max(0, after.get("err", 0) - before.get("err", 0)),
    }


def parse_thermal_gov(text: str) -> dict[str, Any]:
    m = _THERMAL_GOV_RE.search(text)
    if not m:
        return {}
    return {
        "gov": int(m.group(1)),
        "running": int(m.group(2)),
        "pressure": int(m.group(3)),
        "die_pressure": int(m.group(4)),
        "shell_pressure": int(m.group(5)),
        "shell_gear": int(m.group(6)),
        "shell_c": float(m.group(7)),
        "peak_die_c": float(m.group(8)),
        "ceil_d0": int(m.group(9)),
        "ceil_d0_max": int(m.group(10)),
        "ceil_d1": int(m.group(11)),
        "ceil_d1_max": int(m.group(12)),
        "sd_latch": int(m.group(13)),
    }


def parse_gpu_status(text: str) -> dict[str, Any]:
    m = _GPU_STATUS_RE.search(text)
    if not m:
        return {}
    out: dict[str, Any] = {
        "up": int(m.group(1)),
        "gpu_mhz": int(m.group(2)),
        "opp": int(m.group(3)),
        "gx": int(m.group(4)),
        "busy": int(m.group(5)),
        "busy_pct": int(m.group(6)),
        "dcvs": int(m.group(7)),
        "ifpc": int(m.group(8)),
        "ifpc_pct": int(m.group(9)),
        "issued": int(m.group(10)),
        "retired": int(m.group(11)),
        "irqs": int(m.group(12)),
        "lost": int(m.group(13)),
    }
    md = _GPU_DWAKE_RE.search(text)
    if md:
        out["dwake"] = int(md.group(1))
    return out


def parse_fb_perf(text: str) -> dict[str, Any]:
    m = _FB_PERF_RE.search(text)
    if not m:
        return {}
    return parse_kv_numbers(m.group(1))


_DDR_STATUS_RE = re.compile(r"\[ddr\]\s+(.*)")
_FB_IDLE_FPS_RE = re.compile(r"\[fb\]\s+idle_fps=(\d+)")
_GPU_IFPC_STATUS_RE = re.compile(r"\[gpu\]\s+ifpc\s+(.*)")
_GPU_IDLE_UTIL_RE = re.compile(r"\[gpu\]\s+idle_util=(\d+)%")
_AGX_RTNC_RE = re.compile(r"\[agx\][^\r\n]*?\brtnc=(\d+)")
_COLORSPACE_NAME_RE = re.compile(r"\bcs_name=(\S+)")


def parse_ddr_status(text: str) -> dict[str, Any]:
    m = _DDR_STATUS_RE.search(text)
    if not m:
        return {}
    return parse_kv_numbers(m.group(1))


def parse_fb_idle_fps(text: str) -> int | None:
    m = _FB_IDLE_FPS_RE.search(text)
    return int(m.group(1)) if m else None


def parse_gpu_ifpc_status(text: str) -> dict[str, Any]:
    m = _GPU_IFPC_STATUS_RE.search(text)
    if not m:
        return {}
    body = m.group(1)
    out: dict[str, Any] = dict(parse_kv_numbers(body))
    mm = re.search(r"\bmode=([a-zA-Z0-9_\-]+)", body)
    if mm:
        out["mode"] = mm.group(1)
    mw = re.search(r"\bwin=(\d+)%", body)
    if mw:
        out["win_pct"] = int(mw.group(1))
    mc = re.search(r"\bcum=(\d+)%", body)
    if mc:
        out["cum_pct"] = int(mc.group(1))
    return out


def parse_gpu_idle_util(text: str) -> int | None:
    m = _GPU_IDLE_UTIL_RE.search(text)
    return int(m.group(1)) if m else None


def parse_agx_rtnc(text: str) -> int | None:
    m = _AGX_RTNC_RE.search(text)
    return int(m.group(1)) if m else None


def parse_colorspace_status(text: str) -> str | None:
    m = _COLORSPACE_NAME_RE.search(text)
    return m.group(1) if m else None


def evaluate_battery_isolation(ticks: list[dict[str, Any]]) -> dict[str, Any]:
    """Verify pure-battery isolation across all ticks (`chg_susp == 1` and `usb_in_mw == 0.0`)."""
    total = len(ticks)
    chg_susp_ticks = 0
    usb_zero_ticks = 0
    pure_ticks = 0
    usb_vals: list[float] = []
    contaminated: list[int] = []
    for idx, tk in enumerate(ticks):
        batt = tk.get("battery") or {}
        pwr = tk.get("power") or {}
        cs = batt.get("chg_susp")
        u_raw = pwr.get("usb_in_mw")
        u_mw = float(u_raw) if u_raw is not None else 0.0
        if u_raw is not None:
            usb_vals.append(u_mw)
        cs_ok = cs == 1
        u_ok = u_mw == 0.0
        if cs_ok:
            chg_susp_ticks += 1
        if u_ok:
            usb_zero_ticks += 1
        if cs_ok and u_ok:
            pure_ticks += 1
        elif len(contaminated) < 10:
            contaminated.append(idx)
    return {
        "total_ticks": total,
        "chg_susp_ticks": chg_susp_ticks,
        "usb_zero_ticks": usb_zero_ticks,
        "pure_battery_ticks": pure_ticks,
        "all_chg_susp": total > 0 and chg_susp_ticks == total,
        "all_usb_zero": total > 0 and usb_zero_ticks == total,
        "all_pure_battery": total > 0 and pure_ticks == total,
        "mixed_chg_susp": 0 < chg_susp_ticks < total,
        "chg_susp_pct": round((chg_susp_ticks / total) * 100.0, 1) if total > 0 else 0.0,
        "max_usb_in_mw": round(max(usb_vals), 1) if usb_vals else (0.0 if total > 0 else None),
        "contaminated_tick_indices": contaminated,
    }


def parse_wifi_status(text: str) -> dict[str, Any]:
    out: dict[str, Any] = {}
    m = _WIFI_STATUS_RE.search(text)
    if m:
        out.update(
            {
                "state": int(m.group(1)),
                "ssid": m.group(2),
                "freq": int(m.group(3)),
                "bw": int(m.group(4)),
                "rssi": int(m.group(5)),
                "tx": int(m.group(6)),
                "tx_comp": int(m.group(7)),
                "rx": int(m.group(8)),
            }
        )
    mr = _WIFI_RX_RE.search(text)
    if mr:
        out.update(
            {
                "ce2": int(mr.group(1)),
                "scan": int(mr.group(6)),
                "mgmt": int(mr.group(7)),
                "unk_wmi": int(mr.group(8)),
            }
        )
    unks: dict[str, int] = {}
    for mu in _WIFI_UNK_RE.finditer(text):
        unks[mu.group(1).lower()] = int(mu.group(2))
    if unks:
        out["unk_by_id"] = unks
    return out


def parse_sys_trace(text: str) -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    for m in _SYS_TRACE_LINE_RE.finditer(text):
        rows.append(
            {
                "uptime_ms": int(m.group(1)),
                "cpu_perf_mhz": int(m.group(2)),
                "cpu_prime_mhz": int(m.group(3)),
                "gpu_mhz": int(m.group(4)),
                "gpu_busy_pct": int(m.group(5)),
                "tsens_max_c": float(m.group(6)),
                "bat_ma": int(m.group(7)),
                "ddr_mb_s": int(m.group(8)),
                "flips_delta": int(m.group(9)),
            }
        )
    return rows


# ---------------------------------------------------------------------------
# Streaming tick parsers (`top -R -F -d`, `ps`, `vm_stat`, `netstat`, `lsappinfo`)
# ---------------------------------------------------------------------------


def parse_top_frame(text: str) -> dict[str, Any]:
    """Parse one frame of `top -R -F -d -stats pid,command,cpu,time,csw,idlew,power,mem,cmprs`."""
    res: dict[str, Any] = {"header": {}, "procs": []}
    in_table = False
    for raw in text.splitlines():
        line = raw.rstrip()
        if not line:
            continue
        if line.startswith("Load Avg:"):
            nums = [float(x) for x in re.findall(r"[0-9.]+", line)]
            if len(nums) >= 3:
                res["header"]["load_avg"] = nums[:3]
        elif line.startswith("CPU usage:"):
            m = re.search(r"([0-9.]+)%\s+user,\s+([0-9.]+)%\s+sys,\s+([0-9.]+)%\s+idle", line)
            if m:
                res["header"]["cpu_user_pct"] = float(m.group(1))
                res["header"]["cpu_sys_pct"] = float(m.group(2))
                res["header"]["cpu_idle_pct"] = float(m.group(3))
        elif line.startswith("PhysMem:"):
            mu = re.search(r"([0-9.]+[BKMGT])\s+used", line)
            mw = re.search(r"([0-9.]+[BKMGT])\s+wired", line)
            mc = re.search(r"([0-9.]+[BKMGT])\s+compressor", line)
            mf = re.search(r"([0-9.]+[BKMGT])\s+unused", line)
            if mu:
                res["header"]["mem_used_mb"] = round(parse_size_bytes(mu.group(1)) / (1024**2), 1)
            if mw:
                res["header"]["mem_wired_mb"] = round(parse_size_bytes(mw.group(1)) / (1024**2), 1)
            if mc:
                res["header"]["mem_compressor_mb"] = round(parse_size_bytes(mc.group(1)) / (1024**2), 1)
            if mf:
                res["header"]["mem_unused_mb"] = round(parse_size_bytes(mf.group(1)) / (1024**2), 1)
        elif line.startswith("VM:"):
            ms = re.search(r"(\d+)\((\d+)\)\s+swapins,\s+(\d+)\((\d+)\)\s+swapouts", line)
            if ms:
                res["header"]["swapins"] = int(ms.group(1))
                res["header"]["swapouts"] = int(ms.group(3))
        elif line.startswith("Networks:"):
            mn = re.search(r"(\d+)/([0-9.]+[BKMGT])\s+in,\s+(\d+)/([0-9.]+[BKMGT])\s+out", line)
            if mn:
                res["header"]["net_in_pkts"] = int(mn.group(1))
                res["header"]["net_in_bytes"] = parse_size_bytes(mn.group(2))
                res["header"]["net_out_pkts"] = int(mn.group(3))
                res["header"]["net_out_bytes"] = parse_size_bytes(mn.group(4))
        elif line.startswith("Disks:"):
            md = re.search(r"(\d+)/([0-9.]+[BKMGT])\s+read,\s+(\d+)/([0-9.]+[BKMGT])\s+written", line)
            if md:
                res["header"]["disk_read_ops"] = int(md.group(1))
                res["header"]["disk_read_bytes"] = parse_size_bytes(md.group(2))
                res["header"]["disk_write_ops"] = int(md.group(3))
                res["header"]["disk_write_bytes"] = parse_size_bytes(md.group(4))
        elif line.startswith("PID") and "%CPU" in line:
            in_table = True
        elif in_table:
            # Because COMMAND may contain spaces (e.g. `SampleApp Helper`), parse from right!
            parts = line.split()
            if len(parts) < 9:
                continue
            try:
                pid = int(parts[0])
                cmprs = parts[-1]
                mem = parts[-2]
                power = float(parts[-3])
                idlew = int(parts[-4].rstrip("+-"))
                csw = int(parts[-5].rstrip("+-"))
                cputime = parse_cputime_sec(parts[-6])
                cpu_pct = float(parts[-7])
                command = " ".join(parts[1:-7])
            except ValueError:
                continue
            res["procs"].append(
                {
                    "pid": pid,
                    "command": command,
                    "cpu_pct": cpu_pct,
                    "time_s": round(cputime, 2),
                    "csw": csw,
                    "idlew": idlew,
                    "power": power,
                    "mem_mb": round(parse_size_bytes(mem) / (1024**2), 2),
                    "cmprs_mb": round(parse_size_bytes(cmprs) / (1024**2), 2),
                }
            )
    return res


def parse_ps_lines(text: str) -> list[dict[str, Any]]:
    procs: list[dict[str, Any]] = []
    for raw in text.splitlines():
        m = _PS_LINE_RE.match(raw)
        if not m:
            continue
        pid, ppid = int(m.group(1)), int(m.group(2))
        cpu_pct = float(m.group(3))
        rss_kb = int(m.group(4))
        time_s = parse_cputime_sec(m.group(5))
        args = m.group(6).strip()
        procs.append(
            {
                "pid": pid,
                "ppid": ppid,
                "cpu_pct": cpu_pct,
                "rss_mb": round(rss_kb / 1024.0, 2),
                "time_s": round(time_s, 2),
                "args": args,
            }
        )
    return procs


def _classify_process_app(args: str) -> tuple[str | None, str]:
    """Return (app_group, role) if recognizable from executable/args, else (None, short_name)."""
    if not args:
        return None, "unknown"
    # Match `/Applications/Foo.app/...` or `/System/Applications/Foo.app/...`
    m = re.search(r"/([^/]+)\.app/", args)
    if m:
        app = m.group(1)
        role = "main"
        if "--type=renderer" in args or "Helper (Renderer)" in args:
            role = "renderer"
        elif "--type=gpu-process" in args or "Helper (GPU)" in args:
            role = "gpu-helper"
        elif "--type=utility" in args or "NetworkService" in args:
            role = "network/utility"
        elif "daemon-app-server" in args:
            role = "daemon-server"
        elif "crashpad_handler" in args:
            role = "crashpad"
        elif "sandbox-center" in args:
            role = "sandbox-center"
        elif "betterleaks" in args:
            role = "betterleaks"
        elif "edge-sync" in args:
            role = "node:edge-sync"
        elif "/extensions/ima/" in args or "/ima/server/" in args:
            role = "node:ima"
        elif "/bin/node " in args:
            role = "node:worker"
        elif "Helper" in args:
            role = "helper"
        return app, role
    tok0 = args.split()[0]
    short = Path(tok0).name.rstrip(":")
    return None, short


def aggregate_app_trees(
    ps_procs: list[dict[str, Any]],
    top_procs: list[dict[str, Any]] | None = None,
) -> dict[str, dict[str, Any]]:
    """Roll up parent->child process trees into logical app groups.

    Uses `top` delta %CPU/csw/idlew/power when available for a PID (more responsive
    than `ps` decaying average), falling back to `ps` %CPU.
    """
    by_pid = {p["pid"]: p for p in ps_procs}
    top_by_pid = {p["pid"]: p for p in (top_procs or [])}
    memo: dict[int, tuple[str, str]] = {}

    def resolve(pid: int, depth: int = 0) -> tuple[str, str]:
        if pid in memo:
            return memo[pid]
        p = by_pid.get(pid)
        if not p:
            return "unknown", "unknown"
        app, role = _classify_process_app(p["args"])
        if app is None and depth < 8 and p["ppid"] in by_pid and p["ppid"] not in (0, 1, pid):
            parent_app, _ = resolve(p["ppid"], depth + 1)
            if parent_app not in ("launchd", "sshd-session", "zsh", "sh", "bash", "unknown", "system"):
                app = parent_app
        if app is None:
            app = role
        memo[pid] = (app, role)
        return app, role

    groups: dict[str, dict[str, Any]] = {}
    for p in ps_procs:
        pid = p["pid"]
        app, role = resolve(pid)
        tp = top_by_pid.get(pid)
        cpu = tp["cpu_pct"] if tp is not None else p["cpu_pct"]
        g = groups.setdefault(
            app,
            {
                "app": app,
                "proc_count": 0,
                "cpu_pct": 0.0,
                "rss_mb": 0.0,
                "time_s": 0.0,
                "idlew": 0,
                "csw": 0,
                "power": 0.0,
                "roles": {},
                "pids": [],
            },
        )
        g["proc_count"] += 1
        g["cpu_pct"] += cpu
        g["rss_mb"] += p["rss_mb"]
        g["time_s"] += p["time_s"]
        g["pids"].append(pid)
        if tp is not None:
            g["idlew"] += tp.get("idlew", 0)
            g["csw"] += tp.get("csw", 0)
            g["power"] += tp.get("power", 0.0)
        r = g["roles"].setdefault(role, {"count": 0, "cpu_pct": 0.0, "rss_mb": 0.0, "time_s": 0.0})
        r["count"] += 1
        r["cpu_pct"] += cpu
        r["rss_mb"] += p["rss_mb"]
        r["time_s"] += p["time_s"]

    # Round cleanly
    for g in groups.values():
        g["cpu_pct"] = round(g["cpu_pct"], 2)
        g["rss_mb"] = round(g["rss_mb"], 1)
        g["time_s"] = round(g["time_s"], 2)
        g["power"] = round(g["power"], 2)
        for r in g["roles"].values():
            r["cpu_pct"] = round(r["cpu_pct"], 2)
            r["rss_mb"] = round(r["rss_mb"], 1)
            r["time_s"] = round(r["time_s"], 2)
    return groups


def parse_vm_stat(text: str) -> dict[str, int]:
    out: dict[str, int] = {}
    mapping = {
        "Pages free": "free",
        "Pages active": "active",
        "Pages inactive": "inactive",
        "Pages wired down": "wired",
        "Pages stored in compressor": "stored_in_compressor",
        "Pages occupied by compressor": "occupied_by_compressor",
        "Compressions": "compressions",
        "Decompressions": "decompressions",
        "Pageins": "pageins",
        "Pageouts": "pageouts",
        "Swapins": "swapins",
        "Swapouts": "swapouts",
    }
    for line in text.splitlines():
        for label, key in mapping.items():
            if line.strip().startswith(label):
                m = re.search(r":\s*(\d+)", line)
                if m:
                    out[key] = int(m.group(1))
                break
    return out


def parse_netstat_en0(text: str) -> dict[str, int]:
    for line in text.splitlines():
        if "Link#" in line:
            parts = line.split()
            if len(parts) >= 10:
                try:
                    return {
                        "ipkts": int(parts[4]),
                        "ierrs": int(parts[5]),
                        "ibytes": int(parts[6]),
                        "opkts": int(parts[7]),
                        "oerrs": int(parts[8]),
                        "obytes": int(parts[9]),
                    }
                except ValueError:
                    pass
    return {}


def parse_lsappinfo_block(text: str) -> tuple[str, list[str]]:
    parts = text.split("---", 1)
    front_raw = parts[0] if parts else ""
    vis_raw = parts[1] if len(parts) > 1 else ""
    front = ""
    m = re.search(r'-"([^"]+)"', front_raw)
    if m:
        front = m.group(1)
    visible = re.findall(r'-"([^"]+)"', vis_raw)
    return front, visible


def estimate_power_mw(batt: dict[str, Any]) -> dict[str, Any]:
    """Estimate total system power (USB VBUS + signed battery contribution).

    Conventions observed on OPD2515 (`opd-hw-check --json`):
      - `ibatMa < 0` when discharging (`dischg == 1`), `> 0` when charging.
      - `vbusMv * ibusMa / 1000` is USB input power when `usbOnline == 1` and `chgSusp == 0`.
    """
    vbat = float(batt.get("vbatMv", 0) or 0)
    ibat = float(batt.get("ibatMa", 0) or 0)
    vbus = float(batt.get("vbusMv", 0) or 0)
    ibus = float(batt.get("ibusMa", 0) or 0)
    usb_on = bool(batt.get("usbOnline", 0))
    chg_susp = bool(batt.get("chgSusp", 0))

    # Signed battery power delivered TO system (positive = discharging, negative = charging)
    bat_sys_mw = -(vbat * ibat) / 1000.0
    usb_in_mw = (vbus * ibus) / 1000.0 if (usb_on and not chg_susp) else 0.0
    est_total_mw = max(0.0, bat_sys_mw + usb_in_mw)
    source = "battery-only" if (chg_susp or not usb_on) else ("usb+bat" if bat_sys_mw > 50 else "usb-charging/float")
    return {
        "bat_sys_mw": round(bat_sys_mw, 1),
        "usb_in_mw": round(usb_in_mw, 1),
        "est_total_mw": round(est_total_mw, 1),
        "source": source,
    }


def parse_tick_block(
    sections: dict[str, str],
    *,
    host_ts: float,
    phase: str,
    prev_tick: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Convert raw framed sections from the remote POSIX collector into one structured sample."""
    hw_raw = sections.get("HW", "").strip()
    hw: dict[str, Any] = {}
    if hw_raw.startswith("{"):
        try:
            hw = json.loads(hw_raw)
        except json.JSONDecodeError:
            hw = {}

    top = parse_top_frame(sections.get("TOP", ""))
    ps_procs = parse_ps_lines(sections.get("PS", ""))
    vm = parse_vm_stat(sections.get("VM", ""))
    net = parse_netstat_en0(sections.get("NET", ""))
    front, visible = parse_lsappinfo_block(sections.get("APPS", ""))

    memp_free: int | None = None
    mm = _MEMP_RE.search(sections.get("MEMP", ""))
    if mm:
        memp_free = int(mm.group(1))

    cpu = hw.get("cpu") or {}
    therm = hw.get("thermal") or {}
    gpu = hw.get("gpu") or {}
    disp = hw.get("display") or {}
    batt = hw.get("battery") or {}
    health = hw.get("health") or {}
    subs = {s.get("id"): s for s in (hw.get("subsystems") or []) if isinstance(s, dict)}
    disp_sub = subs.get("display") or {}
    flips: int | None = None
    for kv in disp_sub.get("kv") or []:
        if kv.get("k") == "flips":
            try:
                flips = int(kv.get("v"))
            except (TypeError, ValueError):
                pass
    wifi_sub = subs.get("wifi") or {}
    wifi_kv = {kv.get("k"): kv.get("v") for kv in (wifi_sub.get("kv") or [])}

    pwr = estimate_power_mw(batt)

    # Extract kernel_task from top frame
    kt_proc = next((p for p in top["procs"] if p["pid"] == 0), None)
    # Build app-tree rollups (keep top 12 by CPU + always include core desktop/browser apps)
    all_groups = aggregate_app_trees(ps_procs, top["procs"])
    pinned = {"WindowServer", "Google Chrome", "Safari", "Notes", "Terminal", "OPDTouchControl"}
    sorted_groups = sorted(all_groups.values(), key=lambda g: (g["cpu_pct"], g["rss_mb"]), reverse=True)
    kept_groups: list[dict[str, Any]] = []
    seen_apps: set[str] = set()
    for g in sorted_groups:
        if len(kept_groups) < 12 or g["app"] in pinned:
            if g["app"] not in seen_apps:
                kept_groups.append(g)
                seen_apps.add(g["app"])

    # Compute rate deltas relative to previous tick
    deltas: dict[str, Any] = {}
    if prev_tick is not None:
        dt = max(0.2, host_ts - float(prev_tick.get("host_ts", host_ts - 1.0)))
        if flips is not None and prev_tick.get("flips") is not None:
            df = flips - int(prev_tick["flips"])
            if df >= 0:
                deltas["swaps_per_s"] = round(df / dt, 1)
                deltas["flips_delta"] = df
        prev_vm = prev_tick.get("vm") or {}
        if "compressions" in vm and "compressions" in prev_vm:
            deltas["compressions_per_s"] = round(max(0, vm["compressions"] - prev_vm["compressions"]) / dt, 1)
        if "decompressions" in vm and "decompressions" in prev_vm:
            deltas["decompressions_per_s"] = round(max(0, vm["decompressions"] - prev_vm["decompressions"]) / dt, 1)
        prev_net = prev_tick.get("net_en0") or {}
        if "ibytes" in net and "ibytes" in prev_net:
            deltas["en0_rx_kbps"] = round(max(0, net["ibytes"] - prev_net["ibytes"]) / dt / 1024.0, 1)
            deltas["en0_tx_kbps"] = round(max(0, net["obytes"] - prev_net["obytes"]) / dt / 1024.0, 1)
            deltas["en0_pkts_per_s"] = round(
                max(0, (net["ipkts"] - prev_net["ipkts"]) + (net["opkts"] - prev_net["opkts"])) / dt, 1
            )

    return {
        "host_ts": round(host_ts, 3),
        "phase": phase,
        "uptime_ms": hw.get("uptimeMs"),
        "frontmost": front,
        "visible_apps": visible,
        "cpu": {
            "perf_mhz": cpu.get("perfMhz"),
            "prime_mhz": cpu.get("primeMhz"),
            "gov_on": cpu.get("freqGovOn"),
            "pressure": cpu.get("thermalPressure"),
            "idle_mode": cpu.get("idleMode"),
            "wfi_pct": cpu.get("wfiPct"),
            "c4_pct": cpu.get("c4Pct"),
            "cl5_pct": cpu.get("cl5Pct"),
            "ss3_pct": cpu.get("ss3Pct"),
        },
        "thermal": {
            "max_c": therm.get("maxC"),
            "hot_idx": therm.get("hotIdx"),
            "zones_c": therm.get("zonesC") or {},
            "bat_c": batt.get("tempC"),
        },
        "gpu": {
            "gx_on": gpu.get("gxOn"),
            "mhz": gpu.get("mhz"),
            "opp": gpu.get("oppIdx"),
            "busy_pct": gpu.get("busyPct"),
            "dcvs_on": gpu.get("dcvsOn"),
            "ifpc_on": gpu.get("ifpcOn"),
            "ifpc_pct": gpu.get("ifpcPct"),
        },
        "display": {
            "bl_pct": disp.get("blPct"),
            "rot_deg": disp.get("rotDeg"),
            "fps": disp.get("fps"),
            "distinct_fps": disp.get("distinctFps"),
            "p99_ms": disp.get("frameP99Ms"),
            "scan_ovl": disp.get("scanOvl"),
        },
        "flips": flips,
        "battery": {
            "soc_pct": batt.get("socPct"),
            "usb_online": batt.get("usbOnline"),
            "chg_susp": batt.get("chgSusp"),
            "dischg": batt.get("dischg"),
            "vbat_mv": batt.get("vbatMv"),
            "ibat_ma": batt.get("ibatMa"),
            "vbus_mv": batt.get("vbusMv"),
            "ibus_ma": batt.get("ibusMa"),
        },
        "power": pwr,
        "wifi": {
            "rssi": wifi_kv.get("rssi"),
            "tx_drop": wifi_kv.get("tx_drop"),
            "rx_err": wifi_kv.get("rx_err"),
        },
        "smmu_err": health.get("smmuErrCount", 0),
        "kernel_task": kt_proc,
        "top_header": top["header"],
        "top_procs": top["procs"][:10],
        "app_trees": kept_groups,
        "total_procs": len(ps_procs),
        "vm": vm,
        "mem_free_pct": memp_free,
        "net_en0": net,
        "deltas": deltas,
    }


# ---------------------------------------------------------------------------
# Phase summarization & automated root-cause attribution
# ---------------------------------------------------------------------------


def _num_stats(vals: list[float | int | None]) -> dict[str, float | None]:
    clean = [float(v) for v in vals if v is not None]
    if not clean:
        return {"min": None, "mean": None, "p95": None, "max": None}
    clean_sorted = sorted(clean)
    p95_idx = min(len(clean_sorted) - 1, int(math.floor(0.95 * (len(clean_sorted) - 1))))
    return {
        "min": round(clean_sorted[0], 2),
        "mean": round(statistics.mean(clean_sorted), 2),
        "p95": round(clean_sorted[p95_idx], 2),
        "max": round(clean_sorted[-1], 2),
    }


def _linear_slope_per_min(ts: list[float], vals: list[float]) -> float | None:
    if len(ts) < 2 or len(ts) != len(vals):
        return None
    t0 = ts[0]
    xs = [t - t0 for t in ts]
    span = xs[-1] - xs[0]
    if span < 2.0:
        return None
    xm = statistics.mean(xs)
    ym = statistics.mean(vals)
    denom = sum((x - xm) ** 2 for x in xs)
    if denom <= 1e-9:
        return None
    slope_per_s = sum((x - xm) * (y - ym) for x, y in zip(xs, vals)) / denom
    return round(slope_per_s * 60.0, 2)


def summarize_phase(
    name: str,
    ticks: list[dict[str, Any]],
    extra: dict[str, Any] | None = None,
) -> dict[str, Any]:
    if not ticks:
        return {"name": name, "samples": 0, "duration_s": 0.0, "extra": extra or {}}
    t0 = ticks[0]["host_ts"]
    t1 = ticks[-1]["host_ts"]
    ts_list: list[float] = []
    temp_list: list[float] = []
    bat_c_list: list[float | None] = []
    for tk in ticks:
        mc = (tk.get("thermal") or {}).get("max_c")
        if mc is not None:
            ts_list.append(tk["host_ts"])
            temp_list.append(float(mc))
        bat_c_list.append((tk.get("thermal") or {}).get("bat_c"))

    # Aggregate app-tree mean/peak CPU and RSS across ticks
    app_acc: dict[str, dict[str, Any]] = {}
    for tk in ticks:
        seen = set()
        for g in tk.get("app_trees") or []:
            app = g["app"]
            seen.add(app)
            a = app_acc.setdefault(app, {"cpus": [], "rss": [], "procs": [], "roles": {}})
            a["cpus"].append(g["cpu_pct"])
            a["rss"].append(g["rss_mb"])
            a["procs"].append(g["proc_count"])
            for rname, rv in (g.get("roles") or {}).items():
                ra = a["roles"].setdefault(rname, [])
                ra.append(rv["cpu_pct"])
    n_ticks = max(1, len(ticks))
    top_apps = []
    for app, a in app_acc.items():
        if app in ("top", "ps", "sh", "awk", "sshd-session", "sshd", "opd-hw-check", "sample", "(sample)"):
            continue
        mean_cpu = sum(a["cpus"]) / n_ticks if a["cpus"] else 0.0
        max_cpu = max(a["cpus"]) if a["cpus"] else 0.0
        roles_summary = {
            rk: round(sum(rv) / n_ticks, 1)
            for rk, rv in sorted(a["roles"].items(), key=lambda kv: sum(kv[1]), reverse=True)[:5]
            if (sum(rv) / n_ticks) >= 0.5 or max(rv) >= 2.0
        }
        top_apps.append(
            {
                "app": app,
                "mean_cpu_pct": round(mean_cpu, 2),
                "max_cpu_pct": round(max_cpu, 2),
                "mean_rss_mb": round(statistics.mean(a["rss"]), 1),
                "max_procs": max(a["procs"]),
                "hot_roles": roles_summary,
            }
        )
    top_apps.sort(key=lambda x: (x["mean_cpu_pct"], x["max_cpu_pct"]), reverse=True)

    kt_cpus = [(tk.get("kernel_task") or {}).get("cpu_pct") for tk in ticks]
    kt_idlew = [(tk.get("kernel_task") or {}).get("idlew") for tk in ticks]
    kt_times = [(tk.get("kernel_task") or {}).get("time_s") for tk in ticks if (tk.get("kernel_task") or {}).get("time_s") is not None]
    kt_time_delta = round(max(0.0, kt_times[-1] - kt_times[0]), 2) if len(kt_times) >= 2 else None

    zones_keys = ("perf", "prime", "gpu", "ddr", "nsp", "mdm")
    zones_max = {}
    for zk in zones_keys:
        zv = [((tk.get("thermal") or {}).get("zones_c") or {}).get(zk) for tk in ticks]
        clean = [float(v) for v in zv if v is not None]
        if clean:
            zones_max[zk] = round(max(clean), 1)

    return {
        "name": name,
        "samples": len(ticks),
        "start_ts": t0,
        "end_ts": t1,
        "duration_s": round(max(0.0, t1 - t0), 1),
        "tsens_max_c": _num_stats(temp_list),
        "tsens_slope_c_per_min": _linear_slope_per_min(ts_list, temp_list),
        "zones_max_c": zones_max,
        "bat_c": _num_stats(bat_c_list),
        "est_total_mw": _num_stats([(tk.get("power") or {}).get("est_total_mw") for tk in ticks]),
        "usb_in_mw": _num_stats([(tk.get("power") or {}).get("usb_in_mw") for tk in ticks]),
        "bat_sys_mw": _num_stats([(tk.get("power") or {}).get("bat_sys_mw") for tk in ticks]),
        "cpu_perf_mhz": _num_stats([(tk.get("cpu") or {}).get("perf_mhz") for tk in ticks]),
        "cpu_prime_mhz": _num_stats([(tk.get("cpu") or {}).get("prime_mhz") for tk in ticks]),
        "thermal_pressure_max": max([int((tk.get("cpu") or {}).get("pressure") or 0) for tk in ticks]),
        "c4_pct": _num_stats([(tk.get("cpu") or {}).get("c4_pct") for tk in ticks]),
        "gpu_mhz": _num_stats([(tk.get("gpu") or {}).get("mhz") for tk in ticks]),
        "gpu_busy_pct": _num_stats([(tk.get("gpu") or {}).get("busy_pct") for tk in ticks]),
        "gpu_ifpc_pct": _num_stats([(tk.get("gpu") or {}).get("ifpc_pct") for tk in ticks]),
        "swaps_per_s": _num_stats([(tk.get("deltas") or {}).get("swaps_per_s") for tk in ticks]),
        "kernel_task_cpu_pct": _num_stats(kt_cpus),
        "kernel_task_idlew": _num_stats(kt_idlew),
        "kernel_task_time_delta_s": kt_time_delta,
        "mem_free_pct": _num_stats([tk.get("mem_free_pct") for tk in ticks]),
        "mem_compressor_mb": _num_stats([(tk.get("top_header") or {}).get("mem_compressor_mb") for tk in ticks]),
        "decompressions_per_s": _num_stats([(tk.get("deltas") or {}).get("decompressions_per_s") for tk in ticks]),
        "en0_pkts_per_s": _num_stats([(tk.get("deltas") or {}).get("en0_pkts_per_s") for tk in ticks]),
        "smmu_err_max": max([int(tk.get("smmu_err") or 0) for tk in ticks]),
        "top_apps": top_apps[:8],
        "extra": extra or {},
    }


def diagnose_run(
    ticks: list[dict[str, Any]],
    phases: list[dict[str, Any]],
    meta: dict[str, Any],
) -> list[dict[str, Any]]:
    """Run automated root-cause attribution rules and return findings sorted by severity."""
    findings: list[dict[str, Any]] = []
    if not ticks:
        return findings

    def add(severity: str, code: str, title: str, evidence: str, suggestion: str, phase: str = "overall") -> None:
        findings.append(
            {
                "severity": severity,  # P0, P1, P2, INFO
                "code": code,
                "phase": phase,
                "title": title,
                "evidence": evidence,
                "suggestion": suggestion,
            }
        )

    # 1. Stability invariants
    inv = meta.get("invariants") or {}
    if inv.get("smmu_err_delta", 0) > 0:
        add(
            "P0",
            "STABILITY_SMMU_FAULT",
            "检测到新增 SMMU 错误",
            f"smmu_err_delta={inv['smmu_err_delta']}",
            "检查 `spikes/` 中的 `klog` 与 `opd-hw-check` `smmuCbFsr`，定位具体 CB0/3/7/78/79 FSR。",
        )
    if inv.get("new_ips", 0) > 0 or inv.get("pid_drift"):
        add(
            "P0",
            "STABILITY_CRASH_OR_DRIFT",
            "关键守护进程重启或产生新崩溃日志",
            f"new_ips={inv.get('new_ips', 0)}, pid_drift={inv.get('pid_drift')}",
            "检查 `/Library/Logs/DiagnosticReports/*.ips` 与 `spikes/` 现场，排查崩溃重试风暴是否叠加发热。",
        )

    # 1b. Pure-battery isolation / batt suspend expiry check
    batt_iso = meta.get("battery_isolation") or evaluate_battery_isolation(ticks)
    batt_susp_meta = meta.get("batt_suspend") or {}
    if batt_iso.get("total_ticks", 0) > 0:
        if (batt_susp_meta.get("requested") and not batt_iso.get("all_pure_battery")) or batt_iso.get("mixed_chg_susp"):
            add(
                "P0",
                "BATTERY_SUSPEND_CONTAMINATED",
                "纯电池隔离失效或 `batt suspend` 尾部过期混入 USB 供电",
                (
                    f"pure={batt_iso.get('pure_battery_ticks')}/{batt_iso.get('total_ticks')} ticks "
                    f"(chg_susp={batt_iso.get('chg_susp_ticks')}/{batt_iso.get('total_ticks')}, "
                    f"max_usb_in_mw={batt_iso.get('max_usb_in_mw')} mW, "
                    f"bad_idx={batt_iso.get('contaminated_tick_indices')})"
                ),
                "确认电池电量 >=20% 且已开启每轮前 `batt suspend 120` 续期与 >=12s PMIC settle；此轮功耗不可用于 E3 归因。",
            )

    # 2. Overall / PM idle C4 suppression (`ui_skip`)
    pm_delta = inv.get("pm_idle_delta") or {}
    ui_skip_pct = pm_delta.get("ui_skip_of_wfi_pct")
    if ui_skip_pct is not None and ui_skip_pct >= 35.0:
        sev = "P0" if ui_skip_pct >= 65.0 else "P1"
        add(
            sev,
            "C4_SUPPRESSION_UI_SKIP",
            "PSCI C4 深度休眠被 `ui_skip` 显著屏蔽",
            f"ui_skip/wfi={ui_skip_pct:.1f}% (ui_skip={pm_delta.get('ui_skip')}, wfi={pm_delta.get('wfi')}, c4={pm_delta.get('c4')})",
            "核对 `Opd2515ThermalPower.cpp` / `LegacyDisplayProbe.cpp` 的 `uiActive` 与 `opd2515_psci_idle_set_ui_until` 续期条件。",
        )

    # 3. High CPU clock while GPU & swap are nearly idle (clock floor pinning)
    pinned_ticks = [
        tk
        for tk in ticks
        if ((tk.get("cpu") or {}).get("perf_mhz") or 0) >= 2000
        and ((tk.get("gpu") or {}).get("busy_pct") or 0) <= 10
        and ((tk.get("deltas") or {}).get("swaps_per_s") or 0) <= 10
        and ((tk.get("top_header") or {}).get("cpu_user_pct") or 0) <= 20
    ]
    if len(ticks) >= 5 and (len(pinned_ticks) / len(ticks)) >= 0.35:
        ratio = round(len(pinned_ticks) / len(ticks) * 100.0, 1)
        add(
            "P1",
            "CPU_CLOCK_FLOOR_PINNED",
            "轻载/低刷帧下 CPU 频率持续维持高位（≥2000 MHz）",
            f"{len(pinned_ticks)}/{len(ticks)} 采样点 ({ratio}%) 满足 perf>=2000MHz 且 gpu_busy<=10%、user_cpu<=20%",
            "检查 `Opd2515ThermalPower.cpp` 的 `uiFloorIdx` 触发/衰减窗口，以及是否有低频动画持续触发 `swap`。",
        )

    # 4. Per-phase checks
    for ph in phases:
        pname = ph["name"]
        tmax = (ph.get("tsens_max_c") or {}).get("max")
        slope = ph.get("tsens_slope_c_per_min")
        press_max = ph.get("thermal_pressure_max", 0)
        kt_mean = (ph.get("kernel_task_cpu_pct") or {}).get("mean")
        kt_max = (ph.get("kernel_task_cpu_pct") or {}).get("max")
        gbusy_mean = (ph.get("gpu_busy_pct") or {}).get("mean")
        gbusy_max = (ph.get("gpu_busy_pct") or {}).get("max")
        ifpc_min = (ph.get("gpu_ifpc_pct") or {}).get("min")
        c4_mean = (ph.get("c4_pct") or {}).get("mean")
        swaps_mean = (ph.get("swaps_per_s") or {}).get("mean")
        pwr_mean = (ph.get("est_total_mw") or {}).get("mean")
        pwr_max = (ph.get("est_total_mw") or {}).get("max")
        mem_free_min = (ph.get("mem_free_pct") or {}).get("min")
        decomp_max = (ph.get("decompressions_per_s") or {}).get("max")
        bat_max = (ph.get("bat_c") or {}).get("max")

        if tmax is not None and tmax >= 78.0:
            sev = "P0" if tmax >= 88.0 else "P1"
            add(
                sev,
                "THERMAL_HIGH_DIE",
                f"阶段 `{pname}` 芯片峰值温度偏高（{tmax:.1f}°C）",
                f"max={tmax:.1f}°C, slope={slope} °C/min, pressure_max={press_max}, est_power mean/max={pwr_mean}/{pwr_max} mW, zones={ph.get('zones_max_c')}",
                "结合该阶段 `top_apps`、`kernel_task`、`gpu_busy` 及 `spikes/` 中 `sample` 栈定位主热源。",
                phase=pname,
            )
            if press_max <= 1 and tmax >= 85.0:
                add(
                    "P1",
                    "THERMAL_PRESSURE_LAG",
                    f"阶段 `{pname}` 高温下温控档位响应滞后",
                    f"tsens_max={tmax:.1f}°C 但 thermalPressure={press_max}, bat_c_max={bat_max}°C",
                    "检查 `Opd2515PowerProto.h` `diePressureStep` 门槛与 `shellGear`（`bat_c + 2°C`）滞后是否过慢。",
                    phase=pname,
                )
        elif slope is not None and slope >= 18.0 and ph.get("duration_s", 0) >= 12.0:
            add(
                "P1",
                "THERMAL_FAST_RAMP",
                f"阶段 `{pname}` 温升斜率过快（+{slope:.1f}°C/min）",
                f"duration={ph['duration_s']}s, tsens={ph['tsens_max_c']}, est_power_mean={pwr_mean} mW",
                "持续运行极易冲过 85°C，优先查看该阶段 CPU/GPU 突发负载与 `sys trace` 200ms 曲线。",
                phase=pname,
            )

        if kt_mean is not None and kt_mean >= 35.0:
            sev = "P0" if kt_mean >= 70.0 else "P1"
            add(
                sev,
                "KERNEL_TASK_HIGH_CPU",
                f"阶段 `{pname}` `kernel_task` CPU 占比持续偏高",
                f"mean={kt_mean:.1f}%, max={kt_max:.1f}%, delta_time={ph.get('kernel_task_time_delta_s')}s / {ph.get('duration_s')}s, idlew_mean={(ph.get('kernel_task_idlew') or {}).get('mean')}",
                "排查内核态高频轮询（Wi-Fi worker、DWC3 usbcon、Buttons、触控、GPU IRQ/dwake）及 `0x0001d011` 固件日志。",
                phase=pname,
            )

        if gbusy_mean is not None and (gbusy_mean >= 35.0 or (gbusy_max is not None and gbusy_max >= 75.0)):
            sev = "P0" if gbusy_mean >= 60.0 else "P1"
            add(
                sev,
                "GPU_HIGH_UTILIZATION",
                f"阶段 `{pname}` Adreno 829 GPU 渲染负载偏高",
                f"gpu_busy mean/max={gbusy_mean:.1f}/{gbusy_max:.1f}%, ifpc_min={ifpc_min}%, gpu_mhz={ph.get('gpu_mhz')}, swaps/s={swaps_mean}",
                "检查 Electron/Chromium 渲染进程（`Helper (GPU)` / `Renderer`）、`--disable-features=MacWebContentsOcclusion` 与 `WindowServer` 合成帧率。",
                phase=pname,
            )

        if c4_mean is not None and c4_mean < 50.0 and (gbusy_mean or 0) < 20.0 and "idle" in pname.lower():
            add(
                "P1",
                "IDLE_LOW_C4",
                f"轻载阶段 `{pname}` C4 驻留偏低",
                f"c4_mean={c4_mean:.1f}%, swaps/s={swaps_mean}, kernel_task_mean={kt_mean}%",
                "检查是否有后台动画、定时器唤醒或 `ui_skip` 阻止核心进入 C4。",
                phase=pname,
            )

        if mem_free_min is not None and mem_free_min <= 18.0:
            add(
                "P1",
                "MEMORY_PRESSURE_LOW_FREE",
                f"阶段 `{pname}` 可用内存偏低（{mem_free_min:.0f}%）",
                f"mem_free_min={mem_free_min:.0f}%, compressor_mb={ph.get('mem_compressor_mb')}, decomp_max={decomp_max}/s",
                "多进程 Electron 应用在 12 GiB 上易触发压缩器抖动，核对各应用进程树 RSS。",
                phase=pname,
            )

        # App CPU runaway
        for app in ph.get("top_apps") or []:
            if app["mean_cpu_pct"] >= 60.0 or app["max_cpu_pct"] >= 150.0:
                sev = "P0" if app["mean_cpu_pct"] >= 140.0 else "P1"
                add(
                    sev,
                    "APP_TREE_HIGH_CPU",
                    f"阶段 `{pname}` 应用进程树 `{app['app']}` 消耗大量 CPU",
                    f"mean={app['mean_cpu_pct']:.1f}%, max={app['max_cpu_pct']:.1f}%, rss={app['mean_rss_mb']} MB, procs={app['max_procs']}, hot_roles={app['hot_roles']}",
                    f"重点查看 `{app['app']}` 热点子进程在 `spikes/` 中的 `sample` 调用栈与 I/O/渲染行为。",
                    phase=pname,
                )

        # Display perf anomalies
        fb = (ph.get("extra") or {}).get("fb_perf") or {}
        if fb:
            if fb.get("scan_ovl", 0) > 0:
                add("P0", "DISPLAY_SCAN_OVERLAP", f"阶段 `{pname}` 出现 DPU scan_ovl", str(fb), "检查 DPU13 latch/flip 同步。", phase=pname)
            elif (fb.get("fps") or 0) >= 10.0 and ((fb.get("jank16ms") or 0) > 3 or (fb.get("fps_p99_ms") or 0) > 16.0):
                add(
                    "P2",
                    "DISPLAY_JANK",
                    f"阶段 `{pname}` 存在明显掉帧/卡顿",
                    f"fps={fb.get('fps')}, distinct_fps={fb.get('distinct_fps')}, p99={fb.get('fps_p99_ms')}ms, jank16ms={fb.get('jank16ms')}, fence_max_us={fb.get('fence_max_us')}, latch_max_us={fb.get('latch_max_us')}",
                    "fence_max_us>8000 归因 GPU；latch_max_us>2000 归因 DPU；否则归因 CPU 调度/WindowServer。",
                    phase=pname,
                )

    # 5. Wi-Fi dbglog / scan storm
    wifi_delta = inv.get("wifi_delta") or {}
    if wifi_delta.get("dbglog_0x1d011", 0) > 100:
        add(
            "P1",
            "WIFI_DBGLOG_STORM",
            "WCN7750 `0x0001d011` 固件调试日志持续增长",
            f"delta={wifi_delta['dbglog_0x1d011']} packets",
            "确认 T3 补丁已生效（默认下发 `WMI_DBGLOG_CFG` 静音），或是否有外部命令打开了 `s6 wifi diag`。",
        )
    if wifi_delta.get("scan", 0) >= 6:
        add(
            "P2",
            "WIFI_FREQUENT_SCAN",
            "测试窗口内 Wi-Fi 后台扫描次数较多",
            f"scan_delta={wifi_delta['scan']}",
            "频繁全信道扫描会推高射频唤醒与 `airportd` CPU，注意结合位置/网络环境复核。",
        )

    # 6. Sleep assertions
    assertions = meta.get("assertions_summary") or {}
    if assertions.get("caffeinate"):
        add(
            "INFO",
            "ASSERTION_CAFFEINATE",
            "检测到 `caffeinate` 常驻阻止系统/显示休眠",
            f"caffeinate_pid={assertions.get('caffeinate_pid')}",
            "日常使用时若无需防息屏，可关闭 `caffeinate` 以允许正常息屏降温。",
        )
    if assertions.get("coreaudiod_prevent"):
        add(
            "INFO",
            "ASSERTION_COREAUDIOD",
            "`coreaudiod` 持续持有 PreventUserIdleSystemSleep",
            str(assertions.get("coreaudiod_prevent")),
            "若无实际音频播放，排查持有音频输出上下文的进程（如 PID 所属 App）。",
        )

    # 7. Deduplicate & sort
    order = {"P0": 0, "P1": 1, "P2": 2, "INFO": 3}
    findings.sort(key=lambda f: (order.get(f["severity"], 9), f["code"], f["phase"]))
    return findings


def extract_preconditions(report: dict[str, Any]) -> dict[str, Any]:
    """Return normalized precondition snapshot (with backward-compatible fallback)."""
    meta = report.get("meta") or {}
    inv = meta.get("invariants") or {}
    pre = dict(meta.get("preconditions") or {})
    gpu_s = inv.get("gpu_start") or {}
    gpu_ifpc_s = inv.get("gpu_ifpc_start") or {}
    tg_s = inv.get("thermal_gov_start") or {}
    if "gpu_dcvs" not in pre and "dcvs" in gpu_s:
        pre["gpu_dcvs"] = int(gpu_s["dcvs"])
    if "gpu_ifpc" not in pre and "ifpc" in gpu_s:
        pre["gpu_ifpc"] = int(gpu_s["ifpc"])
    if "gpu_ifpc_mode" not in pre and gpu_ifpc_s.get("mode"):
        pre["gpu_ifpc_mode"] = str(gpu_ifpc_s["mode"])
    if "gpu_idle_util" not in pre and inv.get("gpu_idle_util_start") is not None:
        pre["gpu_idle_util"] = int(inv["gpu_idle_util_start"])
    if "agx_rtnc" not in pre and inv.get("agx_rtnc_start") is not None:
        pre["agx_rtnc"] = int(inv["agx_rtnc_start"])
    if "opd2515_fb_idle_fps" not in pre and inv.get("fb_idle_fps_start") is not None:
        pre["opd2515_fb_idle_fps"] = int(inv["fb_idle_fps_start"])
    if "colorspace" not in pre and meta.get("colorspace"):
        pre["colorspace"] = str(meta["colorspace"])
    if "thermal_gov" not in pre and "gov" in tg_s:
        pre["thermal_gov"] = int(tg_s["gov"])
    if "sample_on_spike" not in pre and "sample_on_spike" in meta:
        pre["sample_on_spike"] = bool(meta["sample_on_spike"])
    if "interval_s" not in pre and "interval_s" in meta:
        pre["interval_s"] = meta["interval_s"]
    if "with_serial" not in pre and "with_serial" in meta:
        pre["with_serial"] = bool(meta["with_serial"])
    return pre


def diff_runs(base: dict[str, Any], curr: dict[str, Any]) -> dict[str, Any]:
    """Compare two `report.json` dicts phase-by-phase with precondition contamination checks."""
    base_meta = base.get("meta") or {}
    curr_meta = curr.get("meta") or {}
    base_pre = extract_preconditions(base)
    curr_pre = extract_preconditions(curr)

    warnings: list[dict[str, str]] = []
    critical_keys = (
        "gpu_dcvs",
        "gpu_ifpc",
        "gpu_ifpc_mode",
        "gpu_idle_util",
        "agx_rtnc",
        "opd2515_fb_idle_fps",
        "colorspace",
        "freq_gov",
        "thermal_gov",
        "ddr_auto",
        "ddr_kbps",
        "idle_mode",
        "sample_on_spike",
        "chg_susp",
    )
    for k in critical_keys:
        if k in base_pre and k in curr_pre and base_pre[k] is not None and curr_pre[k] is not None:
            if base_pre[k] != curr_pre[k]:
                warnings.append(
                    {
                        "code": "PRECONDITION_MISMATCH",
                        "severity": "ERROR",
                        "key": k,
                        "message": f"关键前置状态 `{k}` 不一致: Baseline={base_pre[k]} vs Current={curr_pre[k]}（不可直接归因对比）",
                    }
                )
    for label, s_meta, s_pre in (("Baseline", base_meta, base_pre), ("Current", curr_meta, curr_pre)):
        b_iso = s_meta.get("battery_isolation") or {}
        b_susp = s_meta.get("batt_suspend") or {}
        if b_iso.get("total_ticks", 0) > 0:
            expect_pure = bool(b_susp.get("requested")) or s_pre.get("chg_susp") == 1 or bool(b_iso.get("mixed_chg_susp"))
            if expect_pure and not b_iso.get("all_pure_battery"):
                warnings.append(
                    {
                        "code": "BATTERY_ISOLATION_BROKEN",
                        "severity": "ERROR",
                        "key": "chg_susp",
                        "message": (
                            f"{label} 纯电池隔离校验失败: pure={b_iso.get('pure_battery_ticks')}/{b_iso.get('total_ticks')} "
                            f"(chg_susp={b_iso.get('chg_susp_ticks')}/{b_iso.get('total_ticks')}, "
                            f"max_usb_in_mw={b_iso.get('max_usb_in_mw')} mW，存在 USB 供电混入)"
                        ),
                    }
                )
    minor_keys = ("interval_s", "usb_online", "with_serial")
    for k in minor_keys:
        if k in base_pre and k in curr_pre and base_pre[k] is not None and curr_pre[k] is not None:
            if base_pre[k] != curr_pre[k]:
                warnings.append(
                    {
                        "code": "PRECONDITION_DRIFT",
                        "severity": "WARN",
                        "key": k,
                        "message": f"采样条件 `{k}` 不一致: Baseline={base_pre[k]} vs Current={curr_pre[k]}",
                    }
                )
    if base_pre.get("bl_pct") is not None and curr_pre.get("bl_pct") is not None:
        if abs(float(base_pre["bl_pct"]) - float(curr_pre["bl_pct"])) >= 10.0:
            warnings.append(
                {
                    "code": "PRECONDITION_DRIFT",
                    "severity": "WARN",
                    "key": "bl_pct",
                    "message": f"背光亮度差异 ≥10%: Baseline={base_pre['bl_pct']}% vs Current={curr_pre['bl_pct']}%",
                }
            )
    if base_meta.get("build_info") and curr_meta.get("build_info") and base_meta["build_info"] != curr_meta["build_info"]:
        warnings.append(
            {
                "code": "BUILD_MISMATCH",
                "severity": "WARN",
                "key": "build_info",
                "message": "内核构建版本不同（若为修复前后 A/B 对比属正常，请确认仅改动目标变量）",
            }
        )

    base_phases = {p["name"]: p for p in base.get("phases") or []}
    curr_phases = {p["name"]: p for p in curr.get("phases") or []}
    all_names = list(dict.fromkeys(list(base_phases.keys()) + list(curr_phases.keys())))

    def _d(a: float | None, b: float | None) -> float | None:
        if a is None or b is None:
            return None
        return round(b - a, 2)

    def _g(d: dict[str, Any], path: tuple[str, ...]) -> float | None:
        cur: Any = d
        for k in path:
            if not isinstance(cur, dict):
                return None
            cur = cur.get(k)
        return float(cur) if cur is not None else None

    phase_diffs = []
    for name in all_names:
        bp = base_phases.get(name, {})
        cp = curr_phases.get(name, {})
        bdur = float(bp.get("duration_s") or 0.0)
        cdur = float(cp.get("duration_s") or 0.0)
        if name in base_phases and name in curr_phases and bdur >= 4.0 and cdur >= 4.0:
            ratio = max(bdur, cdur) / min(bdur, cdur)
            if ratio >= 1.8:
                warnings.append(
                    {
                        "code": "DURATION_SKEW",
                        "severity": "WARN",
                        "key": name,
                        "message": f"阶段 `{name}` 时长差异过大: {bdur:.1f}s vs {cdur:.1f}s ({ratio:.1f}×)，均值可能受空载尾期稀释",
                    }
                )
        metrics = {
            "tsens_max_c": (_g(bp, ("tsens_max_c", "max")), _g(cp, ("tsens_max_c", "max"))),
            "tsens_mean_c": (_g(bp, ("tsens_max_c", "mean")), _g(cp, ("tsens_max_c", "mean"))),
            "slope_c_per_min": (_g(bp, ("tsens_slope_c_per_min",)), _g(cp, ("tsens_slope_c_per_min",))),
            "est_total_mw_mean": (_g(bp, ("est_total_mw", "mean")), _g(cp, ("est_total_mw", "mean"))),
            "kernel_task_cpu_mean": (_g(bp, ("kernel_task_cpu_pct", "mean")), _g(cp, ("kernel_task_cpu_pct", "mean"))),
            "gpu_busy_mean": (_g(bp, ("gpu_busy_pct", "mean")), _g(cp, ("gpu_busy_pct", "mean"))),
            "c4_pct_mean": (_g(bp, ("c4_pct", "mean")), _g(cp, ("c4_pct", "mean"))),
            "mem_free_pct_min": (_g(bp, ("mem_free_pct", "min")), _g(cp, ("mem_free_pct", "min"))),
            "launch_first_frame_ms": (_g(bp, ("extra", "launch", "first_frame_ms")), _g(cp, ("extra", "launch", "first_frame_ms"))),
            "launch_settle_ms": (_g(bp, ("extra", "launch", "settle_ms")), _g(cp, ("extra", "launch", "settle_ms"))),
        }
        phase_diffs.append(
            {
                "phase": name,
                "in_base": name in base_phases,
                "in_curr": name in curr_phases,
                "duration_s": {"base": bdur if name in base_phases else None, "curr": cdur if name in curr_phases else None},
                "metrics": {
                    k: {"base": bv, "curr": cv, "delta": _d(bv, cv)}
                    for k, (bv, cv) in metrics.items()
                    if bv is not None or cv is not None
                },
            }
        )
    comparable = not any(w["severity"] == "ERROR" for w in warnings)
    return {
        "base_tag": base_meta.get("tag"),
        "curr_tag": curr_meta.get("tag"),
        "base_build": base_meta.get("build_info"),
        "curr_build": curr_meta.get("build_info"),
        "comparable": comparable,
        "preconditions": {"base": base_pre, "curr": curr_pre},
        "warnings": warnings,
        "phases": phase_diffs,
    }


# ---------------------------------------------------------------------------
# Kernel thread profiling (`taskinfo --threads 0` + `spindump` + `atos`)
# ---------------------------------------------------------------------------

_TI_TID_RE = re.compile(r"thread ID:\s+(0x[0-9a-fA-F]+)\s*/\s*(\d+)")
_TI_NAME_RE = re.compile(r'thread name:\s+"(.*)"')
_TI_TIME_RE = re.compile(r"user/system time:\s+([0-9.]+)\s+s\s*/\s*([0-9.]+)\s+s")
_SD_KERNEL_IMG_RE = re.compile(
    r"\*(0x[0-9a-fA-F]+)\s*-\s*0x[0-9a-fA-F]+\s+__kernel__.*?<([0-9A-Fa-f\-]+)>\s*__TEXT_EXEC"
)
_SD_THREAD_RE = re.compile(
    r"^\s*Thread\s+(0x[0-9a-fA-F]+)\b.*?(?:(\d+)\s+samples)?(?:.*?cpu time\s+<?([0-9.]+)s)?"
)
_SD_FRAME_RE = re.compile(r"^\s*\*?(\d+)\s+.*?\(__kernel__\s*\+\s*(\d+)\)(?:.*?\((running|runnable)\))?")


def parse_taskinfo_threads(text: str) -> dict[str, dict[str, Any]]:
    """Parse `taskinfo --threads 0` output into `{tid_hex: {tid, name, time_s, is_idle}}`."""
    out: dict[str, dict[str, Any]] = {}
    tid: str | None = None
    name = "<unnamed>"
    for ln in text.splitlines():
        mt = _TI_TID_RE.search(ln)
        if mt:
            tid = mt.group(1).lower()
            name = "<unnamed>"
            continue
        if tid is None:
            continue
        mn = _TI_NAME_RE.search(ln)
        if mn:
            name = mn.group(1) or "<unnamed>"
            continue
        mu = _TI_TIME_RE.search(ln)
        if mu and "current threads" not in ln and "terminated threads" not in ln:
            t_s = float(mu.group(1)) + float(mu.group(2))
            out[tid] = {
                "tid": tid,
                "name": name,
                "time_s": round(t_s, 4),
                "is_idle": name.startswith("idle #"),
            }
            tid = None
    return out


def compute_kernel_thread_deltas(
    before: dict[str, dict[str, Any]],
    after: dict[str, dict[str, Any]],
    elapsed_s: float,
    top_n: int = 12,
) -> dict[str, Any]:
    """Compute per-thread delta CPU & cumulative shares (excluding `idle #N` threads)."""
    span = max(0.1, float(elapsed_s))
    rows: list[dict[str, Any]] = []
    tot_delta = 0.0
    tot_cum = 0.0
    idle_count = 0
    for tid, cur in after.items():
        if cur.get("is_idle"):
            idle_count += 1
            continue
        prev_t = before.get(tid, cur)["time_s"]
        d = max(0.0, cur["time_s"] - prev_t)
        tot_delta += d
        tot_cum += cur["time_s"]
        rows.append(
            {
                "tid": tid,
                "name": cur["name"],
                "delta_s": round(d, 4),
                "cpu_pct": round((d / span) * 100.0, 2),
                "cum_s": round(cur["time_s"], 2),
            }
        )
    for r in rows:
        r["share_of_delta_pct"] = round((r["delta_s"] / tot_delta) * 100.0, 1) if tot_delta > 0 else 0.0
        r["share_of_cum_pct"] = round((r["cum_s"] / tot_cum) * 100.0, 1) if tot_cum > 0 else 0.0

    rows.sort(key=lambda r: (r["delta_s"], r["cum_s"]), reverse=True)
    top_rows = rows[: max(1, top_n)]
    top5_delta = round(sum(r["share_of_delta_pct"] for r in top_rows[:5]), 1)
    topn_delta = round(sum(r["share_of_delta_pct"] for r in top_rows), 1)
    topn_cum = round(sum(r["share_of_cum_pct"] for r in top_rows), 1)
    return {
        "elapsed_s": span,
        "total_threads": len(after),
        "idle_threads": idle_count,
        "non_idle_threads": len(rows),
        "total_non_idle_delta_s": round(tot_delta, 3),
        "total_non_idle_cpu_pct": round((tot_delta / span) * 100.0, 2),
        "total_non_idle_cum_s": round(tot_cum, 2),
        "top5_closure_delta_pct": min(100.0, top5_delta),
        "topn_closure_delta_pct": min(100.0, topn_delta),
        "topn_closure_cum_pct": min(100.0, topn_cum),
        "closed_80pct": topn_delta >= 80.0 or (tot_delta == 0 and topn_cum >= 80.0),
        "threads": top_rows,
    }


def parse_spindump_kernel(
    text: str,
    target_tids: set[str] | None = None,
    max_frames: int = 8,
) -> dict[str, Any]:
    """Extract `__kernel__` `__TEXT_EXEC` base/UUID and hottest kernel offsets per thread."""
    uuid = ""
    text_exec_slid: int | None = None
    mi = _SD_KERNEL_IMG_RE.search(text)
    if mi:
        text_exec_slid = int(mi.group(1), 16)
        uuid = mi.group(2).upper()

    want = {t.lower() for t in target_tids} if target_tids else None
    threads: dict[str, dict[str, Any]] = {}
    cur_tid: str | None = None
    for ln in text.splitlines():
        if not ln.strip():
            cur_tid = None
            continue
        if ln.startswith("Binary Images:"):
            break
        mt = _SD_THREAD_RE.match(ln)
        if mt and "Thread " in ln:
            tid = mt.group(1).lower()
            if want is not None and tid not in want:
                cur_tid = None
                continue
            cur_tid = tid
            threads[tid] = {
                "tid": tid,
                "samples": int(mt.group(2)) if mt.group(2) else 0,
                "cpu_time_s": float(mt.group(3)) if mt.group(3) else None,
                "frames": [],
                "_running": {},
                "_all": {},
            }
            continue
        if cur_tid is not None:
            mf = _SD_FRAME_RE.match(ln)
            if mf:
                cnt = int(mf.group(1))
                off = int(mf.group(2))
                state = (mf.group(3) or "").strip("()")
                entry = threads[cur_tid]
                if state == "running":
                    entry["_running"][off] = entry["_running"].get(off, 0) + cnt
                entry["_all"][off] = max(entry["_all"].get(off, 0), cnt)

    for entry in threads.values():
        chosen: list[dict[str, Any]] = []
        seen_offs: set[int] = set()
        for off, cnt in sorted(entry["_running"].items(), key=lambda kv: kv[1], reverse=True):
            chosen.append({"offset": off, "samples": cnt, "state": "running"})
            seen_offs.add(off)
            if len(chosen) >= max_frames:
                break
        if len(chosen) < max_frames:
            for off, cnt in sorted(entry["_all"].items(), key=lambda kv: kv[1], reverse=True):
                if off in seen_offs:
                    continue
                chosen.append({"offset": off, "samples": cnt, "state": "stack"})
                seen_offs.add(off)
                if len(chosen) >= max_frames:
                    break
        entry["frames"] = chosen
        del entry["_running"]
        del entry["_all"]

    return {"uuid": uuid, "text_exec_slid": text_exec_slid, "threads": threads}


def load_scenario(path: Path, variables: dict[str, str] | None = None) -> dict[str, Any]:
    raw_text = path.read_text(encoding="utf-8")
    data = json.loads(raw_text)
    defaults = data.get("vars") or {}
    merged = {str(k): str(v) for k, v in defaults.items()}
    if variables:
        merged.update(variables)

    def _subst(obj: Any) -> Any:
        if isinstance(obj, str):
            for k, v in merged.items():
                obj = obj.replace(f"{{{{{k}}}}}", v)
            return obj
        if isinstance(obj, list):
            return [_subst(x) for x in obj]
        if isinstance(obj, dict):
            return {k: _subst(v) for k, v in obj.items()}
        return obj

    resolved = _subst(data)
    if "phases" not in resolved or not isinstance(resolved["phases"], list):
        raise ValueError(f"Scenario {path} missing 'phases' list")
    return resolved


def parse_assertions_summary(text: str) -> dict[str, Any]:
    out: dict[str, Any] = {"caffeinate": False, "caffeinate_pid": None, "coreaudiod_prevent": None, "owners": []}
    for line in text.splitlines():
        mc = re.search(r"pid\s+(\d+)\(caffeinate\)", line)
        if mc:
            out["caffeinate"] = True
            out["caffeinate_pid"] = int(mc.group(1))
        ma = re.search(r"pid\s+(\d+)\(coreaudiod\).*PreventUserIdleSystemSleep", line)
        if ma:
            out["coreaudiod_prevent"] = line.strip()
        mo = re.search(r"pid\s+(\d+)\(([^)]+)\).*?(Prevent\w+|NoIdleSleepAssertion)", line)
        if mo:
            entry = f"{mo.group(2)}({mo.group(1)}):{mo.group(3)}"
            if entry not in out["owners"]:
                out["owners"].append(entry)
    return out


# ---------------------------------------------------------------------------
# Spike detector (used live during run/watch)
# ---------------------------------------------------------------------------


@dataclass
class SpikeConfig:
    temp_warn_c: float = 72.0
    temp_ramp_c: float = 8.0
    temp_ramp_window_s: float = 20.0
    pressure_warn: int = 2
    gpu_busy_warn_pct: float = 65.0
    kernel_cpu_warn_pct: float = 80.0
    app_cpu_warn_pct: float = 150.0
    mem_free_warn_pct: float = 15.0
    sustained_ticks: int = 3
    cooldown_s: float = 30.0


@dataclass
class SpikeDetector:
    cfg: SpikeConfig = field(default_factory=SpikeConfig)
    last_trigger_ts: float = 0.0
    _gpu_streak: int = 0
    _kt_streak: int = 0
    _app_streak: int = 0
    _temp_hist: list[tuple[float, float]] = field(default_factory=list)
    _base_smmu_err: int | None = None

    def check(self, tick: dict[str, Any]) -> str | None:
        ts = float(tick["host_ts"])
        if self._base_smmu_err is None:
            self._base_smmu_err = int(tick.get("smmu_err") or 0)
        reasons: list[str] = []

        smmu = int(tick.get("smmu_err") or 0)
        if smmu > self._base_smmu_err:
            reasons.append(f"smmu_err {self._base_smmu_err}->{smmu}")

        tmax = (tick.get("thermal") or {}).get("max_c")
        if tmax is not None:
            tf = float(tmax)
            if tf >= self.cfg.temp_warn_c:
                reasons.append(f"tsens_max_c={tf:.1f}>={self.cfg.temp_warn_c}")
            self._temp_hist.append((ts, tf))
            cutoff = ts - self.cfg.temp_ramp_window_s
            self._temp_hist = [(t, v) for (t, v) in self._temp_hist if t >= cutoff]
            if len(self._temp_hist) >= 2:
                delta = tf - self._temp_hist[0][1]
                if delta >= self.cfg.temp_ramp_c:
                    reasons.append(f"temp_ramp=+{delta:.1f}C/{ts - self._temp_hist[0][0]:.0f}s")

        press = int((tick.get("cpu") or {}).get("pressure") or 0)
        if press >= self.cfg.pressure_warn:
            reasons.append(f"thermal_pressure={press}")

        gbusy = float((tick.get("gpu") or {}).get("busy_pct") or 0)
        self._gpu_streak = self._gpu_streak + 1 if gbusy >= self.cfg.gpu_busy_warn_pct else 0
        if self._gpu_streak >= self.cfg.sustained_ticks:
            reasons.append(f"gpu_busy={gbusy:.0f}%x{self._gpu_streak}")

        kt = float(((tick.get("kernel_task") or {}).get("cpu_pct")) or 0)
        self._kt_streak = self._kt_streak + 1 if kt >= self.cfg.kernel_cpu_warn_pct else 0
        if self._kt_streak >= self.cfg.sustained_ticks:
            reasons.append(f"kernel_task={kt:.0f}%x{self._kt_streak}")

        hot_app = None
        for g in tick.get("app_trees") or []:
            if g["app"] not in ("top", "ps", "sh") and g["cpu_pct"] >= self.cfg.app_cpu_warn_pct:
                hot_app = g
                break
        self._app_streak = self._app_streak + 1 if hot_app is not None else 0
        if self._app_streak >= self.cfg.sustained_ticks and hot_app is not None:
            reasons.append(f"app_{hot_app['app']}={hot_app['cpu_pct']:.0f}%x{self._app_streak}")

        mf = tick.get("mem_free_pct")
        if mf is not None and float(mf) <= self.cfg.mem_free_warn_pct:
            reasons.append(f"mem_free={mf}%<={self.cfg.mem_free_warn_pct}%")

        if reasons and (ts - self.last_trigger_ts) >= self.cfg.cooldown_s:
            self.last_trigger_ts = ts
            return "; ".join(reasons)
        return None
