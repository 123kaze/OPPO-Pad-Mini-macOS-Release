#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""OPD2515 Daily-Usage Automated Testing & Workload Monitoring Framework.

Zero third-party dependencies (Python 3 stdlib on Mac host; pure POSIX `/bin/sh`
collector on the tablet — avoids tablet CLT Python subprocess EBADF issues).
Reuses `scripts/pad_ui.py` (`PadUI`), `scripts/device_lease.py`, and
`scripts/ui_harness.py` (`discover_en1_ssh_target`).

Modes:
  run             Execute a declarative daily-usage scenario JSON (`exclusive-ui` lease).
  watch           Passive SSH-only live monitor (`shared-ro` lease, zero UI disturbance).
  analyze         Re-run root-cause attribution & regenerate summary.md + report.html.
  diff            Phase-by-phase regression diff between two run directories.
  list-scenarios  List built-in scenarios in `scripts/scenarios/`.

Examples:
  # Passive 60s monitor while using apps normally on the pad
  python3 scripts/daily_workload.py watch --tag app-manual --duration 60

  # Run lightweight idle baseline scenario
  python3 scripts/daily_workload.py run baseline_light --tag idle-01

  # Run app launch matrix scenario
  python3 scripts/daily_workload.py run app_launch_matrix --tag matrix-01

  # Diff two runs (with strict precondition parity check)
  python3 scripts/daily_workload.py diff out/daily-workload/before out/daily-workload/after --strict
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import os
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = Path(__file__).resolve().parent
SCENARIOS_DIR = SCRIPTS_DIR / "scenarios"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from daily_workload_lib import (  # noqa: E402
    SpikeConfig,
    SpikeDetector,
    aggregate_app_trees,
    compute_kernel_thread_deltas,
    diagnose_run,
    diff_pm_idle,
    diff_runs,
    evaluate_battery_isolation,
    load_scenario,
    parse_agx_rtnc,
    parse_assertions_summary,
    parse_colorspace_status,
    parse_ddr_status,
    parse_fb_idle_fps,
    parse_fb_perf,
    parse_gpu_idle_util,
    parse_gpu_ifpc_status,
    parse_gpu_status,
    parse_pm_idle,
    parse_ps_lines,
    parse_spindump_kernel,
    parse_sys_snap,
    parse_sys_trace,
    parse_taskinfo_threads,
    parse_thermal_gov,
    parse_tick_block,
    parse_wifi_status,
    summarize_phase,
)
from daily_workload_report import (  # noqa: E402
    render_diff_md,
    render_kernel_profile_md,
    render_report_html,
    render_summary_md,
)
from device_lease import DeviceLease, EXIT_BUSY, LeaseBusyError  # noqa: E402
from pad_ui import PadUI, PadUIError  # noqa: E402
from ui_harness import discover_en1_ssh_target  # noqa: E402

# ---------------------------------------------------------------------------
# SSH helpers (independent of PadUI so background collector never blocks HID)
# ---------------------------------------------------------------------------


def resolve_ssh_target(host_override: str | None, wait_sec: float = 10.0) -> tuple[str, bool]:
    """Return (ssh_user_at_host, is_ipv6)."""
    if host_override:
        t = host_override if "@" in host_override else f"macos@{host_override}"
        is_v6 = "%" in t or t.count(":") >= 2
        return t, is_v6
    env_host = os.environ.get("OPD2515_SSH_HOST")
    if env_host:
        t = env_host if "@" in env_host else f"macos@{env_host}"
        is_v6 = "%" in t or t.count(":") >= 2
        return t, is_v6
    iface, addr = discover_en1_ssh_target(wait_sec)
    if not addr:
        raise RuntimeError(f"Could not discover tablet USB-C ECM en1 IPv6 SSH target (iface={iface})")
    return f"macos@{addr}", True


def ssh_cmd_prefix(target: str, is_ipv6: bool, ctl_sock: str | None = None) -> list[str]:
    cmd = ["ssh"]
    if is_ipv6:
        cmd.append("-6")
    cmd += [
        "-o", "BatchMode=yes",
        "-o", "StrictHostKeyChecking=no",
        "-o", "UserKnownHostsFile=/dev/null",
        "-o", "ConnectTimeout=6",
        "-o", "LogLevel=ERROR",
    ]
    if ctl_sock:
        cmd += [
            "-o", "ControlMaster=auto",
            "-o", f"ControlPath={ctl_sock}",
            "-o", "ControlPersist=60",
        ]
    cmd.append(target)
    return cmd


def ssh_quick(
    target: str,
    is_ipv6: bool,
    remote_cmd: str,
    *,
    ctl_sock: str | None = None,
    timeout: float = 15.0,
) -> tuple[int, str, str]:
    p = subprocess.run(
        ssh_cmd_prefix(target, is_ipv6, ctl_sock) + [remote_cmd],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )
    return p.returncode, p.stdout, p.stderr


# ---------------------------------------------------------------------------
# Remote persistent POSIX streaming collector
# ---------------------------------------------------------------------------

def _build_remote_collector_script(interval_s: int, top_n: int, session_id: str) -> str:
    # Pure POSIX sh + mkfifo + awk + standard macOS tools; records exact PIDs of top & awk
    # so both trap cleanup and host-side stop() kill the entire pipeline with zero orphans.
    return f"""
set -u
IV={max(1, int(interval_s))}
TOPN={max(5, int(top_n))}
SID="{session_id}"
TOP_FILE="/tmp/opd_dw_${{SID}}_top.txt"
TOP_FIFO="/tmp/opd_dw_${{SID}}_top.fifo"
PID_FILE="/tmp/opd_dw_${{SID}}.pids"
TOP_PID=""
AWK_PID=""
cleanup() {{
  [ -n "$TOP_PID" ] && kill -TERM "$TOP_PID" 2>/dev/null || true
  [ -n "$AWK_PID" ] && kill -TERM "$AWK_PID" 2>/dev/null || true
  pkill -P $$ 2>/dev/null || true
  rm -f "$TOP_FILE" "$TOP_FILE.tmp" "$TOP_FIFO" "$PID_FILE" 2>/dev/null || true
}}
trap cleanup EXIT INT TERM HUP

rm -f "$TOP_FIFO" "$TOP_FILE" "$TOP_FILE.tmp" "$PID_FILE"
mkfifo "$TOP_FIFO" || exit 1

awk -v out="$TOP_FILE" '
  /^Processes:/ {{
    if (buf != "") {{
      tmp = out ".tmp"
      printf "%s", buf > tmp
      close(tmp)
      system("mv -f " tmp " " out)
    }}
    buf = $0 "\\n"
    next
  }}
  {{ buf = buf $0 "\\n" }}
' < "$TOP_FIFO" &
AWK_PID=$!

top -R -F -l 0 -s "$IV" -n "$TOPN" -d -stats pid,command,cpu,time,csw,idlew,power,mem,cmprs > "$TOP_FIFO" 2>/dev/null &
TOP_PID=$!

printf "%s %s %s\\n" "$$" "$TOP_PID" "$AWK_PID" > "$PID_FILE"

# Brief warmup so the first tick has a chance to see top's frame 1
sleep 1

while true; do
  if ! printf "@@TICK_BEGIN\\n"; then exit 0; fi
  printf "@@HW\\n"
  /Users/macos/bin/opd-hw-check --json 2>/dev/null || /usr/local/bin/opd-hw-check --json 2>/dev/null || echo '{{}}'
  printf "\\n@@TOP\\n"
  cat "$TOP_FILE" 2>/dev/null || true
  printf "@@PS\\n"
  ps -axo pid=,ppid=,pcpu=,rss=,time=,args= 2>/dev/null || true
  printf "@@VM\\n"
  vm_stat 2>/dev/null | grep -E 'Pages (free|active|inactive|wired|stored in compressor|occupied by compressor)|Compressions|Decompressions|Pageins|Pageouts|Swapins|Swapouts' || true
  printf "@@MEMP\\n"
  memory_pressure -Q 2>/dev/null | tail -n 1 || true
  printf "@@NET\\n"
  netstat -ibn -I en0 2>/dev/null | awk 'NR==1 || /Link#/{{print}}' || true
  printf "@@APPS\\n"
  lsappinfo front 2>/dev/null || true
  echo "---"
  lsappinfo visibleProcessList 2>/dev/null || true
  if ! printf "@@TICK_END\\n"; then exit 0; fi
  sleep "$IV" || exit 0
done
"""


