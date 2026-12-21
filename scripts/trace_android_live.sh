#!/usr/bin/env bash
# Strictly READ-ONLY, zero-flash, auto-cleaning stock Android live kernel tracer
# for OPPO Pad Mini (OPD2515).
#
# Primary backend (Plan 1): Zero-libc arm64 eBPF kprobe/kretprobe + ringbuf
#   - Captures FULL raw binary payloads via bpf_probe_read_kernel()
#   - Uses Linux kprobe PMU (auto-detaches on process exit / SIGKILL)
# Fallback backend (Plan 2): /sys/kernel/tracing/kprobe_events + trace_pipe
#
# Output goes exclusively to gitignored: capture/live-trace/<tag>/
# Temporary files on device exist ONLY in /data/local/tmp/ and are removed on exit.
#
# Usage:
#   bash scripts/trace_android_live.sh <tag> --subsys=<wifi|bt|power|custom> [options]
#
# Options:
#   --subsys=wifi|bt|power|custom   Subsystem probe bundle (required or default: wifi)
#   --duration=<sec>                Capture window in seconds (default: 10 for bt/power/custom)
#   --probe=<sym1,sym2,...>         Custom kernel symbols for --subsys=custom (prefix r: for kretprobe)
#   --no-toggle                     For wifi: skip Wi-Fi OFF->ON cycle, just trace live + scan
#   --backend=auto|ebpf|kprobe      Force backend (default: auto -> prefers eBPF)
set -euo pipefail

if [ $# -lt 1 ]; then
  echo "Usage: $0 <tag> --subsys=<wifi|bt|power|custom> [--duration=SEC] [--probe=sym1,sym2] [--no-toggle]" >&2
  exit 1
fi

TAG="$1"
shift
SUBSYS="wifi"
DURATION=""
CUSTOM_PROBES=""
NO_TOGGLE=0
BACKEND="auto"

for arg in "$@"; do
  case "$arg" in
    --subsys=*)   SUBSYS="${arg#--subsys=}" ;;
    --duration=*) DURATION="${arg#--duration=}" ;;
    --probe=*)    CUSTOM_PROBES="${arg#--probe=}" ;;
    --no-toggle)  NO_TOGGLE=1 ;;
    --backend=*)  BACKEND="${arg#--backend=}" ;;
    -h|--help)
      sed -n '2,22p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown argument: $arg" >&2
      exit 1
      ;;
  esac
done

case "$SUBSYS" in
  wifi|bt|power|custom) ;;
  *) echo "Invalid --subsys=$SUBSYS (expected: wifi|bt|power|custom)" >&2; exit 1 ;;
esac
if [ "$SUBSYS" = "custom" ] && [ -z "$CUSTOM_PROBES" ]; then
  echo "ERROR: --subsys=custom requires --probe=sym1,sym2" >&2
  exit 1
fi

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$REPO_ROOT/capture/live-trace/$TAG"
mkdir -p "$OUT"

REMOTE_BIN="/data/local/tmp/opd2515_ebpf_trace"
REMOTE_OUT="/data/local/tmp/opd2515_trace.bin"
REMOTE_LOG="/data/local/tmp/opd2515_trace.stderr"
REMOTE_PID_FILE="/data/local/tmp/opd2515_trace.pid"
LOCAL_BIN="$REPO_ROOT/work/ebpf/opd2515_ebpf_trace"
ORIG_SCAN_ALWAYS=""
RESTORE_WIFI_ON=0

su_sh() {
  adb shell "su -c $(printf '%q' "$1")"
}

