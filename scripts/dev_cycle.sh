#!/usr/bin/env bash
# One-command fast development loop for OPPO Pad Mini (OPD2515) macOS bring-up:
#   1. Fast-Fail Gate C (<1s) + incremental kernel & payload compile (`build_and_audit.sh --build-only`).
#      Stops immediately on unit-test or compile error without rebooting the tablet.
#   2. Overlaps async 0-button `reboot gbl` (USB-C serial -> SSH / auto USB-C ECM en1 IPv6 SSH -> rooted Android SDAM one-shot)
#      with `build_and_audit.sh --pack-and-audit-only`. Refuses to boot if ANY of the 4 gates fails.
#   3. Memory-only `fastboot boot` + event-driven serial probe + automatic post-decode summary.
#
# Usage:
#   bash scripts/dev_cycle.sh [--probe <name|path>] [--post-decode <wifi|bt|power|fastchg|touch|video|general|auto|none>] \
#     [--log <path>] [--output <img_path>] [--summary-out <path>] \
#     [--no-reboot] [--no-overlap] [--no-fast-gate-c] [--wait-fastboot SEC] [--dry-run] \
#     [-- <extra boot_and_probe/usb_console args>]
#
# Examples:
#   bash scripts/dev_cycle.sh --probe wifi_s1 --post-decode wifi --log out/boot89-s1.log
#   bash scripts/dev_cycle.sh --probe stage7_power --post-decode power --dry-run
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$ROOT"

PROBE_NAME=""
POST_DECODE=""
LOG_PATH=""
OUTPUT_IMG="out/opd2515-stage6b.img"
OUTPUT_IMG_EXPLICIT=0
SUMMARY_OUT=""
NO_REBOOT=0
NO_OVERLAP=0
NO_FAST_GATE_C=0
WAIT_FB=45
LEASE_OWNER="${OPD_LEASE_OWNER:-}"
LEASE_WAIT="${OPD_LEASE_WAIT_SEC:-300}"
DRY_RUN=0
EXTRA_ARGS=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --probe)
      [[ $# -ge 2 ]] || { echo "ERROR: --probe requires an argument" >&2; exit 2; }
      PROBE_NAME="$2"; shift 2 ;;
    --post-decode)
      [[ $# -ge 2 ]] || { echo "ERROR: --post-decode requires an argument" >&2; exit 2; }
      POST_DECODE="$2"; shift 2 ;;
    --log)
      [[ $# -ge 2 ]] || { echo "ERROR: --log requires an argument" >&2; exit 2; }
      LOG_PATH="$2"; shift 2 ;;
    --output)
      [[ $# -ge 2 ]] || { echo "ERROR: --output requires an argument" >&2; exit 2; }
      OUTPUT_IMG="$2"; OUTPUT_IMG_EXPLICIT=1; shift 2 ;;
    --summary-out)
      [[ $# -ge 2 ]] || { echo "ERROR: --summary-out requires an argument" >&2; exit 2; }
      SUMMARY_OUT="$2"; shift 2 ;;
    --wait-fastboot)
      [[ $# -ge 2 ]] || { echo "ERROR: --wait-fastboot requires seconds" >&2; exit 2; }
      WAIT_FB="$2"; shift 2 ;;
    --lease-owner)
      [[ $# -ge 2 ]] || { echo "ERROR: --lease-owner requires a name" >&2; exit 2; }
      LEASE_OWNER="$2"; shift 2 ;;
    --lease-wait)
      [[ $# -ge 2 ]] || { echo "ERROR: --lease-wait requires seconds" >&2; exit 2; }
      LEASE_WAIT="$2"; shift 2 ;;
    --no-reboot)      NO_REBOOT=1; shift ;;
    --no-overlap)     NO_OVERLAP=1; shift ;;
    --no-fast-gate-c) NO_FAST_GATE_C=1; shift ;;
    --dry-run)        DRY_RUN=1; shift ;;
    --)
      shift
      EXTRA_ARGS+=("$@")
      break
      ;;
    -h|--help)
      sed -n '2,17p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $1 (use '--' before extra boot_and_probe/usb_console args)" >&2
      exit 2
      ;;
  esac
done

if ! [[ "$WAIT_FB" =~ ^[0-9]+$ ]] || [[ "$WAIT_FB" -lt 4 ]]; then
  echo "ERROR: --wait-fastboot must be an integer >= 4 (got '$WAIT_FB')" >&2
  exit 2
fi

RESOLVED_PROBE=""
if [[ -n "$PROBE_NAME" ]]; then
  if [[ -f "$PROBE_NAME" ]]; then
    RESOLVED_PROBE="$PROBE_NAME"
  elif [[ -f "$ROOT/scripts/probes/${PROBE_NAME}.steps" ]]; then
    RESOLVED_PROBE="$ROOT/scripts/probes/${PROBE_NAME}.steps"
  elif [[ -f "$ROOT/scripts/probes/${PROBE_NAME}" ]]; then
    RESOLVED_PROBE="$ROOT/scripts/probes/${PROBE_NAME}"
  else
    echo "ERROR: probe script not found for '$PROBE_NAME' (checked path and scripts/probes/${PROBE_NAME}.steps)" >&2
    exit 2
  fi
fi

if [[ -z "$POST_DECODE" ]]; then
  _PROBE_BASE="$(basename "${PROBE_NAME%.steps}")"
  case "$_PROBE_BASE" in
    wifi*|*airdrop*) POST_DECODE="wifi" ;;
    bt*)   POST_DECODE="bt" ;;
    *fastchg*|*chg*) POST_DECODE="fastchg" ;;
    *power*|*stage7*|*hwmon*|*perf*|*coldboot*|*low_fps*|*ufs*) POST_DECODE="power" ;;
    *touch*|*kbd*|*pen*|*autorotate*) POST_DECODE="touch" ;;
    *video*) POST_DECODE="video" ;;
    *)     POST_DECODE="auto" ;;
  esac
  unset _PROBE_BASE