class StreamCollector:
    """Background thread consuming framed telemetry ticks over one dedicated SSH stream."""

    def __init__(
        self,
        target: str,
        is_ipv6: bool,
        *,
        interval_s: int,
        top_n: int,
        ticks_path: Path,
        on_tick: Any | None = None,
        verbose: bool = False,
    ) -> None:
        self.target = target
        self.is_ipv6 = is_ipv6
        self.interval_s = max(1, int(interval_s))
        self.top_n = top_n
        self.ticks_path = ticks_path
        self.on_tick = on_tick
        self.verbose = verbose
        self.session_id = f"{os.getpid()}_{int(time.time())}"

        self._phase = "init"
        self._lock = threading.Lock()
        self._stop_ev = threading.Event()
        self._proc: subprocess.Popen[str] | None = None
        self._thread: threading.Thread | None = None
        self.ticks: list[dict[str, Any]] = []
        self.error: str | None = None

    def set_phase(self, name: str) -> None:
        with self._lock:
            self._phase = name

    def get_phase(self) -> str:
        with self._lock:
            return self._phase

    def start(self) -> None:
        self._thread = threading.Thread(target=self._run, name="dw-collector", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop_ev.set()
        proc = self._proc
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
            except OSError:
                pass
            try:
                proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                try:
                    proc.kill()
                except OSError:
                    pass
        if self._thread is not None:
            self._thread.join(timeout=5.0)
        # Belt-and-suspenders remote cleanup: ssh -T without a PTY may leave reparented
        # top/awk if terminated abruptly, so kill the recorded PIDs explicitly.
        try:
            ssh_quick(
                self.target,
                self.is_ipv6,
                f'f="/tmp/opd_dw_{self.session_id}.pids"; '
                f'if [ -f "$f" ]; then kill $(cat "$f") 2>/dev/null || true; fi; '
                f'rm -f /tmp/opd_dw_{self.session_id}*',
                timeout=6.0,
            )
        except Exception:
            pass

    def _run(self) -> None:
        script = _build_remote_collector_script(self.interval_s, self.top_n, self.session_id)
        cmd = ssh_cmd_prefix(self.target, self.is_ipv6, ctl_sock=None)[:-1] + [
            "-T",
            "-o", "ServerAliveInterval=5",
            "-o", "ServerAliveCountMax=3",
            self.target,
            "/bin/sh -s",
        ]
        try:
            proc = subprocess.Popen(
                cmd,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                bufsize=1,
            )
            self._proc = proc
            assert proc.stdin is not None and proc.stdout is not None
            proc.stdin.write(script)
            proc.stdin.close()

            in_tick = False
            cur_sec: str | None = None
            sections: dict[str, list[str]] = {}
            prev_tick: dict[str, Any] | None = None

            self.ticks_path.parent.mkdir(parents=True, exist_ok=True)
            with self.ticks_path.open("a", encoding="utf-8") as fp:
                for raw in proc.stdout:
                    if self._stop_ev.is_set():
                        break
                    line = raw.rstrip("\r\n")
                    if line == "@@TICK_BEGIN":
                        in_tick = True
                        cur_sec = None
                        sections = {}
                        continue
                    if line == "@@TICK_END" and in_tick:
                        in_tick = False
                        joined = {k: "\n".join(v) for k, v in sections.items()}
                        now = time.time()
                        tick = parse_tick_block(
                            joined,
                            host_ts=now,
                            phase=self.get_phase(),
                            prev_tick=prev_tick,
                        )
                        prev_tick = tick
                        with self._lock:
                            self.ticks.append(tick)
                        fp.write(json.dumps(tick, ensure_ascii=False) + "\n")
                        fp.flush()
                        if self.on_tick is not None:
                            try:
                                self.on_tick(tick)
                            except Exception as exc:
                                if self.verbose:
                                    print(f"[dw] on_tick error: {exc}", file=sys.stderr, flush=True)
                        continue
                    if in_tick and line.startswith("@@"):
                        cur_sec = line[2:].strip()
                        sections[cur_sec] = []
                        continue
                    if in_tick and cur_sec is not None:
                        sections[cur_sec].append(line)
        except Exception as exc:
            if not self._stop_ev.is_set():
                self.error = str(exc)


# ---------------------------------------------------------------------------
# Serial & SSH checkpoints + Flight Recorder
# ---------------------------------------------------------------------------


class HarnessContext:
    def __init__(
        self,
        *,
        out_dir: Path,
        target: str,
        is_ipv6: bool,
        pad: PadUI | None,
        with_serial: bool,
        sample_on_spike: bool,
        log_on_spike: bool,
        verbose: bool = False,
    ) -> None:
        self.out_dir = out_dir
        self.target = target
        self.is_ipv6 = is_ipv6
        self.pad = pad
        self.with_serial = with_serial and pad is not None
        self.sample_on_spike = sample_on_spike
        self.log_on_spike = log_on_spike
        self.verbose = verbose
        self.serial_lock = threading.Lock()
        self.ctl_sock = str(Path(tempfile.gettempdir()) / f"opd2515-dw-{os.getpid()}.sock")
        self.spikes: list[dict[str, Any]] = []
        self._spike_threads: list[threading.Thread] = []
        self._spike_lock = threading.Lock()
        self.start_ts = time.time()
        self._batt_lock = threading.Lock()
        self.batt_suspend_renewals: list[dict[str, Any]] = []
        self.batt_suspend_last_mono: float = 0.0
        self.batt_suspend_refused: bool = False

    def wait_spikes(self, timeout: float = 15.0) -> None:
        deadline = time.monotonic() + timeout
        with self._spike_lock:
            threads = list(self._spike_threads)
        for th in threads:
            rem = max(0.1, deadline - time.monotonic())
            th.join(timeout=rem)

    def close(self) -> None:
        subprocess.run(
            ["ssh", "-O", "exit", "-o", f"ControlPath={self.ctl_sock}", self.target],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

    def ssh(self, cmd: str, timeout: float = 15.0) -> tuple[int, str, str]:
        return ssh_quick(self.target, self.is_ipv6, cmd, ctl_sock=self.ctl_sock, timeout=timeout)

    def serial(self, cmd: str, expect_re: str | None = None, timeout: float = 6.0) -> str:
        if not self.with_serial or self.pad is None:
            return ""
        with self.serial_lock:
            try:
                return self.pad.serial_exec(cmd, expect_re, timeout=timeout)
            except Exception as exc:
                if self.verbose:
                    print(f"[dw] serial '{cmd}' warn: {exc}", file=sys.stderr, flush=True)
                return ""

    def renew_batt_suspend(self, sec: int = 120, reason: str = "pre_run") -> dict[str, Any]:
        """Issue `batt suspend <sec>` over serial to arm/renew the hardware INPUT_SUSPEND guard."""
        req_sec = max(15, min(120, int(sec)))
        with self._batt_lock:
            raw = self.serial(f"batt suspend {req_sec}", r"\[bat\] INPUT_SUSPEND", timeout=6.0)
            refused = "REFUSED" in raw
            m_arm = re.search(r"guard timer armed for (\d+)s", raw)
            armed_sec = int(m_arm.group(1)) if m_arm else (0 if refused else None)
            ok = (not refused) and (armed_sec is not None)
            now_mono = time.monotonic()
            if ok:
                self.batt_suspend_last_mono = now_mono
            if refused:
                self.batt_suspend_refused = True
            rec = {
                "ts": round(time.time(), 3),
                "reason": reason,
                "req_sec": req_sec,
                "armed_sec": armed_sec,
                "ok": ok,
                "refused": refused,
            }
            self.batt_suspend_renewals.append(rec)
            return rec

    def capture_kernel_checkpoint(self, label: str) -> dict[str, Any]:
        snap: dict[str, Any] = {"label": label, "ts": round(time.time(), 3)}
        if not self.with_serial:
            return snap
        snap["sys_snap"] = parse_sys_snap(self.serial("sys snap", r"\[sys\] snap:.*smmu_err=", timeout=6.0))
        snap["pm_idle"] = parse_pm_idle(self.serial("pm idle", r"\[pm\] idle.*err=", timeout=6.0))
        snap["thermal_gov"] = parse_thermal_gov(self.serial("s6 thermal gov status", r"\[thermal\] gov=", timeout=6.0))
        snap["gpu"] = parse_gpu_status(self.serial("gpu status", r"dwake=", timeout=6.0))
        snap["gpu_ifpc"] = parse_gpu_ifpc_status(self.serial("gpu ifpc status", r"\[gpu\] ifpc ", timeout=5.0))
        snap["gpu_idle_util"] = parse_gpu_idle_util(self.serial("gpu idle_util", r"\[gpu\] idle_util=", timeout=5.0))
        snap["agx_rtnc"] = parse_agx_rtnc(self.serial("gpu rtnc status", r"\[agx\] rtnc=", timeout=5.0))
        snap["fb_idle_fps"] = parse_fb_idle_fps(self.serial("fb idle_fps", r"\[fb\] idle_fps=", timeout=5.0))
        snap["ddr"] = parse_ddr_status(self.serial("ddr status", r"\[ddr\]", timeout=5.0))
        snap["wifi"] = parse_wifi_status(self.serial("s6 wifi status", r"\[wifi\] diag:", timeout=8.0))
        return snap

    def capture_user_checkpoint(self) -> dict[str, Any]:
        rc, out, _ = self.ssh(
            "echo '@@BUILD'; sysctl -n kern.opd2515.build_info 2>/dev/null || uname -v; "
            "echo '@@KLOG_HEAD'; sysctl -n kern.opd2515.klog_head 2>/dev/null || echo 0; "
            "echo '@@COLORSPACE'; /usr/local/bin/opd-colorspace status 2>/dev/null || true; "
            "echo '@@AGENT'; /Users/macos/bin/opd-agent snap 2>/dev/null || echo '{}'; "
            "echo '@@ASSERT'; pmset -g assertions 2>/dev/null | head -n 60",
            timeout=15.0,
        )
        res: dict[str, Any] = {"rc": rc}
        def sec(name: str) -> str:
            m = re.search(rf"@@{name}\n(.*?)(?=\n@@[A-Z_]+|\Z)", out, re.S)
            return m.group(1).strip() if m else ""
        res["build_info"] = sec("BUILD")
        try:
            res["klog_head"] = int(sec("KLOG_HEAD"))
        except ValueError:
            res["klog_head"] = 0
        res["colorspace_raw"] = sec("COLORSPACE")
        res["colorspace"] = parse_colorspace_status(res["colorspace_raw"])
        ag = sec("AGENT")
        try:
            res["agent"] = json.loads(ag) if ag.startswith("{") else {}
        except json.JSONDecodeError:
            res["agent"] = {}
        res["assertions_raw"] = sec("ASSERT")
        res["assertions_summary"] = parse_assertions_summary(res["assertions_raw"])
        return res

    def trigger_flight_recorder(self, tick: dict[str, Any], reason: str) -> None:
        """Spawn a non-blocking flight recorder dump for a thermal/CPU/GPU anomaly."""
        with self._spike_lock:
            idx = len(self.spikes) + 1
            rel_s = round(tick["host_ts"] - self.start_ts, 1)
            rel_dir = f"spikes/spike-{idx:03d}"
            entry = {
                "index": idx,
                "ts": tick["host_ts"],
                "rel_s": rel_s,
                "phase": tick.get("phase", ""),
                "reason": reason,
                "dir": rel_dir,
            }
            self.spikes.append(entry)

        print(f"  [SPIKE #{idx}] t=+{rel_s}s phase={tick.get('phase')} reason={reason}", flush=True)

        def _worker() -> None:
            sdir = self.out_dir / rel_dir
            sdir.mkdir(parents=True, exist_ok=True)
            (sdir / "trigger_tick.json").write_text(json.dumps(tick, ensure_ascii=False, indent=2) + "\n")
            try:
                _, out, _ = self.ssh(
                    "echo '@@HW'; /Users/macos/bin/opd-hw-check --json 2>/dev/null || true; "
                    "echo '@@PS'; ps -Arcwwwxo pid=,ppid=,pcpu=,pmem=,rss=,time=,state=,args= 2>/dev/null | head -n 60; "
                    "echo '@@ASSERT'; pmset -g assertions 2>/dev/null || true; "
                    "echo '@@VM'; vm_stat 2>/dev/null || true; "
                    "echo '@@MEMP'; memory_pressure -Q 2>/dev/null || true; "
                    "echo '@@NET'; netstat -ibn -I en0 2>/dev/null || true",
                    timeout=20.0,
                )
                (sdir / "system_snap.txt").write_text(out, encoding="utf-8", errors="replace")
            except Exception as exc:
                (sdir / "system_snap.err").write_text(str(exc))

            # Optional 1s `/usr/bin/sample` on hottest non-root user process
            if self.sample_on_spike:
                hot_pid = None
                hot_name = ""
                for p in tick.get("top_procs") or []:
                    if p["pid"] > 100 and p["command"] not in ("top", "ps", "sh", "sshd-session", "WindowServer"):
                        hot_pid = p["pid"]
                        hot_name = p["command"]
                        break
                if hot_pid:
                    try:
                        _, sout, serr = self.ssh(
                            f"tmp=/tmp/opd_dw_smp_{hot_pid}.txt; "
                            f"sample {hot_pid} 1 -mayDie -file \"$tmp\" >/dev/null 2>&1; "
                            f"if [ -f \"$tmp\" ]; then head -n 35 \"$tmp\"; echo '=== TOP OF STACK ==='; "
                            f"awk '/Sort by top of stack/{{f=1}} f' \"$tmp\" | head -n 80; rm -f \"$tmp\"; fi",
                            timeout=12.0,
                        )
                        (sdir / f"sample_pid{hot_pid}.txt").write_text(
                            f"# sample {hot_name} (pid={hot_pid})\n{sout}\n{serr}",
                            encoding="utf-8",
                            errors="replace",
                        )
                    except Exception:
                        pass

            if self.log_on_spike:
                try:
                    _, lout, _ = self.ssh(
                        "perl -e 'alarm 8; exec @ARGV' /usr/bin/log show --last 10s --style compact "
                        "--predicate 'process IN {\"WindowServer\",\"Safari\",\"Electron\",\"thermalmonitord\",\"airportd\",\"kernel\"}' "
                        "2>/dev/null | tail -n 120",
                        timeout=12.0,
                    )
                    (sdir / "oslog_10s.txt").write_text(lout, encoding="utf-8", errors="replace")
                except Exception:
                    pass

            if self.with_serial and self.pad is not None:
                ckpt = self.capture_kernel_checkpoint(f"spike-{idx:03d}")
                (sdir / "kernel_ckpt.json").write_text(json.dumps(ckpt, ensure_ascii=False, indent=2) + "\n")
                with self.serial_lock:
                    try:
                        self.pad.shot(sdir / "screen.png", scale=3)
                    except Exception:
                        pass

        th = threading.Thread(target=_worker, name=f"dw-spike-{idx}", daemon=True)
        with self._spike_lock:
            self._spike_threads.append(th)
        th.start()


# ---------------------------------------------------------------------------
# Phase executors
# ---------------------------------------------------------------------------


def _sleep_interruptible(sec: float, stop_ev: threading.Event) -> None:
    end = time.monotonic() + max(0.0, sec)
    while not stop_ev.is_set() and time.monotonic() < end:
        stop_ev.wait(min(0.25, max(0.01, end - time.monotonic())))


def _get_app_proc_stats(ctx: HarnessContext, app: str) -> tuple[int, float]:
    rc, out, _ = ctx.ssh("ps -axo pid=,ppid=,pcpu=,rss=,time=,args= 2>/dev/null", timeout=10.0)
    if rc != 0:
        return 0, 0.0
    groups = aggregate_app_trees(parse_ps_lines(out))
    g = groups.get(app)
    if not g:
        # Case-insensitive substring fallback
        for k, v in groups.items():
            if app.lower() in k.lower():
                g = v
                break
    return (g["proc_count"], g["rss_mb"]) if g else (0, 0.0)


def _exec_launch_app(ctx: HarnessContext, pad: PadUI, phase: dict[str, Any], stop_ev: threading.Event) -> dict[str, Any]:
    app = str(phase["app"])
    match_name = str(phase.get("match_name") or app)
    cold = bool(phase.get("cold", False))
    timeout_s = float(phase.get("timeout_s", 20.0))
    settle_stable = int(phase.get("settle_stable_count", 3))
    post_wait_s = float(phase.get("post_wait_s", 8.0))

    procs_before, rss_before = _get_app_proc_stats(ctx, app)
    mode = "warm"
    if cold and procs_before > 0:
        mode = "cold"
        ctx.ssh(f"osascript -e 'tell application \"{app}\" to quit' 2>/dev/null || true", timeout=8.0)
        for _ in range(20):
            if stop_ev.is_set():
                break
            time.sleep(0.3)
            pb, rb = _get_app_proc_stats(ctx, app)
            if pb == 0:
                procs_before, rss_before = 0, 0.0
                break
        if procs_before > 0:
            mode = "warm(quit-timeout)"
    elif procs_before == 0:
        mode = "cold"

    base_hash = None
    if ctx.with_serial:
        with ctx.serial_lock:
            try:
                base_hash = pad.fb_hash().get("hash")
            except Exception:
                base_hash = None

    t0 = time.monotonic()
    pad.open_target(app, as_app=True)

    spawn_ms: float | None = 0.0 if procs_before > 0 else None
    frontmost_ms: float | None = None
    first_frame_ms: float | None = None
    settle_ms: float | None = None

    last_hash = base_hash
    stable_cnt = 0
    deadline = t0 + timeout_s
    while not stop_ev.is_set() and time.monotonic() < deadline:
        elapsed_ms = (time.monotonic() - t0) * 1000.0
        if frontmost_ms is None:
            try:
                fm = pad.frontmost()
                fname = str(fm.get("name") or fm.get("bundle_id") or "")
                if match_name.lower() in fname.lower():
                    frontmost_ms = round(elapsed_ms, 1)
                    if spawn_ms is None:
                        spawn_ms = frontmost_ms
            except Exception:
                pass
        if ctx.with_serial:
            with ctx.serial_lock:
                try:
                    cur_hash = pad.fb_hash().get("hash")
                except Exception:
                    cur_hash = None
            if cur_hash and base_hash and first_frame_ms is None and cur_hash != base_hash:
                first_frame_ms = round(elapsed_ms, 1)
                last_hash = cur_hash
                stable_cnt = 1
            elif first_frame_ms is not None and settle_ms is None and cur_hash:
                if cur_hash == last_hash:
                    stable_cnt += 1
                    if stable_cnt >= settle_stable:
                        settle_ms = round(elapsed_ms, 1)
                else:
                    last_hash = cur_hash
                    stable_cnt = 1
        if frontmost_ms is not None and (not ctx.with_serial or settle_ms is not None):
            break
        time.sleep(0.2)

    if post_wait_s > 0:
        _sleep_interruptible(post_wait_s, stop_ev)

    procs_after, rss_after = _get_app_proc_stats(ctx, app)
    return {
        "app": app,
        "match_name": match_name,
        "mode": mode,
        "spawn_ms": spawn_ms,
        "frontmost_ms": frontmost_ms,
        "first_frame_ms": first_frame_ms,
        "settle_ms": settle_ms,
        "procs_before": procs_before,
        "procs_after": procs_after,
        "rss_before_mb": rss_before,
        "rss_after_mb": rss_after,
    }


def _exec_ui_actions(ctx: HarnessContext, pad: PadUI, phase: dict[str, Any]) -> dict[str, Any]:
    raw_actions = phase.get("actions") or []
    shots_dir = ctx.out_dir / "shots"
    shots_dir.mkdir(parents=True, exist_ok=True)
    resolved = []
    for act in raw_actions:
        a = dict(act)
        for coord_k in ("x", "y", "x1", "y1", "x2", "y2", "cx", "cy", "r1", "r2", "distance"):
            if coord_k in a and isinstance(a[coord_k], str):
                try:
                    a[coord_k] = float(a[coord_k])
                except ValueError:
                    pass
        for int_k in ("ms", "dy", "steps", "fingers"):
            if int_k in a and isinstance(a[int_k], str):
                try:
                    a[int_k] = int(float(a[int_k]))
                except ValueError:
                    pass
        if a.get("op") == "shot" and a.get("out") and not Path(str(a["out"])).is_absolute():
            a["out"] = str(shots_dir / str(a["out"]))
        resolved.append(a)
    with ctx.serial_lock:
        res = pad.run_actions(resolved, stop_on_error=bool(phase.get("stop_on_error", False)))
    return {"action_count": len(resolved), "result": res}


def _exec_shell_task(ctx: HarnessContext, phase: dict[str, Any]) -> dict[str, Any]:
    cmd = str(phase["cmd"])
    timeout_s = float(phase.get("timeout_s", 120.0))
    t0 = time.monotonic()
    rc, out, err = ctx.ssh(cmd, timeout=timeout_s)
    dur_ms = round((time.monotonic() - t0) * 1000.0, 1)
    log_file = ctx.out_dir / f"shell_{phase['name']}.log"
    log_file.write_text(f"$ {cmd}\n--- rc={rc} dur={dur_ms}ms ---\n{out}\n--- stderr ---\n{err}\n", encoding="utf-8", errors="replace")
    return {"cmd": cmd, "rc": rc, "dur_ms": dur_ms, "log": log_file.name}


# ---------------------------------------------------------------------------
# Report assembly & offline commands
# ---------------------------------------------------------------------------


def finalize_run(
    out_dir: Path,
    meta: dict[str, Any],
    ticks: list[dict[str, Any]],
    phase_order: list[str],
    phase_extras: dict[str, dict[str, Any]],
    spikes: list[dict[str, Any]],
) -> dict[str, Any]:
    # Group ticks by phase preserving execution order
    grouped: dict[str, list[dict[str, Any]]] = {}
    for tk in ticks:
        grouped.setdefault(tk.get("phase", "watch"), []).append(tk)
    names = list(dict.fromkeys([n for n in phase_order if n in grouped or n in phase_extras] + list(grouped.keys())))
    # Drop empty init phase if nothing happened in it
    names = [n for n in names if not (n == "init" and not grouped.get(n))]

    phases = [summarize_phase(n, grouped.get(n, []), phase_extras.get(n)) for n in names]
    if ticks:
        meta["duration_s"] = round(max(0.0, ticks[-1]["host_ts"] - ticks[0]["host_ts"]), 1)
    meta["sample_count"] = len(ticks)
    if ticks or "battery_isolation" not in meta:
        meta["battery_isolation"] = evaluate_battery_isolation(ticks)
    findings = diagnose_run(ticks, phases, meta)

    report = {
        "meta": meta,
        "phases": phases,
        "findings": findings,
        "spikes": spikes,
    }
    (out_dir / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    summary_md = render_summary_md(report)
    (out_dir / "summary.md").write_text(summary_md, encoding="utf-8")
    html_text = render_report_html(report, ticks)
    (out_dir / "report.html").write_text(html_text, encoding="utf-8")
    return report


def _compute_invariants(
    k_before: dict[str, Any],
    k_after: dict[str, Any],
    u_before: dict[str, Any],
    u_after: dict[str, Any],
    touch_before: str | None,
    touch_after: str | None,
    ticks: list[dict[str, Any]],
) -> dict[str, Any]:
    ag_b = u_before.get("agent") or {}
    ag_a = u_after.get("agent") or {}
    pid_drift = {
        k: [v, (ag_a.get("pids") or {}).get(k)]
        for k, v in (ag_b.get("pids") or {}).items()
        if v and (ag_a.get("pids") or {}).get(k) != v
    }
    new_ips = max(0, int(ag_a.get("ips_count", 0)) - int(ag_b.get("ips_count", 0)))

    smmu_vals = [int(tk.get("smmu_err") or 0) for tk in ticks]
    smmu_delta = (max(smmu_vals) - min(smmu_vals)) if len(smmu_vals) >= 2 else 0
    if k_before.get("sys_snap") and k_after.get("sys_snap"):
        smmu_delta = max(
            smmu_delta,
            max(0, int(k_after["sys_snap"].get("smmu_err", 0)) - int(k_before["sys_snap"].get("smmu_err", 0))),
        )

    pm_delta = diff_pm_idle(k_before.get("pm_idle") or {}, k_after.get("pm_idle") or {})

    wb = k_before.get("wifi") or {}
    wa = k_after.get("wifi") or {}
    wifi_delta: dict[str, Any] = {}
    if wb and wa:
        for key in ("scan", "tx", "rx", "unk_wmi", "ce2"):
            if key in wb and key in wa:
                wifi_delta[key] = max(0, int(wa[key]) - int(wb[key]))
        ub = (wb.get("unk_by_id") or {}).get("0x0001d011", 0)
        ua = (wa.get("unk_by_id") or {}).get("0x0001d011", 0)
        wifi_delta["dbglog_0x1d011"] = max(0, int(ua) - int(ub))

    ok = (
        smmu_delta == 0
        and new_ips == 0
        and not pid_drift
        and (touch_before is None or touch_after is None or touch_before == touch_after)
    )
    return {
        "ok": ok,
        "smmu_err_delta": smmu_delta,
        "new_ips": new_ips,
        "pid_drift": pid_drift,
        "touch_mode": [touch_before, touch_after],
        "pm_idle_delta": pm_delta,
        "thermal_gov_start": k_before.get("thermal_gov") or {},
        "thermal_gov_end": k_after.get("thermal_gov") or {},
        "gpu_start": k_before.get("gpu") or {},
        "gpu_end": k_after.get("gpu") or {},
        "gpu_ifpc_start": k_before.get("gpu_ifpc") or {},
        "gpu_ifpc_end": k_after.get("gpu_ifpc") or {},
        "gpu_idle_util_start": k_before.get("gpu_idle_util"),
        "agx_rtnc_start": k_before.get("agx_rtnc"),
        "fb_idle_fps_start": k_before.get("fb_idle_fps"),
        "wifi_delta": wifi_delta,
    }


def _resolve_scenario_path(spec: str) -> Path:
    p = Path(spec)
    if p.is_file():
        return p
    cand = SCENARIOS_DIR / (spec if spec.endswith(".json") else f"{spec}.json")
    if cand.is_file():
        return cand
    raise FileNotFoundError(f"Scenario not found: {spec} (checked {cand})")


def _parse_vars(raw_list: list[str] | None) -> dict[str, str]:
    out: dict[str, str] = {}
    for item in raw_list or []:
        if "=" not in item:
            raise ValueError(f"Invalid --var '{item}', expected key=value")
        k, v = item.split("=", 1)
        out[k.strip()] = v
    return out


def _print_tick_line(tick: dict[str, Any], t0: float) -> None:
    rel = tick["host_ts"] - t0
    tc = (tick.get("thermal") or {}).get("max_c")
    pwr = (tick.get("power") or {}).get("est_total_mw")
    pf = (tick.get("cpu") or {}).get("perf_mhz")
    pr = (tick.get("cpu") or {}).get("prime_mhz")
    gb = (tick.get("gpu") or {}).get("busy_pct")
    c4 = (tick.get("cpu") or {}).get("c4_pct")
    kt = (tick.get("kernel_task") or {}).get("cpu_pct")
    mf = tick.get("mem_free_pct")
    top_app = next(
        (g for g in (tick.get("app_trees") or []) if g["app"] not in ("top", "ps", "sh", "awk", "sshd-session", "sshd", "opd-hw-check")),
        None,
    )
    app_s = f"{top_app['app']}:{top_app['cpu_pct']:.0f}%" if top_app else "-"
    print(
        f"  t={rel:6.1f}s [{tick.get('phase',''):16s}] "
        f"T={tc if tc is not None else '-':>4}C "
        f"P={int(pwr) if pwr is not None else '-':>5}mW "
        f"CPU={pf or 0}/{pr or 0} "
        f"GPU={gb if gb is not None else 0:>2}% "
        f"C4={c4 if c4 is not None else 0:>2}% "
        f"kt={kt if kt is not None else '-':>4}% "
        f"mem={mf if mf is not None else '-'}% "
        f"top={app_s}",
        flush=True,
    )


def cmd_run_or_watch(args: argparse.Namespace, mode: str) -> int:
    stop_ev = threading.Event()
    def _sig(_signum: int, _frame: Any) -> None:
        stop_ev.set()
        print("\n[dw] Caught interrupt — finalizing report cleanly...", flush=True)
    signal.signal(signal.SIGINT, _sig)
    signal.signal(signal.SIGTERM, _sig)

    scenario: dict[str, Any] = {}
    scenario_name = "watch"
    if mode == "run":
        sc_path = _resolve_scenario_path(args.scenario)
        scenario = load_scenario(sc_path, _parse_vars(args.var))
        scenario_name = str(scenario.get("name") or sc_path.stem)

    tag = args.tag or f"{scenario_name}-{dt.datetime.now().strftime('%Y%m%d-%H%M%S')}"
    out_dir = Path(args.out_dir) / tag
    out_dir.mkdir(parents=True, exist_ok=True)
    if mode == "run":
        (out_dir / "scenario_resolved.json").write_text(json.dumps(scenario, ensure_ascii=False, indent=2) + "\n")

    with_serial = (mode == "run" and not args.no_serial) or (mode == "watch" and args.with_serial)
    lease_mode = "exclusive-ui" if (mode == "run" or with_serial) else "shared-ro"

    print(f"[dw] mode={mode} tag={tag} serial={with_serial} lease={lease_mode}", flush=True)

    spike_cfg = SpikeConfig(
        temp_warn_c=args.temp_warn,
        temp_ramp_c=args.temp_ramp,
        cooldown_s=args.spike_cooldown,
    )
    detector = SpikeDetector(cfg=spike_cfg)
    t_start = time.time()
    phase_order: list[str] = []
    phase_extras: dict[str, dict[str, Any]] = {}

    try:
        if mode == "run":
            pad_cm = PadUI(
                host=args.host,
                lease_mode=lease_mode,
                lease_owner=f"daily_workload:{tag}",
                lease_wait=args.lease_wait,
                use_lease=not args.no_lease,
                verbose=args.verbose,
            )
            lease_cm = None
        else:
            pad_cm = (
                PadUI(
                    host=args.host,
                    lease_mode=lease_mode,
                    lease_owner=f"daily_workload:{tag}",
                    lease_wait=args.lease_wait,
                    use_lease=not args.no_lease,
                    verbose=args.verbose,
                )
                if with_serial
                else None
            )
            lease_cm = (
                DeviceLease(mode=lease_mode, owner=f"daily_workload:{tag}", wait_sec=args.lease_wait)
                if (not with_serial and not args.no_lease)
                else None
            )

        if lease_cm is not None:
            lease_cm.__enter__()
        pad = pad_cm.__enter__() if pad_cm is not None else None
        ctx: HarnessContext | None = None
        renew_stop_ev = threading.Event()
        renew_thread: threading.Thread | None = None
        try:
            # Resolve SSH target *after* acquiring device lease so we queue politely behind
            # concurrent `exclusive-boot` threads instead of failing mid-reboot.
            target, is_ipv6 = resolve_ssh_target(args.host, wait_sec=20.0)
            if pad is not None and not pad.host:
                pad.host = target
            print(f"[dw] ssh={target}", flush=True)
            ctx = HarnessContext(
                out_dir=out_dir,
                target=target,
                is_ipv6=is_ipv6,
                pad=pad,
                with_serial=with_serial,
                sample_on_spike=not args.no_sample,
                log_on_spike=not args.no_oslog,
                verbose=args.verbose,
            )
            touch_before = None
            if pad is not None and with_serial:
                try:
                    touch_before = pad.get_touch_mode()
                except Exception:
                    touch_before = None

            u_before = ctx.capture_user_checkpoint()
            print(f"[dw] build: {u_before.get('build_info')}", flush=True)
            if u_before.get("colorspace"):
                print(f"[dw] colorspace: {u_before.get('colorspace')}", flush=True)

            batt_suspend_enabled = (
                (mode == "run" and not args.no_batt_suspend and with_serial)
                or (mode == "watch" and args.batt_suspend and with_serial)
            )
            if batt_suspend_enabled:
                pre_ss = parse_sys_snap(ctx.serial("sys snap", r"\[sys\] snap:.*smmu_err=", timeout=6.0))
                was_susp = pre_ss.get("chg_susp") == 1
                bs_res = ctx.renew_batt_suspend(sec=args.batt_suspend_sec, reason="pre_run")
                print(
                    f"[dw] batt suspend {args.batt_suspend_sec} -> ok={bs_res['ok']} "
                    f"armed={bs_res['armed_sec']}s refused={bs_res['refused']}",
                    flush=True,
                )
                if bs_res["ok"]:
                    settle_s = 1.0 if was_susp else float(args.batt_settle_s)
                    if settle_s > 0:
                        print(
                            f"[dw] waiting {settle_s:.0f}s for PMIC pure-battery settle (was_susp={int(was_susp)})...",
                            flush=True,
                        )
                        _sleep_interruptible(settle_s, stop_ev)

                    def _batt_renew_loop() -> None:
                        renew_every = max(20.0, min(float(args.batt_suspend_renew_s), max(20.0, float(args.batt_suspend_sec) - 20.0)))
                        while not renew_stop_ev.wait(2.0) and not stop_ev.is_set():
                            if ctx.batt_suspend_last_mono > 0 and (time.monotonic() - ctx.batt_suspend_last_mono) >= renew_every:
                                rr = ctx.renew_batt_suspend(sec=args.batt_suspend_sec, reason="auto_renew")
                                print(
                                    f"[dw] auto-renew batt suspend {args.batt_suspend_sec} -> "
                                    f"ok={rr['ok']} armed={rr['armed_sec']}s (n={len(ctx.batt_suspend_renewals)})",
                                    flush=True,
                                )

                    renew_thread = threading.Thread(target=_batt_renew_loop, name="dw-batt-renew", daemon=True)
                    renew_thread.start()

            # Capture kernel baseline checkpoint *after* batt suspend settle so preconditions
            # and pm_idle/wifi deltas align strictly with the measured sampling window.
            k_before = ctx.capture_kernel_checkpoint("start")

            def _on_tick(tk: dict[str, Any]) -> None:
                if not args.quiet:
                    _print_tick_line(tk, t_start)
                if not args.no_flight_recorder:
                    reason = detector.check(tk)
                    if reason:
                        ctx.trigger_flight_recorder(tk, reason)

            collector = StreamCollector(
                target,
                is_ipv6,
                interval_s=args.interval,
                top_n=args.top_n,
                ticks_path=out_dir / "ticks.jsonl",
                on_tick=_on_tick,
                verbose=args.verbose,
            )
            if mode == "watch":
                collector.set_phase("watch")
            collector.start()
            # Give collector ~2s to deliver first tick
            _sleep_interruptible(2.0, stop_ev)

            if mode == "watch":
                collector.set_phase("watch")
                phase_order.append("watch")
                dur = float(args.duration)
                if dur > 0:
                    print(f"[dw] Watching for {dur:.0f}s (Ctrl-C to stop early)...", flush=True)
                    _sleep_interruptible(dur, stop_ev)
                else:
                    print("[dw] Watching until Ctrl-C...", flush=True)
                    while not stop_ev.is_set():
                        stop_ev.wait(0.5)
            else:
                assert pad is not None
                for idx, ph in enumerate(scenario["phases"], start=1):
                    if stop_ev.is_set():
                        break
                    pname = str(ph.get("name") or f"phase_{idx}")
                    ptype = str(ph.get("type") or "idle")
                    phase_order.append(pname)
                    extra: dict[str, Any] = {"type": ptype}
                    print(f"\n[dw] === Phase {idx}/{len(scenario['phases'])}: {pname} ({ptype}) ===", flush=True)

                    if batt_suspend_enabled and ctx.batt_suspend_last_mono > 0:
                        phase_renew_s = min(float(args.batt_suspend_renew_s), 60.0)
                        if (time.monotonic() - ctx.batt_suspend_last_mono) >= phase_renew_s:
                            rr = ctx.renew_batt_suspend(sec=args.batt_suspend_sec, reason=f"phase:{pname}")
                            print(
                                f"[dw] phase-start renew batt suspend {args.batt_suspend_sec} -> "
                                f"ok={rr['ok']} armed={rr['armed_sec']}s",
                                flush=True,
                            )

                    collector.set_phase(pname)
                    if ph.get("fb_perf") and ctx.with_serial:
                        ctx.serial("fb perf reset", r"\[fb\] perf: reset ok", timeout=5.0)
                    st_ms = int(ph.get("sys_trace_ms") or 0)
                    if st_ms > 0 and ctx.with_serial:
                        ctx.serial(f"sys trace start {st_ms}", r"\[sys\] trace: STARTED", timeout=5.0)

                    try:
                        if ptype in ("idle", "cooldown", "sustain", "monitor"):
                            _sleep_interruptible(float(ph.get("duration_s", 15.0)), stop_ev)
                        elif ptype == "launch_app":
                            extra["launch"] = _exec_launch_app(ctx, pad, ph, stop_ev)
                        elif ptype == "ui_actions":
                            extra["ui"] = _exec_ui_actions(ctx, pad, ph)
                            if ph.get("post_wait_s"):
                                _sleep_interruptible(float(ph["post_wait_s"]), stop_ev)
                        elif ptype == "shell_task":
                            extra["shell"] = _exec_shell_task(ctx, ph)
                        elif ptype == "quit_app":
                            app = str(ph["app"])
                            ctx.ssh(f"osascript -e 'tell application \"{app}\" to quit' 2>/dev/null || true", timeout=8.0)
                            _sleep_interruptible(float(ph.get("post_wait_s", 2.0)), stop_ev)
                        else:
                            print(f"[dw] WARN: unknown phase type '{ptype}', sleeping duration_s", file=sys.stderr)
                            _sleep_interruptible(float(ph.get("duration_s", 5.0)), stop_ev)
                    except Exception as exc:
                        extra["error"] = str(exc)
                        print(f"[dw] ERROR in phase {pname}: {exc}", file=sys.stderr, flush=True)
                        if not ph.get("continue_on_error", True):
                            break

                    if ph.get("shot") and ctx.with_serial:
                        sdir = out_dir / "shots"
                        sdir.mkdir(parents=True, exist_ok=True)
                        with ctx.serial_lock:
                            try:
                                pad.shot(sdir / f"{pname}.png", scale=int(ph.get("shot_scale", 2)))
                                extra["shot"] = f"shots/{pname}.png"
                            except Exception:
                                pass

                    if ph.get("fb_perf") and ctx.with_serial:
                        extra["fb_perf"] = parse_fb_perf(ctx.serial("fb perf dump", r"\[fb\] perf: active=", timeout=6.0))
                    if st_ms > 0 and ctx.with_serial:
                        raw_tr = ctx.serial("sys trace dump", r"\[sys\] trace: END", timeout=15.0)
                        rows = parse_sys_trace(raw_tr)
                        if rows:
                            tf = out_dir / f"sys_trace_{pname}.json"
                            tf.write_text(json.dumps(rows, indent=2) + "\n")
                            extra["sys_trace"] = {"file": tf.name, "samples": len(rows), "interval_ms": st_ms}

                    phase_extras[pname] = extra

            collector.stop()
            renew_stop_ev.set()
            if renew_thread is not None:
                renew_thread.join(timeout=5.0)
            ctx.wait_spikes(timeout=15.0)
            if collector.error:
                print(f"[dw] WARN: collector ended with error: {collector.error}", file=sys.stderr)

            k_after = ctx.capture_kernel_checkpoint("end")
            u_after = ctx.capture_user_checkpoint()
            touch_after = None
            if pad is not None and with_serial:
                try:
                    touch_after = pad.get_touch_mode()
                except Exception:
                    touch_after = None

            # Capture klog delta tail if klog_head advanced
            hb, ha = u_before.get("klog_head", 0), u_after.get("klog_head", 0)
            if ha > hb:
                _, kout, _ = ctx.ssh("sysctl -n kern.opd2515.klog 2>/dev/null | tail -c 65536", timeout=10.0)
                (out_dir / "klog_tail.txt").write_text(kout, encoding="utf-8", errors="replace")

            invariants = _compute_invariants(k_before, k_after, u_before, u_after, touch_before, touch_after, collector.ticks)
            batt_iso = evaluate_battery_isolation(collector.ticks)
            invariants["battery_isolation_ok"] = (
                batt_iso["all_pure_battery"] if batt_suspend_enabled else (not batt_iso["mixed_chg_susp"])
            )
            t0_tick = collector.ticks[0] if collector.ticks else {}
            k_gpu = k_before.get("gpu") or {}
            k_gpu_ifpc = k_before.get("gpu_ifpc") or {}
            k_tg = k_before.get("thermal_gov") or {}
            k_ddr = k_before.get("ddr") or {}
            k_pm = k_before.get("pm_idle") or {}
            k_ss = k_before.get("sys_snap") or {}
            if batt_iso["total_ticks"] > 0:
                if batt_iso["all_chg_susp"]:
                    chg_susp_pre: Any = 1
                elif batt_iso["chg_susp_ticks"] == 0:
                    chg_susp_pre = 0
                else:
                    chg_susp_pre = f"partial({batt_iso['chg_susp_ticks']}/{batt_iso['total_ticks']})"
            else:
                chg_susp_pre = (t0_tick.get("battery") or {}).get("chg_susp")
                if chg_susp_pre is None:
                    chg_susp_pre = k_ss.get("chg_susp")
            preconditions = {
                "freq_gov": (t0_tick.get("cpu") or {}).get("gov_on") if (t0_tick.get("cpu") or {}).get("gov_on") is not None else k_ss.get("gov"),
                "thermal_gov": k_tg.get("gov"),
                "gpu_dcvs": k_gpu.get("dcvs") if "dcvs" in k_gpu else (t0_tick.get("gpu") or {}).get("dcvs_on"),
                "gpu_ifpc": k_gpu.get("ifpc") if "ifpc" in k_gpu else (t0_tick.get("gpu") or {}).get("ifpc_on"),
                "gpu_ifpc_mode": k_gpu_ifpc.get("mode"),
                "gpu_idle_util": k_before.get("gpu_idle_util"),
                "agx_rtnc": k_before.get("agx_rtnc"),
                "opd2515_fb_idle_fps": k_before.get("fb_idle_fps"),
                "colorspace": u_before.get("colorspace"),
                "ddr_auto": k_ddr.get("auto"),
                "ddr_kbps": k_ddr.get("cur_kbps") if "cur_kbps" in k_ddr else k_ss.get("ddr_kbps"),
                "idle_mode": k_pm.get("mode") if "mode" in k_pm else (t0_tick.get("cpu") or {}).get("idle_mode"),
                "bl_pct": (t0_tick.get("display") or {}).get("bl_pct") if (t0_tick.get("display") or {}).get("bl_pct") is not None else k_ss.get("bl_pct"),
                "usb_online": (t0_tick.get("battery") or {}).get("usb_online"),
                "chg_susp": chg_susp_pre,
                "sample_on_spike": not args.no_sample,
                "interval_s": args.interval,
                "with_serial": with_serial,
            }
            meta = {
                "tag": tag,
                "mode": mode,
                "scenario": scenario_name,
                "started_utc": dt.datetime.fromtimestamp(t_start, tz=dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
                "interval_s": args.interval,
                "sample_on_spike": not args.no_sample,
                "ssh_target": target,
                "with_serial": with_serial,
                "build_info": u_before.get("build_info"),
                "colorspace": u_before.get("colorspace"),
                "klog_head": [hb, ha],
                "preconditions": {k: v for k, v in preconditions.items() if v is not None},
                "batt_suspend": {
                    "requested": batt_suspend_enabled,
                    "sec": int(args.batt_suspend_sec),
                    "renew_s": float(args.batt_suspend_renew_s),
                    "refused": ctx.batt_suspend_refused,
                    "renewals": len(ctx.batt_suspend_renewals),
                    "history": ctx.batt_suspend_renewals,
                },
                "battery_isolation": batt_iso,
                "assertions_summary": u_after.get("assertions_summary") or u_before.get("assertions_summary") or {},
                "invariants": invariants,
            }
            report = finalize_run(out_dir, meta, collector.ticks, phase_order, phase_extras, ctx.spikes)
            print("\n" + (out_dir / "summary.md").read_text(encoding="utf-8"))
            print(f"[dw] Artifacts written to: {out_dir}")
            print(f"     - {out_dir / 'summary.md'}")
            print(f"     - {out_dir / 'report.html'}")
            print(f"     - {out_dir / 'report.json'}")
            print(f"     - {out_dir / 'ticks.jsonl'}")
            return 0 if report["meta"]["invariants"].get("ok", True) else 1
        finally:
            renew_stop_ev.set()
            if renew_thread is not None:
                renew_thread.join(timeout=3.0)
            if ctx is not None:
                ctx.close()
            if pad_cm is not None:
                pad_cm.__exit__(None, None, None)
            if lease_cm is not None:
                lease_cm.__exit__(None, None, None)
    except LeaseBusyError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return EXIT_BUSY
    except PadUIError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return exc.exit_code


def cmd_analyze(args: argparse.Namespace) -> int:
    run_dir = Path(args.run_dir)
    ticks_path = run_dir / "ticks.jsonl"
    report_path = run_dir / "report.json"
    if not ticks_path.is_file():
        print(f"ERROR: {ticks_path} not found", file=sys.stderr)
        return 2
    ticks = [json.loads(line) for line in ticks_path.read_text(encoding="utf-8").splitlines() if line.strip()]
    prev = json.loads(report_path.read_text(encoding="utf-8")) if report_path.is_file() else {}
    meta = prev.get("meta") or {"tag": run_dir.name, "mode": "analyze", "invariants": {"ok": True}}
    phase_order = [p["name"] for p in (prev.get("phases") or [])]
    phase_extras = {p["name"]: (p.get("extra") or {}) for p in (prev.get("phases") or [])}
    spikes = prev.get("spikes") or []
    finalize_run(run_dir, meta, ticks, phase_order, phase_extras, spikes)
    print((run_dir / "summary.md").read_text(encoding="utf-8"))
    print(f"[dw] Regenerated {run_dir / 'summary.md'} and {run_dir / 'report.html'}")
    return 0


def cmd_diff(args: argparse.Namespace) -> int:
    bp = Path(args.baseline)
    cp = Path(args.current)
    if bp.is_dir():
        bp = bp / "report.json"
    if cp.is_dir():
        cp = cp / "report.json"
    base = json.loads(bp.read_text(encoding="utf-8"))
    curr = json.loads(cp.read_text(encoding="utf-8"))
    d = diff_runs(base, curr)
    md = render_diff_md(d)
    if args.out:
        out_p = Path(args.out)
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(md, encoding="utf-8")
        print(f"[dw] Saved diff report to {out_p}")
    print(md)
    if args.strict and not d.get("comparable", True):
        print("[dw] STRICT DIFF FAIL: critical preconditions mismatch (exit 3)", file=sys.stderr)
        return 3
    return 0


def _find_default_unstripped_kernel() -> Path | None:
    cands = sorted(
        (ROOT / "work" / "UniXNU" / "out" / "opd2515").glob(
            "**/tree/build/xnu/ios-obj/*/mach.*.unstripped"
        ),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    return cands[0] if cands else None


def _inspect_macho(macho: Path) -> dict[str, Any]:
    out = subprocess.check_output(["otool", "-l", str(macho)], text=True, errors="replace")
    uuid = ""
    text_va: int | None = None
    text_exec_va: int | None = None
    cur_seg = ""
    in_uuid = False
    for ln in out.splitlines():
        s = ln.strip()
        if s.startswith("cmd LC_UUID"):
            in_uuid = True
            cur_seg = ""
        elif s.startswith("cmd "):
            in_uuid = False
            cur_seg = ""
        elif in_uuid and s.startswith("uuid "):
            uuid = s.split()[1].upper()
        elif s.startswith("segname "):
            cur_seg = s.split()[1]
        elif cur_seg == "__TEXT" and s.startswith("vmaddr ") and text_va is None:
            text_va = int(s.split()[1], 16)
        elif cur_seg == "__TEXT_EXEC" and s.startswith("vmaddr ") and text_exec_va is None:
            text_exec_va = int(s.split()[1], 16)
    return {"uuid": uuid, "text_vmaddr": text_va, "text_exec_vmaddr": text_exec_va}


def _symbolicate_kernel_offsets(
    macho: Path,
    info: dict[str, Any],
    runtime_uuid: str,
    offsets: list[int],
    allow_mismatch: bool = False,
) -> dict[str, Any]:
    local_uuid = info.get("uuid") or ""
    text_va = info.get("text_vmaddr")
    text_exec_va = info.get("text_exec_vmaddr")
    res: dict[str, Any] = {
        "macho_path": str(macho),
        "runtime_uuid": runtime_uuid,
        "local_uuid": local_uuid,
        "status": "skipped",
        "resolved": {},
    }
    if text_va is None or text_exec_va is None:
        res["status"] = "error(missing __TEXT/__TEXT_EXEC)"
        return res
    if runtime_uuid and local_uuid and runtime_uuid.upper() != local_uuid.upper() and not allow_mismatch:
        res["status"] = "UUID_MISMATCH (refused to falsely symbolicate)"
        return res
    uniq = sorted(set(int(o) for o in offsets))
    if not uniq:
        res["status"] = "uuid_matched(no frames)"
        return res
    addrs = [hex(text_exec_va + o) for o in uniq]
    try:
        out = subprocess.check_output(
            ["atos", "-o", str(macho), "-l", hex(text_va)] + addrs,
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=30,
        ).splitlines()
        res["resolved"] = {str(o): sym.strip() for o, sym in zip(uniq, out)}
        res["status"] = "UUID_MATCHED" if (runtime_uuid and runtime_uuid.upper() == local_uuid.upper()) else "SYMBOLICATED(no_uuid_check)"
    except Exception as exc:
        res["status"] = f"atos_error({exc})"
    return res


def cmd_profile_kernel(args: argparse.Namespace) -> int:
    """Capture & symbolicate per-thread `kernel_task` CPU delta (`taskinfo` + `spindump` + `atos`)."""
    tag = args.tag or f"kprof-{dt.datetime.now().strftime('%Y%m%d-%H%M%S')}"
    out_dir = Path(args.offline) if args.offline else (Path(args.out_dir) / tag)
    out_dir.mkdir(parents=True, exist_ok=True)
    ti_path = out_dir / "k0_taskinfo.txt"
    sd_path = out_dir / "k0_spindump.txt"
    pm_head = ""

    if not args.offline:
        if not args.sudo_file:
            print("ERROR: live profile-kernel requires --sudo-file <path> (or use --offline <dir>)", file=sys.stderr)
            return 2
        sudo_p = Path(args.sudo_file)
        if not sudo_p.is_file():
            print(f"ERROR: sudo file not found: {sudo_p}", file=sys.stderr)
            return 2
        secs = max(1, int(args.seconds))
        lease_cm = None if args.no_lease else DeviceLease(mode="shared-ro", owner=f"dw-kprof:{tag}", wait_sec=args.lease_wait)
        try:
            if lease_cm is not None:
                lease_cm.__enter__()
            target, is_ipv6 = resolve_ssh_target(args.host, wait_sec=15.0)
            print(f"[dw] profile-kernel tag={tag} ssh={target} seconds={secs}", flush=True)
            inner = (
                f"taskinfo --threads 0; echo @@SPLIT@@; sleep {secs}; taskinfo --threads 0; "
                "echo @@SPINDUMP@@; "
                "perl -e 'alarm 15; exec @ARGV' spindump 0 1 10 -onlyTarget -file /tmp/opd_dw_sd.txt >/dev/null 2>&1 || true; "
                "cat /tmp/opd_dw_sd.txt 2>/dev/null || true; rm -f /tmp/opd_dw_sd.txt"
            )
            if not args.no_powermetrics:
                inner += (
                    "; echo @@POWERMETRICS@@; "
                    "perl -e 'alarm 8; exec @ARGV' powermetrics -n 1 -i 2000 --samplers tasks,interrupts --show-process-energy 2>/dev/null | head -n 40 || true"
                )
            remote_cmd = f"sudo -S -p '' /bin/sh -c {shlex.quote(inner)}"
            with sudo_p.open("rb") as sf:
                p = subprocess.run(
                    ssh_cmd_prefix(target, is_ipv6) + [remote_cmd],
                    stdin=sf,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    timeout=secs + 40,
                )
            raw = p.stdout.decode("utf-8", errors="replace")
            if "@@SPLIT@@" not in raw:
                err_txt = p.stderr.decode("utf-8", errors="replace").strip()
                print(f"ERROR: failed to collect taskinfo (rc={p.returncode}): {err_txt[:300]}", file=sys.stderr)
                return 1
            ti_part, rest = raw.split("@@SPINDUMP@@", 1) if "@@SPINDUMP@@" in raw else (raw, "")
            sd_part, pm_part = rest.split("@@POWERMETRICS@@", 1) if "@@POWERMETRICS@@" in rest else (rest, "")
            ti_path.write_text(ti_part, encoding="utf-8")
            sd_path.write_text(sd_part, encoding="utf-8")
            pm_head = "\n".join(pm_part.strip().splitlines()[:25])
        except LeaseBusyError as exc:
            print(f"ERROR: {exc}", file=sys.stderr)
            return EXIT_BUSY
        finally:
            if lease_cm is not None:
                lease_cm.__exit__(None, None, None)

    if not ti_path.is_file():
        print(f"ERROR: {ti_path} not found", file=sys.stderr)
        return 2
    ti_raw = ti_path.read_text(encoding="utf-8", errors="replace")
    parts = ti_raw.split("@@SPLIT@@")
    before = parse_taskinfo_threads(parts[0])
    after = parse_taskinfo_threads(parts[1]) if len(parts) > 1 else before
    ti_summary = compute_kernel_thread_deltas(before, after, elapsed_s=float(args.seconds), top_n=args.top_n)

    top_tids = {r["tid"] for r in ti_summary["threads"]}
    sd_raw = sd_path.read_text(encoding="utf-8", errors="replace") if sd_path.is_file() else ""
    sd_summary = parse_spindump_kernel(sd_raw, target_tids=top_tids, max_frames=6) if sd_raw else {"uuid": "", "threads": {}}

    all_offs = [fr["offset"] for th in sd_summary.get("threads", {}).values() for fr in th.get("frames", [])]
    macho = Path(args.kernel) if args.kernel else _find_default_unstripped_kernel()
    if macho and macho.is_file():
        info = _inspect_macho(macho)
        sym = _symbolicate_kernel_offsets(macho, info, sd_summary.get("uuid", ""), all_offs)
    else:
        sym = {"macho_path": str(macho) if macho else None, "runtime_uuid": sd_summary.get("uuid", ""), "local_uuid": "", "status": "no_local_unstripped_kernel", "resolved": {}}

    profile = {
        "tag": tag,
        "offline": bool(args.offline),
        "taskinfo": ti_summary,
        "spindump": sd_summary,
        "symbolication": sym,
        "powermetrics_head": pm_head,
    }
    (out_dir / "kernel_profile.json").write_text(json.dumps(profile, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    md = render_kernel_profile_md(profile)
    (out_dir / "kernel_profile.md").write_text(md, encoding="utf-8")
    print(md)
    print(f"[dw] Saved kernel profile -> {out_dir / 'kernel_profile.md'}")
    return 0


def cmd_list_scenarios(_args: argparse.Namespace) -> int:
    if not SCENARIOS_DIR.is_dir():
        print("No scenarios directory found.")
        return 0
    for p in sorted(SCENARIOS_DIR.glob("*.json")):
        try:
            d = json.loads(p.read_text(encoding="utf-8"))
            print(f"- {p.stem:22s} ({len(d.get('phases', []))} phases) — {d.get('description', '')}")
        except Exception as exc:
            print(f"- {p.stem:22s} [INVALID: {exc}]")
    return 0


def _add_common_monitor_args(ap: argparse.ArgumentParser) -> None:
    ap.add_argument("--tag", help="Run tag (default: <scenario>-YYYYMMDD-HHMMSS)")
    ap.add_argument("--out-dir", default=str(ROOT / "out" / "daily-workload"), help="Parent output directory")
    ap.add_argument("--host", help="Override SSH target (e.g. macos@<pad-ip>)")
    ap.add_argument("--interval", type=int, default=2, help="Sampling interval in seconds (default 2)")
    ap.add_argument("--top-n", type=int, default=15, help="Top processes tracked by `top -R -F -d` (default 15)")
    ap.add_argument("--lease-wait", type=float, default=60.0, help="Max device lease wait seconds")
    ap.add_argument("--no-lease", action="store_true", help="Skip device_lease (debugging only)")
    ap.add_argument("--temp-warn", type=float, default=72.0, help="Flight recorder temp trigger °C (default 72)")
    ap.add_argument("--temp-ramp", type=float, default=8.0, help="Flight recorder ramp trigger °C/20s (default 8)")
    ap.add_argument("--spike-cooldown", type=float, default=30.0, help="Min seconds between spike dumps (default 30)")
    ap.add_argument("--no-flight-recorder", action="store_true", help="Disable automatic spike flight recorder")
    ap.add_argument("--no-sample", action="store_true", help="Disable `/usr/bin/sample` during spike dumps")
    ap.add_argument("--no-oslog", action="store_true", help="Disable `log show` during spike dumps")
    ap.add_argument("--batt-suspend-sec", type=int, default=120, help="Duration for `batt suspend <sec>` guard (default 120)")
    ap.add_argument("--batt-suspend-renew-s", type=float, default=85.0, help="Auto-renew interval for `batt suspend` during long runs (default 85s)")
    ap.add_argument("--batt-settle-s", type=float, default=12.0, help="PMIC settle wait after initial `batt suspend` transition (default 12s)")
    ap.add_argument("--quiet", action="store_true", help="Suppress per-tick live stdout summary")
    ap.add_argument("--verbose", action="store_true", help="Verbose debug logging")


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 Daily-Usage Automated Testing & Workload Monitor")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_run = sub.add_parser("run", help="Run a declarative daily-usage scenario JSON")
    p_run.add_argument("scenario", help="Scenario name in scripts/scenarios/ or path to .json")
    p_run.add_argument("--var", action="append", help="Template variable override key=value (repeatable)")
    p_run.add_argument("--no-serial", action="store_true", help="SSH-only run (skip fb hash/perf/sys trace/serial ckpt)")
    p_run.add_argument("--no-batt-suspend", action="store_true", help="Disable default pre-run & auto-renew `batt suspend 120` pure-battery guard")
    _add_common_monitor_args(p_run)

    p_watch = sub.add_parser("watch", help="Passive live workload monitor (zero UI interference)")
    p_watch.add_argument("--duration", type=float, default=0.0, help="Seconds to watch (0 = until Ctrl-C)")
    p_watch.add_argument("--with-serial", action="store_true", help="Also grab serial start/end checkpoints (takes exclusive-ui lease)")
    p_watch.add_argument("--batt-suspend", action="store_true", help="Enable `batt suspend 120` + auto-renew during watch (requires --with-serial)")
    _add_common_monitor_args(p_watch)

    p_an = sub.add_parser("analyze", help="Offline re-analysis and report regeneration")
    p_an.add_argument("run_dir", help="Run directory containing ticks.jsonl")

    p_diff = sub.add_parser("diff", help="Compare two run directories or report.json files")
    p_diff.add_argument("baseline", help="Baseline run dir or report.json")
    p_diff.add_argument("current", help="Current run dir or report.json")
    p_diff.add_argument("--out", help="Optional output markdown path")
    p_diff.add_argument("--strict", action="store_true", help="Exit 3 if critical preconditions mismatch")

    p_kp = sub.add_parser("profile-kernel", help="E2 kernel_task per-thread CPU delta + UUID-matched spindump/atos")
    p_kp.add_argument("--sudo-file", help="Path to file containing tablet macos sudo password (never passed in argv)")
    p_kp.add_argument("--seconds", type=int, default=5, help="Delta window between taskinfo snapshots (default 5)")
    p_kp.add_argument("--top-n", type=int, default=12, help="Top non-idle threads to report (default 12)")
    p_kp.add_argument("--kernel", help="Override path to unstripped mach.*.unstripped binary")
    p_kp.add_argument("--offline", help="Offline directory containing k0_taskinfo.txt & k0_spindump.txt")
    p_kp.add_argument("--no-powermetrics", action="store_true", help="Skip powermetrics summary")
    p_kp.add_argument("--tag", help="Output tag")
    p_kp.add_argument("--out-dir", default=str(ROOT / "out" / "daily-workload"), help="Parent output directory")
    p_kp.add_argument("--host", help="Override SSH target")
    p_kp.add_argument("--lease-wait", type=float, default=60.0, help="Max device lease wait seconds")
    p_kp.add_argument("--no-lease", action="store_true", help="Skip device_lease")

    sub.add_parser("list-scenarios", help="List available scenarios")

    args = ap.parse_args()
    if args.cmd in ("run", "watch"):
        return cmd_run_or_watch(args, args.cmd)
    if args.cmd == "analyze":
        return cmd_analyze(args)
    if args.cmd == "diff":
        return cmd_diff(args)
    if args.cmd == "profile-kernel":
        return cmd_profile_kernel(args)
    if args.cmd == "list-scenarios":
        return cmd_list_scenarios(args)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
