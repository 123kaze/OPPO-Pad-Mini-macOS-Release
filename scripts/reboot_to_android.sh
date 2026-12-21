#!/usr/bin/env bash
# 0-button automated transition into stock Android (from macOS USB-C serial, macOS Wi-Fi/ECM SSH, GBL/ABL Fastboot, or already-running Android).
#
# Why this is 0-button (even when macOS 27.3 is saved as BDS default):
#   - On v0.3.2+ kernels (patch 0036) + efisp (sfb-oneshot=0x3d,0x3e-74ed59f), serial `reboot android`
#     or SSH `sysctl -w kern.opd2515_reboot_gbl=2` writes PMK8550 sdam@7148 = (old & 1) | 0x7c (reason=0x3e)
#     and triggers PSCI SYSTEM_RESET. BDS clears the one-shot flag and launches Normal Boot (ABL_normal.efi)
#     with Temporary=TRUE (preserving the saved BDS default entry!).
#   - On legacy kernels / legacy efisp (default=Normal Boot), it falls back cleanly to plain `reboot` / `fastboot reboot`.
#
# Usage:
#   bash scripts/reboot_to_android.sh [--wait SEC] [--no-wait-boot] [--no-check-root] [--ssh <user@host>] [-- <cmd...>]
#
# Examples:
#   # Switch from macOS (serial or SSH) or Fastboot into stock Android and wait until ADB + boot_completed + root are ready:
#   bash scripts/reboot_to_android.sh
#
#   # Switch into stock Android and immediately run a read-only runtime snapshot capture:
#   bash scripts/reboot_to_android.sh -- bash scripts/capture_android_runtime.sh wifi-snap --subsys=wifi
set -euo pipefail

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  sed -n '2,17p' "$0"
  exit 0
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ORIG_ARGS=("$@")
WAIT_SEC=90
WAIT_BOOT=1
CHECK_ROOT=1
SSH_HOST="${OPD2515_SSH_HOST:-}"
POST_CMD=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --wait)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --wait requires seconds" >&2
        exit 1
      fi
      WAIT_SEC="$2"
      shift 2
      ;;
    --ssh)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --ssh requires <user@host>" >&2
        exit 1
      fi
      SSH_HOST="$2"
      shift 2
      ;;
    --no-wait-boot)
      WAIT_BOOT=0
      shift
      ;;
    --no-check-root)
      CHECK_ROOT=0
      shift
      ;;
    -h|--help)
      sed -n '2,17p' "$0"
      exit 0
      ;;
    --)
      shift
      POST_CMD=("$@")
      break
      ;;
    *)
      echo "ERROR: unknown argument: $1" >&2
      sed -n '9,17p' "$0" >&2
      exit 1
      ;;
  esac
done

if ! [[ "$WAIT_SEC" =~ ^[0-9]+$ ]] || [[ "$WAIT_SEC" -lt 10 ]]; then
  echo "ERROR: --wait must be an integer >= 10 (got '$WAIT_SEC')" >&2
  exit 1
fi

