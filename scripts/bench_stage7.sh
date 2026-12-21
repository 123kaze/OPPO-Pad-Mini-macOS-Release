#!/usr/bin/env bash
# Quantitative Stage 7 benchmark capture, offline log parser, and JSON baseline regression diff
# for OPPO Pad Mini (OPD2515) macOS bring-up.
#
# Usage:
#   # Live serial capture (single continuous usb_console.py session; auto-diffs previous JSON in --out-dir):
#   bash scripts/bench_stage7.sh --capture <tag> [--duration 60] [--interval 5] [--port <path>] \
#     [--out-dir out/bench] [--baseline <baseline.json>]
#
#   # Offline deterministic parser from an existing serial capture log:
#   bash scripts/bench_stage7.sh --parse-log <log_path> --tag <tag> --out <json_path>
#
#   # Diff two JSON benchmark snapshots against Stage 7 targets:
#   bash scripts/bench_stage7.sh --diff <baseline.json> <current.json> [--out <report.md>]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

MODE=""
TAG=""
DURATION=60
INTERVAL=5
PORT=""
OUT_DIR="$ROOT/out/bench"
BASELINE=""
LOG_PATH=""
OUT_PATH=""
DIFF_BASE=""
DIFF_CURR=""

if [[ $# -eq 0 ]]; then
  sed -n '2,14p' "$0"
  exit 0
fi

while [[ $# -gt 0 ]]; do
  case "$1" in
    --capture)
      [[ $# -ge 2 ]] || { echo "ERROR: --capture requires <tag>" >&2; exit 2; }
      MODE="capture"; TAG="$2"; shift 2 ;;
    --parse-log)
      [[ $# -ge 2 ]] || { echo "ERROR: --parse-log requires <log_path>" >&2; exit 2; }
      MODE="parse"; LOG_PATH="$2"; shift 2 ;;
    --diff)
      [[ $# -ge 3 ]] || { echo "ERROR: --diff requires <baseline.json> <current.json>" >&2; exit 2; }
      MODE="diff"; DIFF_BASE="$2"; DIFF_CURR="$3"; shift 3 ;;
    --tag)
      [[ $# -ge 2 ]] || { echo "ERROR: --tag requires <tag>" >&2; exit 2; }
      TAG="$2"; shift 2 ;;
    --duration)
      [[ $# -ge 2 ]] || { echo "ERROR: --duration requires seconds" >&2; exit 2; }
      DURATION="$2"; shift 2 ;;
    --interval)
      [[ $# -ge 2 ]] || { echo "ERROR: --interval requires seconds" >&2; exit 2; }
      INTERVAL="$2"; shift 2 ;;
    --port)
      [[ $# -ge 2 ]] || { echo "ERROR: --port requires device path" >&2; exit 2; }
      PORT="$2"; shift 2 ;;
    --out-dir)
      [[ $# -ge 2 ]] || { echo "ERROR: --out-dir requires directory path" >&2; exit 2; }
      OUT_DIR="$2"; shift 2 ;;
    --baseline)
      [[ $# -ge 2 ]] || { echo "ERROR: --baseline requires JSON path" >&2; exit 2; }
      BASELINE="$2"; shift 2 ;;
    --out)
      [[ $# -ge 2 ]] || { echo "ERROR: --out requires file path" >&2; exit 2; }
      OUT_PATH="$2"; shift 2 ;;
    -h|--help)
      sed -n '2,14p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

run_parse_python() {
  local in_log="$1"
  local tag_name="$2"
  local out_json="$3"
  python3 - "$in_log" "$tag_name" "$out_json" <<'PYEOF'
from __future__ import annotations
import datetime
import json
import math
import re
import sys
from pathlib import Path

log_path = Path(sys.argv[1])
tag = sys.argv[2]
out_path = Path(sys.argv[3])

if not log_path.is_file():
    sys.exit(f"ERROR: log file not found: {log_path}")

text = log_path.read_text(encoding="utf-8", errors="replace")
lines = text.splitlines()

class Bucket:
    def __init__(self) -> None:
        self.battery_mvs: list[float] = []
        self.battery_mas: list[float] = []
        self.power_mws: list[float] = []
        self.power_idle_mws: list[float] = []
        self.sleep_mws: list[float] = []
        self.charging_mws: list[float] = []
        self.charging_samples_skipped: int = 0
        self.tsens_cs: list[float] = []
        self.bat_temp_cs: list[float] = []
        self.cpu_perf_mhzs: list[float] = []
        self.cpu_prime_mhzs: list[float] = []
        self.gpu_mhzs: list[float] = []
        self.fps_samples: list[float] = []
        self.distinct_fps_samples: list[float] = []
        self.fps_p99_samples: list[float] = []
        self.frame_ms_samples: list[float] = []
        self.bl_pcts: list[float] = []
        self.scan_ovls: list[int] = []
        self.drops: list[int] = []
        self.smmu_errs: list[int] = []
        self.last_mv: float | None = None
        self.last_ma: float | None = None

RX_BENCH_BEGIN = re.compile(r"\[bench\]\s+BEGIN\s+([A-Za-z0-9_-]+)")
RX_BENCH_END   = re.compile(r"\[bench\]\s+END\s+([A-Za-z0-9_-]+)")

# Explicit key=value (unit optional) OR positional [bat]/IOPMPowerSource with required mV/mA
RX_BAT_MV = re.compile(r"(?:\b(?:battery_mv|vbat|volt(?:age)?)[=:]\s*(-?\d+(?:\.\d+)?)\s*(?:mV)?\b|(?:(?:\[bat\]|IOPMPowerSource).*?)(-?\d+(?:\.\d+)?)\s*mV\b)", re.IGNORECASE)
RX_BAT_MA = re.compile(r"(?:\b(?:battery_ma|ibat|curr(?:ent)?)[=:]\s*(-?\d+(?:\.\d+)?)\s*(?:mA)?\b|(?:(?:\[bat\]|IOPMPowerSource).*?)(-?\d+(?:\.\d+)?)\s*mA\b)", re.IGNORECASE)
RX_PROP_UV = re.compile(r"\[bat\].*prop=\s*7\s+val=(-?\d+)")
RX_PROP_UA = re.compile(r"\[bat\].*prop=\s*9\s+val=(-?\d+)")
RX_PROP_BAT_TEMP = re.compile(r"\[bat\].*prop=\s*12\s+val=(-?\d+)")
RX_BAT_C = re.compile(r"\bbat_c[=:]\s*(-?\d+(?:\.\d+)?)\b", re.IGNORECASE)
RX_DISCHG = re.compile(r"\bdischg[=:]\s*([01])\b", re.IGNORECASE)
RX_CHG_SUSP = re.compile(r"\bchg_susp(?:ended)?[=:]\s*([01])\b", re.IGNORECASE)

RX_POWER_IDLE = re.compile(r"\b(?:power_idle_mw|idle_power|idle_mw)[=:]\s*(\d+(?:\.\d+)?)\s*(?:mW)?\b", re.IGNORECASE)
RX_POWER_SLEEP = re.compile(r"\b(?:sleep_mw|power_sleep_mw|sleep_power)[=:]\s*(\d+(?:\.\d+)?)\s*(?:mW)?\b", re.IGNORECASE)
RX_POWER_MW = re.compile(r"\b(?:power_mw|power)[=:]\s*(\d+(?:\.\d+)?)\s*(?:mW)?\b|\b(\d+(?:\.\d+)?)\s*mW\b", re.IGNORECASE)

RX_TSENS = re.compile(r"\b(?:tsens_max_c|tsens(?:_[a-z0-9]+)?|tmax|soc_temp)[=:]\s*(-?\d+(?:\.\d+)?)\s*C?\b", re.IGNORECASE)
RX_CPU_PERF = re.compile(r"\b(?:cpu_perf(?:_mhz)?|perf_clk|perf_freq|cluster0_mhz)[=:]\s*(\d+(?:\.\d+)?)\s*(?:MHz)?\b", re.IGNORECASE)
RX_CPU_PRIME = re.compile(r"\b(?:cpu_prime(?:_mhz)?|prime_clk|prime_freq|cluster1_mhz)[=:]\s*(\d+(?:\.\d+)?)\s*(?:MHz)?\b", re.IGNORECASE)
RX_GPU_MHZ = re.compile(r"\b(?:gpu_mhz|gpu_freq|gpu_clk|gx_freq|gx_clk)[=:]\s*(\d+(?:\.\d+)?)\s*(?:MHz)?\b", re.IGNORECASE)
RX_FPS_P99 = re.compile(r"\b(?:fps_p99(?:_ms)?|frame_p99(?:_ms)?|p99(?:_ms)?)[=:]\s*(\d+(?:\.\d+)?)\s*(?:ms)?\b", re.IGNORECASE)
RX_FRAME_MS = re.compile(r"\b(?:frame_ms|frametime(?:_ms)?)[=:]\s*(\d+(?:\.\d+)?)\s*(?:ms)?\b", re.IGNORECASE)
RX_DISTINCT_FPS = re.compile(r"\bdistinct_fps[=:]\s*(\d+(?:\.\d+)?)\b", re.IGNORECASE)
RX_FB_FPS = re.compile(r"\[fb\]\s+perf:.*?\bfps[=:]\s*(\d+(?:\.\d+)?)\b", re.IGNORECASE)
RX_BL_PCT = re.compile(r"\bbl_pct[=:]\s*(\d+(?:\.\d+)?)\b", re.IGNORECASE)
RX_SCAN_OVL = re.compile(r"\bscan_ovl[=:]\s*(\d+)\b", re.IGNORECASE)
RX_DROP = re.compile(r"\[fb\]\s+perf:.*?\bdrop[=:]\s*(\d+)\b", re.IGNORECASE)
RX_SMMU_ERR = re.compile(r"\bsmmu_err[=:]\s*(\d+)\b", re.IGNORECASE)

global_bucket = Bucket()
phases: dict[str, Bucket] = {}
active_phase: str | None = None

for line in lines:
    mb = RX_BENCH_BEGIN.search(line)
    if mb:
        active_phase = mb.group(1)
        phases.setdefault(active_phase, Bucket())
        continue
    me = RX_BENCH_END.search(line)
    if me:
        active_phase = None
        continue

    b = phases[active_phase] if active_phase is not None else global_bucket
    line_mv: float | None = None
    line_ma: float | None = None

    m = RX_BAT_MV.search(line)
    if m:
        raw_v = m.group(1) or m.group(2)
        if raw_v is not None:
            v = float(raw_v)
            if 2000.0 <= v <= 10000.0:
                b.battery_mvs.append(v)
                line_mv = v
                b.last_mv = v
    else:
        mp = RX_PROP_UV.search(line)
        if mp:
            v = float(mp.group(1)) / 1000.0
            if 2000.0 <= v <= 10000.0:
                b.battery_mvs.append(v)
                line_mv = v
                b.last_mv = v

    m = RX_BAT_MA.search(line)
    if m:
        raw_c = m.group(1) or m.group(2)
        if raw_c is not None:
            c = float(raw_c)
            if -20000.0 <= c <= 20000.0:
                b.battery_mas.append(c)
                line_ma = c
                b.last_ma = c
    else:
        mp = RX_PROP_UA.search(line)
        if mp:
            # Raw PMIC-GLINK prop=9: positive = discharging -> normalize to signed macOS mA (<0 discharging)
            c = -float(mp.group(1)) / 1000.0
            if -20000.0 <= c <= 20000.0:
                b.battery_mas.append(c)
                line_ma = c
                b.last_ma = c

    md = RX_DISCHG.search(line)
    dischg_flag = int(md.group(1)) if md else None
    msu = RX_CHG_SUSP.search(line)
    chg_susp_flag = int(msu.group(1)) if msu else None

    mi = RX_POWER_IDLE.search(line)
    if mi:
        val = float(mi.group(1))
        if val > 0.0:
            b.power_idle_mws.append(val)
            b.power_mws.append(val)

    ms = RX_POWER_SLEEP.search(line)
    if ms:
        val = float(ms.group(1))
        if val > 0.0:
            b.sleep_mws.append(val)

    if not mi and not ms:
        mpw = RX_POWER_MW.search(line)
        explicit_mw = None
        if mpw:
            raw_p = mpw.group(1) or mpw.group(2)
            if raw_p is not None:
                explicit_mw = float(raw_p)

        # Enforce discharge sign check: NEVER count charging power (ma >= 0) as discharge power!
        is_charging = (line_ma is not None and line_ma >= 0.0 and chg_susp_flag != 1) or (dischg_flag == 0 and chg_susp_flag != 1)
        if is_charging:
            if line_mv is not None and line_ma is not None and line_ma > 0.0:
                b.charging_mws.append((line_mv * line_ma) / 1000.0)
                b.charging_samples_skipped += 1
        elif explicit_mw is not None and explicit_mw > 0.0:
            b.power_mws.append(explicit_mw)
        elif line_mv is not None and line_ma is not None and line_ma < 0.0:
            b.power_mws.append((-line_mv * line_ma) / 1000.0)
        elif (line_mv is not None or line_ma is not None) and b.last_mv is not None and b.last_ma is not None and "[bat]" in line and "prop=" in line:
            if b.last_ma < 0.0:
                b.power_mws.append((-b.last_mv * b.last_ma) / 1000.0)
            else:
                b.charging_samples_skipped += 1

    for tm in RX_TSENS.finditer(line):
        t = float(tm.group(1))
        if -20.0 <= t <= 150.0:
            b.tsens_cs.append(t)

    mbt = RX_PROP_BAT_TEMP.search(line)
    if mbt:
        t = float(mbt.group(1)) / 100.0
        if -20.0 <= t <= 100.0:
            b.bat_temp_cs.append(t)
    else:
        mbc = RX_BAT_C.search(line)
        if mbc:
            t = float(mbc.group(1))
            if -20.0 <= t <= 100.0:
                b.bat_temp_cs.append(t)

    m = RX_CPU_PERF.search(line)
    if m and float(m.group(1)) > 0.0:
        b.cpu_perf_mhzs.append(float(m.group(1)))

    m = RX_CPU_PRIME.search(line)
    if m and float(m.group(1)) > 0.0:
        b.cpu_prime_mhzs.append(float(m.group(1)))

    m = RX_GPU_MHZ.search(line)
    if m:
        b.gpu_mhzs.append(float(m.group(1)))

    m = RX_FPS_P99.search(line)
    if m and float(m.group(1)) > 0.0:
        b.fps_p99_samples.append(float(m.group(1)))

    m = RX_FRAME_MS.search(line)
    if m and float(m.group(1)) > 0.0:
        b.frame_ms_samples.append(float(m.group(1)))

    m = RX_DISTINCT_FPS.search(line)
    if m:
        b.distinct_fps_samples.append(float(m.group(1)))

    m = RX_FB_FPS.search(line)
    if m:
        b.fps_samples.append(float(m.group(1)))

    m = RX_BL_PCT.search(line)
    if m:
        b.bl_pcts.append(float(m.group(1)))

    m = RX_SCAN_OVL.search(line)
    if m:
        b.scan_ovls.append(int(m.group(1)))

    m = RX_DROP.search(line)
    if m:
        b.drops.append(int(m.group(1)))

    m = RX_SMMU_ERR.search(line)
    if m:
        b.smmu_errs.append(int(m.group(1)))

def mean_or_none(xs: list[float]) -> float | None:
    return round(sum(xs) / len(xs), 2) if xs else None

def max_or_none(xs: list[float]) -> float | None:
    return round(max(xs), 2) if xs else None

def p99(xs: list[float]) -> float | None:
    if not xs:
        return None
    s = sorted(xs)
    idx = min(len(s) - 1, max(0, math.ceil(0.99 * len(s)) - 1))
    return round(s[idx], 2)

def summarize_bucket(b: Bucket) -> dict:
    pmw = mean_or_none(b.power_mws)
    mean_mv = mean_or_none(b.battery_mvs)
    mean_ma = mean_or_none(b.battery_mas)
    if pmw is None and mean_mv is not None and mean_ma is not None and mean_ma < 0.0:
        pmw = round((-mean_mv * mean_ma) / 1000.0, 2)
    return {
        "power_mw": pmw,
        "power_valid": pmw is not None,
        "charging_mw": mean_or_none(b.charging_mws),
        "charging_samples_skipped": b.charging_samples_skipped,
        "battery_mv": mean_mv,
        "battery_ma": mean_ma,
        "bat_temp_c": mean_or_none(b.bat_temp_cs),
        "tsens_max_c": max_or_none(b.tsens_cs),
        "cpu_perf_mhz": mean_or_none(b.cpu_perf_mhzs),
        "cpu_prime_mhz": mean_or_none(b.cpu_prime_mhzs),
        "gpu_mhz": mean_or_none(b.gpu_mhzs),
        "fps": mean_or_none(b.fps_samples),
        "distinct_fps": mean_or_none(b.distinct_fps_samples),
        "fps_p99_ms": mean_or_none(b.fps_p99_samples) if b.fps_p99_samples else p99(b.frame_ms_samples),
        "bl_pct": mean_or_none(b.bl_pcts),
        "scan_ovl_max": max(b.scan_ovls) if b.scan_ovls else None,
        "drop_max": max(b.drops) if b.drops else None,
        "smmu_err_max": max(b.smmu_errs) if b.smmu_errs else None,
    }

phase_summaries = {name: summarize_bucket(bk) for name, bk in phases.items()}
glob_sum = summarize_bucket(global_bucket)
all_buckets = [global_bucket] + list(phases.values())

all_tsens = [v for bk in all_buckets for v in bk.tsens_cs]
all_perf = [v for bk in all_buckets for v in bk.cpu_perf_mhzs]
all_prime = [v for bk in all_buckets for v in bk.cpu_prime_mhzs]
all_gpu = [v for bk in all_buckets for v in bk.gpu_mhzs]
all_bl = [v for bk in all_buckets for v in bk.bl_pcts]

if "idle" in phase_summaries:
    power_idle_mw = phase_summaries["idle"]["power_mw"]
elif global_bucket.power_idle_mws:
    power_idle_mw = mean_or_none(global_bucket.power_idle_mws)
elif not phases:
    power_idle_mw = glob_sum["power_mw"]
else:
    power_idle_mw = None

if "sleep" in phase_summaries:
    sleep_mw = phase_summaries["sleep"]["power_mw"]
else:
    sleep_mw = mean_or_none(global_bucket.sleep_mws)

if "perf120" in phase_summaries:
    fps_p99_ms = phase_summaries["perf120"]["fps_p99_ms"]
    distinct_fps = phase_summaries["perf120"]["distinct_fps"]
    fps_val = phase_summaries["perf120"]["fps"]
else:
    fps_p99_ms = glob_sum["fps_p99_ms"]
    distinct_fps = glob_sum["distinct_fps"]
    fps_val = glob_sum["fps"]

power_mw = phase_summaries["idle"]["power_mw"] if "idle" in phase_summaries else glob_sum["power_mw"]

result = {
    "tag": tag,
    "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "source_log": str(log_path.resolve()),
    "log_lines": len(lines),
    "metrics": {
        "power_mw": power_mw,
        "power_idle_mw": power_idle_mw,
        "sleep_mw": sleep_mw,
        "battery_mv": phase_summaries["idle"]["battery_mv"] if "idle" in phase_summaries else glob_sum["battery_mv"],
        "battery_ma": phase_summaries["idle"]["battery_ma"] if "idle" in phase_summaries else glob_sum["battery_ma"],
        "bat_temp_c": phase_summaries["idle"]["bat_temp_c"] if "idle" in phase_summaries else glob_sum["bat_temp_c"],
        "tsens_max_c": max_or_none(all_tsens),
        "cpu_perf_mhz": mean_or_none(all_perf),
        "cpu_prime_mhz": mean_or_none(all_prime),
        "gpu_mhz": mean_or_none(all_gpu),
        "fps": fps_val,
        "distinct_fps": distinct_fps,
        "fps_p99_ms": fps_p99_ms,
        "bl_pct": phase_summaries["idle"]["bl_pct"] if "idle" in phase_summaries else mean_or_none(all_bl),
    },
    "phases": phase_summaries,
    "sample_counts": {
        "battery_mv": sum(len(bk.battery_mvs) for bk in all_buckets),
        "battery_ma": sum(len(bk.battery_mas) for bk in all_buckets),
        "power_mw": sum(len(bk.power_mws) for bk in all_buckets),
        "charging_skipped": sum(bk.charging_samples_skipped for bk in all_buckets),
        "sleep_mw": sum(len(bk.sleep_mws) for bk in all_buckets),
        "tsens_c": len(all_tsens),
        "cpu_perf_mhz": len(all_perf),
        "cpu_prime_mhz": len(all_prime),
        "gpu_mhz": len(all_gpu),
        "distinct_fps": sum(len(bk.distinct_fps_samples) for bk in all_buckets),
        "fps_p99_ms": sum(len(bk.fps_p99_samples) or len(bk.frame_ms_samples) for bk in all_buckets),
    },
}

out_path.parent.mkdir(parents=True, exist_ok=True)
out_path.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
print(f"OK: parsed {len(lines)} lines -> {out_path}")
for k, v in result["metrics"].items():
    if v is not None:
        print(f"  {k}: {v}")
PYEOF
}

run_diff_python() {
  local base_json="$1"
  local curr_json="$2"
  local report_md="${3:-}"
  python3 - "$base_json" "$curr_json" "$report_md" <<'PYEOF'
from __future__ import annotations
import json
import sys
from pathlib import Path

base_p = Path(sys.argv[1])
curr_p = Path(sys.argv[2])
out_p = Path(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[3] else None

for p in (base_p, curr_p):
    if not p.is_file():
        sys.exit(f"ERROR: benchmark JSON not found: {p}")

base = json.loads(base_p.read_text(encoding="utf-8"))
curr = json.loads(curr_p.read_text(encoding="utf-8"))
bm = base.get("metrics", base)
cm = curr.get("metrics", curr)

# (key, label, unit, target_desc, target_fn, direction: "lower"|"higher"|None, reg_warn_pct)
SPECS = [
    ("power_idle_mw", "Idle Power",     "mW",  "<= 4000 mW", lambda v: v <= 4000.0, "lower",  10.0),
    ("power_mw",      "Avg Power",      "mW",  "<= 4000 mW", lambda v: v <= 4000.0, "lower",  10.0),
    ("sleep_mw",      "Sleep Power",    "mW",  "<= 800 mW",  lambda v: v <= 800.0,  "lower",  10.0),
    ("battery_mv",    "Battery Volt",   "mV",  "info",       None,                  None,     None),
    ("battery_ma",    "Battery Curr",   "mA",  "info",       None,                  None,     None),
    ("bat_temp_c",    "Battery Temp",   "C",   "< 55 C",     lambda v: v < 55.0,    "lower",  None),
    ("tsens_max_c",   "TSENS Max",      "C",   "< 95 C",     lambda v: v < 95.0,    "lower",  None),
    ("cpu_perf_mhz",  "CPU Perf",       "MHz", "info",       None,                  None,     None),
    ("cpu_prime_mhz", "CPU Prime",      "MHz", "info",       None,                  None,     None),
    ("gpu_mhz",       "GPU Freq",       "MHz", "info",       None,                  None,     None),
    ("distinct_fps",  "Distinct FPS",   "fps", ">= 115 fps", lambda v: v >= 115.0,  "higher", 5.0),
    ("fps_p99_ms",    "Frame P99",      "ms",  "<= 8.33 ms", lambda v: v <= 8.33,   "lower",  10.0),
    ("bl_pct",        "Backlight",      "%",   "info",       None,                  None,     None),
]

def fmt_val(v, unit: str) -> str:
    if v is None:
        return "—"
    return f"{v:.2f} {unit}"

def fmt_delta(bv, cv, unit: str) -> str:
    if bv is None or cv is None:
        return "—"
    d = cv - bv
    sign = "+" if d >= 0 else ""
    if bv != 0:
        pct = (d / abs(bv)) * 100.0
        return f"{sign}{d:.2f} {unit} ({sign}{pct:.1f}%)"
    return f"{sign}{d:.2f} {unit}"

lines = [
    f"# Stage 7 Benchmark Diff: `{base.get('tag', base_p.stem)}` -> `{curr.get('tag', curr_p.stem)}`",
    "",
    "| Metric | Baseline | Current | Delta | Target | Status |",
    "| :--- | ---: | ---: | ---: | :--- | :---: |",
]

any_warn = False
for key, label, unit, tgt_desc, tgt_fn, direction, reg_pct in SPECS:
    bv = bm.get(key)
    cv = cm.get(key)
    if bv is None and cv is None and tgt_fn is None:
        continue

    status = "N/A"
    if cv is not None:
        if tgt_fn is not None:
            ok_target = tgt_fn(cv)
            status = "PASS" if ok_target else "WARN (target)"
            if not ok_target:
                any_warn = True
        else:
            status = "INFO"

        if bv is not None and direction == "lower":
            if key == "tsens_max_c" and (cv - bv) > 5.0:
                status = "WARN (+>5C)" if status == "PASS" else status + " +>5C"
                any_warn = True
            elif reg_pct is not None and bv > 0 and ((cv - bv) / bv) * 100.0 > reg_pct:
                status = f"WARN (+>{reg_pct:.0f}%)" if status == "PASS" else status + " reg"
                any_warn = True
        elif bv is not None and direction == "higher":
            if reg_pct is not None and bv > 0 and ((bv - cv) / bv) * 100.0 > reg_pct:
                status = f"WARN (->{reg_pct:.0f}%)" if status == "PASS" else status + " reg"
                any_warn = True

    lines.append(
        f"| {label} (`{key}`) | {fmt_val(bv, unit)} | {fmt_val(cv, unit)} | "
        f"{fmt_delta(bv, cv, unit)} | {tgt_desc} | **{status}** |"
    )

lines.extend([
    "",
    f"- Overall: **{'WARN — review regressions/targets above' if any_warn else 'PASS'}**",
    f"- Baseline: `{base_p}` | Current: `{curr_p}`",
])

report = "\n".join(lines) + "\n"
sys.stdout.write(report)
if out_p:
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_text(report, encoding="utf-8")
    print(f"OK: diff report written -> {out_p}", file=sys.stderr)
PYEOF
}

case "$MODE" in
  parse)
    [[ -n "$TAG" ]] || TAG="$(basename "${LOG_PATH%.*}")"
    [[ -n "$OUT_PATH" ]] || OUT_PATH="$OUT_DIR/${TAG}.json"
    run_parse_python "$LOG_PATH" "$TAG" "$OUT_PATH"
    ;;
  diff)
    run_diff_python "$DIFF_BASE" "$DIFF_CURR" "$OUT_PATH"
    ;;
  capture)
    if ! [[ "$DURATION" =~ ^[0-9]+$ ]] || [[ "$DURATION" -lt 1 ]]; then
      echo "ERROR: --duration must be a positive integer" >&2
      exit 2
    fi
    if ! [[ "$INTERVAL" =~ ^[0-9]+$ ]] || [[ "$INTERVAL" -lt 1 ]]; then
      echo "ERROR: --interval must be a positive integer" >&2
      exit 2
    fi
    mkdir -p "$OUT_DIR"

    # Find previous baseline JSON before writing the new one
    PREV_JSON="$BASELINE"
    if [[ -z "$PREV_JSON" ]]; then
      PREV_JSON="$(python3 - "$OUT_DIR" "${TAG}.json" <<'PYEOF'
import sys
from pathlib import Path
d = Path(sys.argv[1])
skip = sys.argv[2]
cands = [p for p in d.glob("*.json") if p.name != skip]
cands.sort(key=lambda p: p.stat().st_mtime, reverse=True)
if cands:
    print(cands[0])
PYEOF
)"
    fi

    RAW_LOG="$OUT_DIR/${TAG}.log"
    OUT_JSON="${OUT_PATH:-$OUT_DIR/${TAG}.json}"
    TMP_SCRIPT="$(mktemp /tmp/bench_stage7.XXXXXX.steps)"
    trap 'rm -f "$TMP_SCRIPT"' EXIT

    # Build a single continuous probe script (avoids opening/closing serial repeatedly)
    SAMPLES=$(( (DURATION + INTERVAL - 1) / INTERVAL ))
    [[ "$SAMPLES" -lt 1 ]] && SAMPLES=1
    {
      echo "@fail-regex PANIC|panic\(cpu|watchdog"
      echo "exec?:bench begin idle::\[bench\] BEGIN idle::3"
      for ((i = 1; i <= SAMPLES; i++)); do
        echo "exec?:sys snap::\[sys\] snap:|unknown::4"
        echo "exec?:s6 thermal::\[thermal\]|tsens|usage::4"
        echo "exec?:s6 freq::\[freq\]|MHz|usage::4"
        if [[ "$i" -lt "$SAMPLES" ]]; then
          echo "sleep:$INTERVAL"
        fi
      done
      echo "exec?:bench end idle::\[bench\] END idle::3"
    } > "$TMP_SCRIPT"

    USB_ARGS=(--wait 15 --script "$TMP_SCRIPT" --log "$RAW_LOG" --tail 1.0)
    if [[ -n "$PORT" ]]; then
      USB_ARGS=(--port "$PORT" "${USB_ARGS[@]}")
    fi

    echo "==> Capturing Stage 7 telemetry tag='$TAG' (${SAMPLES} samples @ ${INTERVAL}s, ~${DURATION}s) -> $RAW_LOG"
    python3 -u "$ROOT/scripts/usb_console.py" "${USB_ARGS[@]}"
    run_parse_python "$RAW_LOG" "$TAG" "$OUT_JSON"

    if [[ -n "$PREV_JSON" && -f "$PREV_JSON" ]]; then
      echo ""
      run_diff_python "$PREV_JSON" "$OUT_JSON" "$OUT_DIR/${TAG}-diff.md"
    fi
    ;;
  *)
    echo "ERROR: specify one of --capture <tag>, --parse-log <log>, or --diff <base.json> <curr.json>" >&2
    exit 2
    ;;
esac