fi

case "$POST_DECODE" in
  wifi|bt|power|fastchg|touch|video|general|auto|none) ;;
  *)
    echo "ERROR: invalid --post-decode '$POST_DECODE' (expected wifi|bt|power|fastchg|touch|video|general|auto|none)" >&2
    exit 2
    ;;
esac

if [[ -f "$ROOT/scripts/setup_worktree.sh" ]]; then
  if [[ ! -e "$ROOT/work" || ! -e "$ROOT/out" || ! -e "$ROOT/inputs" || ! -e "$ROOT/capture" ]]; then
    bash "$ROOT/scripts/setup_worktree.sh" --quiet || true
  fi
  if [[ "$OUTPUT_IMG_EXPLICIT" -eq 0 ]]; then
    OUTPUT_IMG="$(bash "$ROOT/scripts/setup_worktree.sh" --default-output-img)"
  fi
fi

if [[ -z "$LOG_PATH" ]]; then
  LOG_PATH="out/dev-cycle-$(date +%Y%m%d-%H%M%S).log"
fi

BUILD_ROOT="${OPD_BUILD_ROOT:-$ROOT}"
if [[ ! -f "$BUILD_ROOT/scripts/build_and_audit.sh" ]]; then
  echo "ERROR: scripts/build_and_audit.sh not found under BUILD_ROOT='$BUILD_ROOT'" >&2
  exit 2