# Acquire cross-worktree L3 (exclusive-boot) device lease before rebooting tablet into stock Android.
if [[ -z "${OPD_LEASE_ANDROID_WRAPPED:-}" && "${OPD_LEASE_BYPASS:-0}" != "1" && -f "$ROOT/scripts/device_lease.py" ]]; then
  export OPD_LEASE_ANDROID_WRAPPED=1
  if [[ ${#ORIG_ARGS[@]} -gt 0 ]]; then
    exec python3 "$ROOT/scripts/device_lease.py" run \
      --mode exclusive-boot \
      --owner "${OPD_LEASE_OWNER:-reboot_to_android}" \
      --wait "${OPD_LEASE_WAIT_SEC:-300}" \
      -- bash "$0" "${ORIG_ARGS[@]}"
  else
    exec python3 "$ROOT/scripts/device_lease.py" run \
      --mode exclusive-boot \
      --owner "${OPD_LEASE_OWNER:-reboot_to_android}" \
      --wait "${OPD_LEASE_WAIT_SEC:-300}" \
      -- bash "$0"
  fi
fi

# shellcheck disable=SC1091
source "$ROOT/work/toolchain/env.sh"

if ! command -v adb >/dev/null 2>&1; then
  echo "ERROR: adb not found in PATH" >&2
  exit 1
fi

find_adb_online() {
  adb devices 2>/dev/null | awk 'NR>1 && $2=="device" {print $1; exit}'
}

find_adb_any_state() {
  adb devices 2>/dev/null | awk 'NR>1 && NF>=2 {print $1 ":" $2; exit}'
}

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

run_bounded() {
  local sec="$1"
  shift
  python3 -c '
import subprocess, sys
sec = float(sys.argv[1])
cmd = sys.argv[2:]
try:
    r = subprocess.run(cmd, timeout=sec)
    sys.exit(r.returncode)
except subprocess.TimeoutExpired:
    print(f"TIMEOUT ({sec}s): " + " ".join(cmd), file=sys.stderr)
    sys.exit(124)
' "$sec" "$@"
}

START_TS=$(date +%s)
ADB_SER="$(find_adb_online || true)"

if [[ -n "$ADB_SER" ]]; then
  echo "==> Stock Android ADB already online: $ADB_SER"
else
  FB_DEVS="$(fastboot devices 2>/dev/null | awk 'NF' || true)"
  SER_PORT="$(find_serial_port || true)"

  if [[ -n "$FB_DEVS" ]]; then
    echo "==> Fastboot device detected ($FB_DEVS); triggering 0-button 'fastboot reboot' -> stock Android..."
    run_bounded 10 fastboot reboot
  elif [[ -n "$SER_PORT" ]]; then
    echo "==> macOS USB-C serial detected ($SER_PORT); triggering 0-button 0x3e 'reboot android' -> stock Android..."
    python3 -u "$ROOT/scripts/usb_console.py" --port "$SER_PORT" --wait 2 --seconds 2.0 --send "reboot android" >/dev/null || true
    # Legacy pre-v0.3.2 kernel fallback: if serial port is still present after 2s, send plain 'reboot'
    if [[ -e "$SER_PORT" ]]; then
      sleep 1
      if [[ -e "$SER_PORT" ]]; then
        echo "    serial still present (legacy kernel?); falling back to plain 'reboot'..."
        python3 -u "$ROOT/scripts/usb_console.py" --port "$SER_PORT" --wait 2 --seconds 2.0 --send "reboot" >/dev/null || true
      fi
    fi
  else
    # Auto-discover USB-C ECM en1 IPv6 SSH or use explicit --ssh / OPD2515_SSH_HOST for 0x3e reboot
    SSH_SPEC="$SSH_HOST"
    SSH_IS_V6=0
    if [[ -z "$SSH_SPEC" && -f "$ROOT/scripts/ui_harness.py" ]]; then
      EN1_HOST="$(python3 -c 'import sys; sys.path.insert(0, sys.argv[1]); from ui_harness import discover_en1_ssh_target; _, t = discover_en1_ssh_target(3.0); print(t or "")' "$ROOT/scripts" 2>/dev/null || true)"
      if [[ -n "$EN1_HOST" ]]; then
        SSH_SPEC="macos@${EN1_HOST}"
        SSH_IS_V6=1
      fi
    elif [[ "$SSH_SPEC" == *:* ]]; then
      SSH_IS_V6=1
    fi
    if [[ -n "$SSH_SPEC" ]]; then
      echo "==> macOS SSH detected ($SSH_SPEC); triggering 0-button 0x3e 'sysctl -w kern.opd2515_reboot_gbl=2' -> stock Android..."
      if [[ "$SSH_IS_V6" -eq 1 ]]; then
        run_bounded 8 ssh -6 -o BatchMode=yes -o StrictHostKeyChecking=no -o ConnectTimeout=5 "$SSH_SPEC" "sysctl -w kern.opd2515_reboot_gbl=2" >/dev/null || true
      else
        run_bounded 8 ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o ConnectTimeout=5 "$SSH_SPEC" "sysctl -w kern.opd2515_reboot_gbl=2" >/dev/null || true
      fi
    else
      echo "ERROR: no ADB device, no Fastboot device, no USB-C serial (/dev/cu.usbmodemOPD25151), and no reachable macOS SSH found" >&2
      exit 2
    fi
  fi

  echo "==> Waiting up to ${WAIT_SEC}s for stock Android ADB to come online..."
  DEADLINE=$(( START_TS + WAIT_SEC ))
  LAST_STATE=""
  while [[ $(date +%s) -lt $DEADLINE ]]; do
    ADB_SER="$(find_adb_online || true)"
    if [[ -n "$ADB_SER" ]]; then
      break
    fi
    CUR_STATE="$(find_adb_any_state || true)"
    if [[ -n "$CUR_STATE" && "$CUR_STATE" != "$LAST_STATE" ]]; then
      echo "    adb state: $CUR_STATE"
      LAST_STATE="$CUR_STATE"
    fi
    sleep 1
  done

  if [[ -z "$ADB_SER" ]]; then
    echo "ERROR: timed out after ${WAIT_SEC}s waiting for Android ADB device (last state: ${LAST_STATE:-none})" >&2
    exit 3
  fi
  echo "==> ADB online: $ADB_SER ($(( $(date +%s) - START_TS ))s)"
fi

if [[ "$WAIT_BOOT" -eq 1 ]]; then
  DEADLINE=$(( START_TS + WAIT_SEC ))
  echo "==> Waiting for sys.boot_completed=1..."
  BOOTED=0
  while [[ $(date +%s) -lt $DEADLINE ]]; do
    VAL="$(run_bounded 5 adb -s "$ADB_SER" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r\n' || true)"
    if [[ "$VAL" == "1" ]]; then
      BOOTED=1
      break
    fi
    sleep 1
  done
  if [[ "$BOOTED" -ne 1 ]]; then
    echo "ERROR: timed out waiting for sys.boot_completed=1 on $ADB_SER" >&2
    exit 4
  fi
fi

if [[ "$CHECK_ROOT" -eq 1 ]]; then
  ID_OUT="$(run_bounded 6 adb -s "$ADB_SER" shell 'su -c id' 2>/dev/null | tr -d '\r' || true)"
  if ! grep -q "uid=0" <<<"$ID_OUT"; then
    echo "WARNING: ADB online ($ADB_SER) but root 'su -c id' unavailable (got: ${ID_OUT:-empty})" >&2
    exit 5
  fi
fi

ELAPSED=$(( $(date +%s) - START_TS ))
KVER="$(run_bounded 5 adb -s "$ADB_SER" shell uname -r 2>/dev/null | tr -d '\r\n' || true)"
DISP="$(run_bounded 5 adb -s "$ADB_SER" shell getprop ro.build.display.id 2>/dev/null | tr -d '\r\n' || true)"
if [[ -f "$ROOT/scripts/device_lease.py" ]]; then
  python3 "$ROOT/scripts/device_lease.py" state set \
    --os android \
    --repo-root "$ROOT" \
    --owner "${OPD_LEASE_OWNER:-reboot_to_android}" >/dev/null 2>&1 || true
fi
echo "==> Stock Android ready in ${ELAPSED}s (serial=$ADB_SER, root=${CHECK_ROOT}, kernel=${KVER}, build=${DISP})"

if [[ ${#POST_CMD[@]} -gt 0 ]]; then
  echo "==> Executing post-command: ${POST_CMD[*]}"
  exec "${POST_CMD[@]}"
fi