# =========================================================================
# Mandatory cleanup trap (runs on EXIT, INT, TERM)
# =========================================================================
CLEANED=0
cleanup() {
  local rc=$?
  if [ "$CLEANED" -eq 1 ]; then
    exit "$rc"
  fi
  CLEANED=1
  set +e
  echo "[cleanup] Stopping remote tracers and resetting kernel trace hooks..." >&2
  adb shell "su -c '
    if [ -f $REMOTE_PID_FILE ]; then
      pid=\$(cat $REMOTE_PID_FILE 2>/dev/null)
      if [ -n \"\$pid\" ]; then
        kill -INT \"\$pid\" 2>/dev/null || true
        sleep 0.4
        kill -TERM \"\$pid\" 2>/dev/null || true
        sleep 0.2
        kill -KILL \"\$pid\" 2>/dev/null || true
      fi
    fi
    pkill -INT -x opd2515_ebpf_trace 2>/dev/null || true
    sleep 0.2
    pkill -KILL -x opd2515_ebpf_trace 2>/dev/null || true
    # Always ensure tracefs tracing_on=0 and kprobe_events is empty
    for t in /sys/kernel/tracing /sys/kernel/debug/tracing; do
      if [ -w \"\$t/tracing_on\" ]; then echo 0 > \"\$t/tracing_on\" 2>/dev/null || true; fi
      if [ -w \"\$t/events/kprobes/enable\" ]; then echo 0 > \"\$t/events/kprobes/enable\" 2>/dev/null || true; fi
      if [ -w \"\$t/kprobe_events\" ]; then : > \"\$t/kprobe_events\" 2>/dev/null || true; fi
    done
    rm -f $REMOTE_BIN $REMOTE_OUT $REMOTE_LOG $REMOTE_PID_FILE
  '" >/dev/null 2>&1 || true
  if [ "$ORIG_SCAN_ALWAYS" = "1" ]; then
    adb shell "su -c 'cmd wifi set-scan-always-available enabled'" >/dev/null 2>&1 || true
  fi
  if [ "$RESTORE_WIFI_ON" -eq 1 ]; then
    adb shell "su -c 'cmd wifi set-wifi-enabled enabled'" >/dev/null 2>&1 || true
  fi
  exit "$rc"
}
trap cleanup EXIT INT TERM

echo "================================================================"
echo " OPD2515 Stock Android Live Dynamic Tracer (Read-Only / Auto-Clean)"
echo " Tag     : $TAG"
echo " Subsys  : $SUBSYS"
echo " Output  : $OUT (gitignored)"
echo "================================================================"

echo "[1/6] Checking ADB, root (su), and kernel tracing capabilities..."
adb get-state >/dev/null
su_sh "id" | grep -q "uid=0"

CAP_REPORT="$(su_sh '
  echo "UNAME=$(uname -r)"
  echo "KPROBE_PMU=$(cat /sys/bus/event_source/devices/kprobe/type 2>/dev/null || echo none)"
  echo "BPF_FS=$([ -d /sys/fs/bpf ] && echo yes || echo no)"
  if [ -r /proc/config.gz ]; then
    echo "CFG_BPF=$(zcat /proc/config.gz | grep -c "^CONFIG_BPF_SYSCALL=y$" || true)"
    echo "CFG_KPROBES=$(zcat /proc/config.gz | grep -c "^CONFIG_KPROBES=y$" || true)"
    echo "CFG_KPROBE_EVENTS=$(zcat /proc/config.gz | grep -c "^CONFIG_KPROBE_EVENTS=y$" || true)"
  else
    echo "CFG_BPF=0"
    echo "CFG_KPROBES=0"
    echo "CFG_KPROBE_EVENTS=0"
  fi
' | tr -d '\r')"
echo "$CAP_REPORT" | tee "$OUT/capabilities.txt"

KPROBE_PMU="$(echo "$CAP_REPORT" | awk -F= '/^KPROBE_PMU=/{print $2}')"
CFG_BPF="$(echo "$CAP_REPORT" | awk -F= '/^CFG_BPF=/{print $2}')"
CFG_KPROBES="$(echo "$CAP_REPORT" | awk -F= '/^CFG_KPROBES=/{print $2}')"

SELECTED_BACKEND="$BACKEND"
if [ "$SELECTED_BACKEND" = "auto" ]; then
  if [ "$CFG_BPF" = "1" ] && [ "$CFG_KPROBES" = "1" ] && [ "$KPROBE_PMU" != "none" ] && [ -n "$KPROBE_PMU" ]; then
    SELECTED_BACKEND="ebpf"
  else
    SELECTED_BACKEND="kprobe"
  fi
fi
echo "  Selected backend: $SELECTED_BACKEND"

if [ "$SELECTED_BACKEND" = "ebpf" ]; then
  # Build eBPF tracer binary on Mac if missing or older than sources
  NEED_BUILD=0
  if [ ! -x "$LOCAL_BIN" ]; then
    NEED_BUILD=1
  else
    for src in "$REPO_ROOT/scripts/ebpf/opd2515_trace_abi.h" \
               "$REPO_ROOT/scripts/ebpf/opd2515_trace.bpf.c" \
               "$REPO_ROOT/scripts/ebpf/opd2515_loader.c" \
               "$REPO_ROOT/scripts/ebpf/gen_bpf_header.py"; do
      if [ "$src" -nt "$LOCAL_BIN" ]; then NEED_BUILD=1; fi
    done
  fi
  if [ "$NEED_BUILD" -eq 1 ]; then
    echo "[2/6] Building arm64 static eBPF tracer..."
    bash "$REPO_ROOT/scripts/ebpf/build_ebpf.sh"
  else
    echo "[2/6] Using up-to-date arm64 static eBPF tracer ($LOCAL_BIN)"
  fi

  adb push "$LOCAL_BIN" "$REMOTE_BIN" >/dev/null
  su_sh "chmod 755 $REMOTE_BIN"
else
  echo "[2/6] Using Plan 2 fallback: tracefs kprobe_events (zero-compile)"
fi

# =========================================================================
# Helper to start/stop eBPF tracer on device
# =========================================================================
start_ebpf_tracer() {
  local extra_args="$1"
  su_sh "rm -f $REMOTE_OUT $REMOTE_LOG $REMOTE_PID_FILE
    nohup $REMOTE_BIN --subsys=$SUBSYS --out=$REMOTE_OUT $extra_args > /dev/null 2> $REMOTE_LOG < /dev/null &
    echo \$! > $REMOTE_PID_FILE"
  # Wait up to 5 seconds for OPD2515_TRACE_READY
  local ready=0
  for _ in $(seq 1 25); do
    if su_sh "grep -q 'OPD2515_TRACE_READY' $REMOTE_LOG 2>/dev/null"; then
      ready=1
      break
    fi
    sleep 0.2
  done
  su_sh "cat $REMOTE_LOG 2>/dev/null || true"
  if [ "$ready" -ne 1 ]; then
    echo "ERROR: eBPF tracer failed to reach READY state!" >&2
    exit 1
  fi
}

stop_ebpf_tracer() {
  su_sh "
    if [ -f $REMOTE_PID_FILE ]; then
      pid=\$(cat $REMOTE_PID_FILE)
      kill -INT \"\$pid\" 2>/dev/null || true
      for i in 1 2 3 4 5 6 7 8 9 10; do
        kill -0 \"\$pid\" 2>/dev/null || break
        sleep 0.2
      done
    fi
  "
  su_sh "cat $REMOTE_LOG 2>/dev/null || true" | tee "$OUT/tracer_stderr.txt"
}

# =========================================================================
# Plan 2 fallback (tracefs kprobe_events) for kernels without BPF_SYSCALL
# =========================================================================
run_kprobe_fallback() {
  local dur="${DURATION:-10}"
  echo "[3/6] Setting up tracefs kprobe_events fallback for subsys=$SUBSYS (${dur}s)..."
  su_sh '
    T=/sys/kernel/tracing
    echo 0 > "$T/tracing_on"
    : > "$T/trace"
    : > "$T/kprobe_events"
    if [ "'"$SUBSYS"'" = "wifi" ]; then
      echo "p:wmi_tx wmi_unified_cmd_send_fl cmd_id=%x3:u32 len=%x2:u32 data=+0(+0xe0(%x1)):x64" >> "$T/kprobe_events"
      echo "r:wmi_tx_r wmi_unified_cmd_send_fl ret=%x0:s32" >> "$T/kprobe_events"
      echo "p:wmi_rx __wmi_control_rx hdr=+0(+0xe0(%x1)):u32 len=+0x70(%x1):u32" >> "$T/kprobe_events"
      echo "p:icnss_smp2p icnss_send_smp2p val=%x1:u32 idx=%x2:u32" >> "$T/kprobe_events"
    elif [ "'"$SUBSYS"'" = "bt" ]; then
      echo "p:bt_tx hci_send_frame len=+0x70(%x1):u32" >> "$T/kprobe_events"
      echo "p:bt_rx hci_recv_frame len=+0x70(%x1):u32" >> "$T/kprobe_events"
    elif [ "'"$SUBSYS"'" = "power" ]; then
      echo "p:rpmh rpmh_write state=%x1:u32 n=%x3:u32" >> "$T/kprobe_events"
    fi
    echo 1 > "$T/events/kprobes/enable"
    echo 1 > "$T/tracing_on"
  '
  if [ "$SUBSYS" = "wifi" ] && [ "$NO_TOGGLE" -eq 0 ]; then
    su_sh "cmd wifi set-wifi-enabled enabled" >/dev/null || true
    sleep 5
    su_sh "cmd wifi start-scan" >/dev/null || true
    sleep 4
  else
    sleep "$dur"
  fi
  su_sh '
    T=/sys/kernel/tracing
    echo 0 > "$T/tracing_on"
    cat "$T/trace"
    echo 0 > "$T/events/kprobes/enable"
    : > "$T/kprobe_events"
  ' > "$OUT/kprobe_trace.txt"
  echo "  Saved fallback trace -> $OUT/kprobe_trace.txt"
  return 0
}

# =========================================================================
# Execute subsystem capture scenario
# =========================================================================
if [ "$SELECTED_BACKEND" = "kprobe" ]; then
  if [ "$SUBSYS" = "wifi" ] && [ "$NO_TOGGLE" -eq 0 ]; then
    su_sh "cmd wifi set-wifi-enabled disabled" >/dev/null || true
    sleep 2
  fi
  run_kprobe_fallback
  exit 0
fi

# --- Plan 1 (eBPF kprobe) ---
if [ "$SUBSYS" = "wifi" ]; then
  echo "[3/6] Capturing Wi-Fi full cold-init -> scan window..."
  su_sh "dmesg -c >/dev/null 2>&1 || true"
  if [ "$NO_TOGGLE" -eq 0 ]; then
    ORIG_SCAN_ALWAYS="$(su_sh "settings get global wifi_scan_always_enabled 2>/dev/null || echo 0" | tr -d '\r')"
    RESTORE_WIFI_ON=1
    if [ "$ORIG_SCAN_ALWAYS" = "1" ]; then
      echo "  -> Temporarily disabling wifi_scan_always_enabled (will restore on exit)..."
      su_sh "cmd wifi set-scan-always-available disabled" >/dev/null 2>&1 || true
    fi
    echo "  -> Turning Wi-Fi OFF (waiting for full driver/FW shutdown)..."
    su_sh "cmd wifi set-wifi-enabled disabled" >/dev/null 2>&1 || su_sh "svc wifi disable" >/dev/null 2>&1 || true
    # Wait until wlan0 interface disappears or goes down (up to 8s)
    for _ in $(seq 1 16); do
      if ! su_sh "ip link show wlan0 >/dev/null 2>&1"; then
        echo "  -> wlan0 removed (cold shutdown confirmed)."
        break
      fi
      sleep 0.5
    done
    sleep 1.5
  fi

  echo "  -> Starting eBPF kprobe tracer (16 hooks: WMI TX/RX + QMI TX/RX + icnss2 SMP2P/Power)..."
  start_ebpf_tracer ""

  if [ "$NO_TOGGLE" -eq 0 ]; then
    echo "  -> Turning Wi-Fi ON (cold init)..."
    su_sh "cmd wifi set-wifi-enabled enabled" >/dev/null 2>&1 || su_sh "svc wifi enable" >/dev/null 2>&1 || true
    RESTORE_WIFI_ON=0
    # Wait until wlan0 exists & WMI init settles
    for _ in $(seq 1 24); do
      if su_sh "ip link show wlan0 >/dev/null 2>&1"; then
        break
      fi
      sleep 0.5
    done
    sleep 3.5
  fi

  echo "  -> Triggering active scan (cmd wifi start-scan)..."
  su_sh "cmd wifi start-scan" >/dev/null 2>&1 || true
  sleep 4.5

  echo "  -> Capturing scan results & kernel dmesg..."
  su_sh "cmd wifi list-scan-results 2>/dev/null || iw dev wlan0 scan dump 2>/dev/null | head -n 120 || true" > "$OUT/scan_results.txt"
  su_sh "dmesg 2>/dev/null || true" > "$OUT/dmesg_window.txt"

  echo "[4/6] Stopping eBPF tracer and pulling raw binary trace..."
  stop_ebpf_tracer
  adb pull "$REMOTE_OUT" "$OUT/raw_trace.bin" >/dev/null

elif [ "$SUBSYS" = "bt" ]; then
  dur="${DURATION:-10}"
  echo "[3/6] Capturing Bluetooth HCI + QMI for ${dur}s..."
  start_ebpf_tracer "--duration=$dur"
  sleep "$dur"
  stop_ebpf_tracer
  adb pull "$REMOTE_OUT" "$OUT/raw_trace.bin" >/dev/null

elif [ "$SUBSYS" = "power" ]; then
  dur="${DURATION:-8}"
  echo "[3/6] Capturing Stage-7 Power (RPMh / clk / regulator) for ${dur}s..."
  start_ebpf_tracer "--duration=$dur"
  sleep "$dur"
  stop_ebpf_tracer
  adb pull "$REMOTE_OUT" "$OUT/raw_trace.bin" >/dev/null

elif [ "$SUBSYS" = "custom" ]; then
  dur="${DURATION:-8}"
  echo "[3/6] Capturing custom probes ($CUSTOM_PROBES) for ${dur}s..."
  start_ebpf_tracer "--duration=$dur --probe=$CUSTOM_PROBES"
  sleep "$dur"
  stop_ebpf_tracer
  adb pull "$REMOTE_OUT" "$OUT/raw_trace.bin" >/dev/null
fi

echo "[5/6] Decoding raw binary trace -> stock_trace.jsonl + summary..."
python3 "$REPO_ROOT/scripts/ebpf/parse_trace_bin.py" \
  "$OUT/raw_trace.bin" \
  "$OUT/stock_trace.jsonl" \
  --subsys "$SUBSYS" \
  --summary "$OUT/stock_trace_summary.txt"

# Explicit cleanup before final audit so we can verify zero leftover kernel hooks/procs
su_sh "
  for t in /sys/kernel/tracing /sys/kernel/debug/tracing; do
    if [ -w \"\$t/tracing_on\" ]; then echo 0 > \"\$t/tracing_on\" 2>/dev/null || true; fi
    if [ -w \"\$t/kprobe_events\" ]; then : > \"\$t/kprobe_events\" 2>/dev/null || true; fi
  done
  rm -f $REMOTE_BIN $REMOTE_OUT $REMOTE_LOG $REMOTE_PID_FILE
"

echo "[6/6] Running non-empty capture audit + post-exit zero-leftover check..."
EMPTY_FAIL=0
REQ_FILES=("raw_trace.bin" "stock_trace.jsonl" "stock_trace_summary.txt" "capabilities.txt" "tracer_stderr.txt")
if [ "$SUBSYS" = "wifi" ]; then
  REQ_FILES+=("scan_results.txt" "dmesg_window.txt")
fi
for rel in "${REQ_FILES[@]}"; do
  f="$OUT/$rel"
  if [ ! -f "$f" ]; then
    printf "  [FAIL: MISSING!]     %s\n" "$rel"
    EMPTY_FAIL=$((EMPTY_FAIL + 1))
  else
    sz="$(wc -c < "$f" | tr -d ' ')"
    if [ "$sz" -eq 0 ]; then
      printf "  [FAIL: EMPTY 0 B!]   %s\n" "$rel"
      EMPTY_FAIL=$((EMPTY_FAIL + 1))
    else
      printf "  [OK %10s B]   %s\n" "$sz" "$rel"
    fi
  fi
done

CLEAN_CHECK="$(su_sh '
  echo "tracing_on=$(cat /sys/kernel/tracing/tracing_on 2>/dev/null || echo ?)"
  echo "kprobe_events_bytes=$(wc -c < /sys/kernel/tracing/kprobe_events 2>/dev/null | tr -d " ")"
  echo "leftover_procs=$(pgrep -x opd2515_ebpf_trace 2>/dev/null | wc -l | tr -d " ")"
  echo "leftover_tmp=$(ls /data/local/tmp/opd2515_* 2>/dev/null | wc -l | tr -d " ")"
' | tr -d '\r')"
echo "Post-exit device verification:"
echo "$CLEAN_CHECK" | sed 's/^/  /'

TRACING_ON="$(echo "$CLEAN_CHECK" | awk -F= '/^tracing_on=/{print $2}')"
KPROBE_BYTES="$(echo "$CLEAN_CHECK" | awk -F= '/^kprobe_events_bytes=/{print $2}')"
LEFTOVER_PROCS="$(echo "$CLEAN_CHECK" | awk -F= '/^leftover_procs=/{print $2}')"

if [ "$TRACING_ON" != "0" ] || [ "$KPROBE_BYTES" != "0" ] || [ "$LEFTOVER_PROCS" != "0" ]; then
  echo "ERROR: Post-exit kernel cleanup verification failed!" >&2
  exit 3
fi

if [ "$EMPTY_FAIL" -gt 0 ]; then
  echo "ERROR: $EMPTY_FAIL critical output file(s) missing or 0 bytes!" >&2
  exit 2
fi

LINE_CNT="$(wc -l < "$OUT/stock_trace.jsonl" | tr -d ' ')"
echo "================================================================"
echo " CAPTURE OK: $LINE_CNT structured events -> $OUT/stock_trace.jsonl"
echo "================================================================"