fi
BUILD_OUTPUT_IMG="$OUTPUT_IMG"
if [[ "$BUILD_OUTPUT_IMG" != /* ]]; then
  BUILD_OUTPUT_IMG="$ROOT/$BUILD_OUTPUT_IMG"
fi

BUILD_ONLY_CMD=(bash "$BUILD_ROOT/scripts/build_and_audit.sh" --build-only --output "$BUILD_OUTPUT_IMG")
if [[ "$NO_FAST_GATE_C" -eq 1 ]]; then
  BUILD_ONLY_CMD+=(--no-fast-gate-c)
fi
PACK_AUDIT_CMD=(bash "$BUILD_ROOT/scripts/build_and_audit.sh" --pack-and-audit-only --output "$BUILD_OUTPUT_IMG")
if [[ "$NO_FAST_GATE_C" -eq 0 ]]; then
  PACK_AUDIT_CMD+=(--skip-gate-c)
fi

BOOT_CMD=(bash "$ROOT/scripts/boot_and_probe.sh")
if [[ "$NO_REBOOT" -eq 0 ]]; then
  BOOT_CMD+=(--reboot-from-serial --reboot-from-adb --wait-fastboot "$WAIT_FB")
fi
if [[ -n "$RESOLVED_PROBE" ]]; then
  BOOT_CMD+=(--probe "$RESOLVED_PROBE")
fi
if [[ "$POST_DECODE" != "none" ]]; then
  BOOT_CMD+=(--post-decode "$POST_DECODE")
fi
if [[ -n "$SUMMARY_OUT" ]]; then
  BOOT_CMD+=(--summary-out "$SUMMARY_OUT")
fi
BOOT_CMD+=("$OUTPUT_IMG" "$LOG_PATH")
if [[ ${#EXTRA_ARGS[@]} -gt 0 ]]; then
  BOOT_CMD+=("${EXTRA_ARGS[@]}")
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
  echo "=== dev_cycle.sh DRY-RUN ==="
  echo "  Output image : $OUTPUT_IMG"
  echo "  Log path     : $LOG_PATH"
  echo "  Probe script : ${RESOLVED_PROBE:-(none)}"
  echo "  Post-decode  : $POST_DECODE"
  [[ -n "$SUMMARY_OUT" ]] && echo "  Summary out  : $SUMMARY_OUT"
  echo "  Reboot mode  : $( [[ "$NO_REBOOT" -eq 1 ]] && echo "disabled (--no-reboot)" || ( [[ "$NO_OVERLAP" -eq 1 ]] && echo "sequential (no overlap)" || echo "0-button overlapped with pack+audit (auto-defers if tablet lease is busy)" ) )"
  echo "  Device lease : mode=exclusive-boot owner=${LEASE_OWNER:-auto} wait=${LEASE_WAIT}s (Stage 1 compile holds build lock only)"
  echo ""
  echo "Stage 1 (Fast-Fail Gate C + incremental compile):"
  printf '  %q' "${BUILD_ONLY_CMD[@]}"; echo ""
  echo "Stage 2 (Pack + 4-gate audit"$( [[ "$NO_REBOOT" -eq 0 && "$NO_OVERLAP" -eq 0 ]] && echo " // overlapped async 0-button reboot gbl if serial/SSH/en1/ADB online" )"):"
  printf '  %q' "${PACK_AUDIT_CMD[@]}"; echo ""
  echo "Stage 3 (Memory-only fastboot boot + probe + post-decode):"
  printf '  %q' "${BOOT_CMD[@]}"; echo ""
  exit 0
fi

# Helpers for overlapped 0-button GBL reboot (never called in --dry-run)
find_serial_port() {
  python3 -c '
import glob
ports = sorted(glob.glob("/dev/cu.usbmodem*"))
for p in ports:
    if "OPD2515" in p:
        print(p)
        raise SystemExit(0)
if ports:
    print(ports[0])
'
}

find_adb_online() {
  command -v adb >/dev/null 2>&1 || return 0
  adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1; exit}'
}

find_ecm_ssh_target() {
  python3 - "$ROOT" <<'PY' 2>/dev/null || true
import sys
sys.path.insert(0, sys.argv[1] + "/scripts")
from ui_harness import discover_en1_ssh_target
_, target = discover_en1_ssh_target(wait_sec=3.0)
if target:
    print(f"macos@{target}")
PY
}

trigger_ssh_gbl_reboot() {
  local target="$1"
  local ssh_opts=(-o BatchMode=yes -o ConnectTimeout=4 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null)
  if [[ "$target" == *:* ]]; then
    ssh_opts=(-6 "${ssh_opts[@]}")
  fi
  ssh "${ssh_opts[@]}" "$target" "sysctl -w kern.opd2515_reboot_gbl=1" >/dev/null 2>&1
}

trigger_adb_gbl_oneshot() {
  local ser="$1"
  local remote_script='
set -e
f=""
matches=0
for d in /sys/bus/nvmem/devices/*; do
  [ -e "$d" ] || continue
  if [ -d "$d/of_node/restart@48" ] || [ -d "$d/device/of_node/restart@48" ]; then
    f="$d/nvmem"
    matches=$((matches + 1))
  fi
done
if [ "$matches" -ne 1 ] || [ ! -r "$f" ] || [ ! -w "$f" ]; then
  exit 1
fi
sz=$(dd if="$f" bs=1 skip=68 count=1 2>/dev/null | od -An -tu1 | tr -d " \n\t\r")
[ "$sz" = "4" ] || exit 2
drv=/sys/bus/platform/drivers/qcom-reboot-reason
if [ -d "$drv" ]; then
  [ -w "$drv/unbind" ] || exit 4
  for dev in "$drv"/*; do
    [ -L "$dev" ] || continue
    bn=$(basename "$dev")
    [ "$bn" = "module" ] && continue
    echo "$bn" > "$drv/unbind"
  done
fi
old=$(dd if="$f" bs=1 skip=72 count=1 2>/dev/null | od -An -tu1 | tr -d " \n\t\r")
new=$(( (old & 1) | 122 ))
oct=$(printf "%03o" "$new")
printf "\\$oct" | dd of="$f" bs=1 seek=72 count=1 conv=notrunc 2>/dev/null
rb=$(dd if="$f" bs=1 skip=72 count=1 2>/dev/null | od -An -tu1 | tr -d " \n\t\r")
[ "$rb" = "$new" ] || exit 3
'
  if adb -s "$ser" shell "su -c $(printf '%q' "$remote_script")" >/dev/null 2>&1; then
    adb -s "$ser" reboot
    return 0
  fi
  return 1
}

get_fastboot_product() {
  python3 -c '
import subprocess, sys
try:
    r = subprocess.run(["fastboot", "getvar", "product"], capture_output=True, text=True, timeout=4.0)
    for line in (r.stdout + "\n" + r.stderr).splitlines():
        if "product:" in line:
            print(line.split("product:", 1)[1].strip())
            sys.exit(0)
    sys.exit(1)
except subprocess.TimeoutExpired:
    sys.exit(3)
'
}

T_CYCLE=$SECONDS

if [[ -n "$LEASE_OWNER" ]]; then
  export OPD_LEASE_OWNER="$LEASE_OWNER"
fi
export OPD_LEASE_WAIT_SEC="$LEASE_WAIT"

OWNED_LEASE_TOKEN=""
LEASE_HB_PID=""
cleanup_dev_lease() {
  if [[ -n "$LEASE_HB_PID" ]]; then
    kill "$LEASE_HB_PID" >/dev/null 2>&1 || true
    wait "$LEASE_HB_PID" >/dev/null 2>&1 || true
    LEASE_HB_PID=""
  fi
  if [[ -n "$OWNED_LEASE_TOKEN" && -f "$ROOT/scripts/device_lease.py" ]]; then
    python3 "$ROOT/scripts/device_lease.py" release "$OWNED_LEASE_TOKEN" >/dev/null 2>&1 || true
    OWNED_LEASE_TOKEN=""
  fi
}
trap cleanup_dev_lease EXIT

echo "=== [dev_cycle 1/3] Fast-Fail Gate C + incremental compile (build lock only; tablet unlocked) ==="
"${BUILD_ONLY_CMD[@]}"

# Stage 2: Optionally overlap async 0-button reboot into GBL Fastboot with pack + 4-gate audit.
# Multi-thread safety: try non-blocking exclusive-boot lease BEFORE triggering async reboot gbl.
# If another T3 thread currently holds the tablet, skip overlap and finish pack + 4-gate audit first;
# Stage 3 (boot_and_probe.sh) will then enter the FIFO queue for exclusive-boot cleanly.
REBOOT_PID=""
DID_OVERLAP_REBOOT=0
OVERLAP_ALLOWED=1

if [[ "$NO_REBOOT" -eq 0 && "$NO_OVERLAP" -eq 0 && "${OPD_LEASE_BYPASS:-0}" != "1" && -f "$ROOT/scripts/device_lease.py" ]]; then
  ACQ_RC=0
  ACQ_JSON="$(python3 "$ROOT/scripts/device_lease.py" acquire \
    --mode exclusive-boot \
    --owner "${OPD_LEASE_OWNER:-dev_cycle}" \
    --holder-pid "$$" \
    --ttl 300 \
    --try \
    --json 2>&1)" || ACQ_RC=$?
  if [[ "$ACQ_RC" -eq 0 ]]; then
    PARSED_TOK="$(python3 -c 'import json,sys; d=json.loads(sys.argv[1]); print(d["token"]); print("1" if d.get("inherited") else "0")' "$ACQ_JSON" 2>/dev/null || true)"
    LEASE_TOK="$(printf '%s\n' "$PARSED_TOK" | sed -n '1p')"
    LEASE_INH="$(printf '%s\n' "$PARSED_TOK" | sed -n '2p')"
    if [[ -n "$LEASE_TOK" ]]; then
      export OPD_LEASE_TOKEN="$LEASE_TOK"
      export OPD_LEASE_MODE="exclusive-boot"
      if [[ "$LEASE_INH" == "0" ]]; then
        OWNED_LEASE_TOKEN="$LEASE_TOK"
        python3 - "$ROOT/scripts/device_lease.py" "$OWNED_LEASE_TOKEN" "$$" </dev/null >/dev/null 2>&1 <<'PY' &
import os, subprocess, sys, time
script, tok, parent_pid = sys.argv[1], sys.argv[2], int(sys.argv[3])
while True:
    time.sleep(30)
    try:
        os.kill(parent_pid, 0)
    except OSError:
        break
    r = subprocess.run([sys.executable, script, "renew", "--ttl", "300", tok],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if r.returncode != 0:
        break
PY
        LEASE_HB_PID=$!
      fi
    fi
  elif [[ "$ACQ_RC" -eq 75 ]]; then
    OVERLAP_ALLOWED=0
    echo "=== [dev_cycle 2/3] Tablet busy ($ACQ_JSON); deferring reboot & running pack + 4-gate audit first ==="
  else
    echo "ERROR: failed to acquire exclusive-boot lease (rc=$ACQ_RC): $ACQ_JSON" >&2
    exit "$ACQ_RC"
  fi
fi

if [[ "$NO_REBOOT" -eq 0 && "$NO_OVERLAP" -eq 0 && "$OVERLAP_ALLOWED" -eq 1 ]]; then
  # shellcheck disable=SC1091
  source "$ROOT/work/toolchain/env.sh"
  FB_DEVS="$(fastboot devices 2>/dev/null | awk 'NF' || true)"
  if [[ -z "$FB_DEVS" ]]; then
    SER_PORT="$(find_serial_port)"
    SSH_TARGET="${OPD2515_SSH_HOST:-}"
    ECM_SSH=""
    ADB_SER=""
    if [[ -z "$SER_PORT" && -z "$SSH_TARGET" ]]; then
      ECM_SSH="$(find_ecm_ssh_target)"
    fi
    if [[ -z "$SER_PORT" ]]; then
      ADB_SER="$(find_adb_online)"
    fi
    if [[ -n "$SER_PORT" ]]; then
      echo "=== [dev_cycle 2/3] Launching async 0-button 'reboot gbl' on $SER_PORT in parallel with pack + 4-gate audit ==="
      (
        python3 -u "$ROOT/scripts/usb_console.py" --port "$SER_PORT" --wait 2 --seconds 2.0 --send "reboot gbl" >/dev/null 2>&1 || true
      ) &
      REBOOT_PID=$!
      DID_OVERLAP_REBOOT=1
    elif [[ -n "$SSH_TARGET" ]] && trigger_ssh_gbl_reboot "$SSH_TARGET"; then
      echo "=== [dev_cycle 2/3] Triggered 0-button 'kern.opd2515_reboot_gbl=1' over SSH ($SSH_TARGET) in parallel with pack + 4-gate audit ==="
      DID_OVERLAP_REBOOT=1
    elif [[ -n "$ECM_SSH" ]] && trigger_ssh_gbl_reboot "$ECM_SSH"; then
      echo "=== [dev_cycle 2/3] Triggered 0-button 'kern.opd2515_reboot_gbl=1' over auto USB-C ECM en1 IPv6 SSH ($ECM_SSH) in parallel with pack + 4-gate audit ==="
      DID_OVERLAP_REBOOT=1
    elif [[ -n "$ADB_SER" ]]; then
      echo "=== [dev_cycle 2/3] Launching async 0-button GBL one-shot reboot on rooted Android ($ADB_SER) in parallel with pack + 4-gate audit ==="
      (
        trigger_adb_gbl_oneshot "$ADB_SER" || true
      ) &
      REBOOT_PID=$!
      DID_OVERLAP_REBOOT=1
    else
      echo "=== [dev_cycle 2/3] Pack + 4-gate audit (no live serial/SSH/en1/ADB detected for overlap) ==="
    fi
  else
    echo "=== [dev_cycle 2/3] Pack + 4-gate audit (Fastboot already online) ==="
  fi
else
  echo "=== [dev_cycle 2/3] Pack + 4-gate audit ==="
fi

PACK_AUDIT_RC=0
"${PACK_AUDIT_CMD[@]}" || PACK_AUDIT_RC=$?

if [[ -n "$REBOOT_PID" ]]; then
  wait "$REBOOT_PID" || true
fi

if [[ "$PACK_AUDIT_RC" -ne 0 ]]; then
  echo "ERROR: pack or 4-gate pre-flight audit FAILED (rc=$PACK_AUDIT_RC); refusing to boot unaudited image!" >&2
  exit "$PACK_AUDIT_RC"
fi

# If we overlapped reboot gbl with pack+audit, wait for GBL Fastboot enumeration to finish
# so boot_and_probe.sh does not hit a mid-reboot window where neither serial nor fastboot exists.
if [[ "$DID_OVERLAP_REBOOT" -eq 1 ]]; then
  echo "==> Waiting up to ${WAIT_FB}s for overlapped GBL Fastboot (product=canoe)..."
  DEADLINE=$(( $(date +%s) + WAIT_FB ))
  READY=0
  while [[ $(date +%s) -lt $DEADLINE ]]; do
    FB_DEVS="$(fastboot devices 2>/dev/null | awk 'NF' || true)"
    if [[ -n "$FB_DEVS" ]]; then
      if PROD="$(get_fastboot_product 2>/dev/null)" && [[ "$PROD" == "canoe" ]]; then
        READY=1
        break
      fi
    fi
    sleep 0.5
  done
  if [[ "$READY" -ne 1 ]]; then
    echo "ERROR: timed out after ${WAIT_FB}s waiting for overlapped GBL Fastboot (product=canoe)" >&2
    exit 3
  fi
fi

echo "=== [dev_cycle 3/3] Memory-only fastboot boot + probe + post-decode ==="
"${BOOT_CMD[@]}"
RC=$?
echo "=== [dev_cycle] Completed in $((SECONDS - T_CYCLE))s (rc=$RC) ==="
exit "$RC"
