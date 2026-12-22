#!/usr/bin/env bash
# Memory-only Fastboot guard + 0-button software reboot helper + event-driven USB-C serial probe runner for OPD2515.
#
# Enforces AGENTS.md Fastboot safety guardrails:
#   1. Checks `fastboot devices` non-empty (or:
#      - `--reboot-from-serial`: sends hardware-verified 0-button `reboot gbl` over USB-C serial
#        (writes PMK8550 sdam@7148=0x7a [reason=0x3d], cleared automatically by efisp sfb-oneshot=0x3d-74ed59f)
#        and polls with a bounded timeout until GBL Fastboot (`product=canoe`) enumerates;
#      - `--reboot-from-ssh <user@host>`: falls back to Wi-Fi/ECM SSH and sets kernel sysctl
#        `kern.opd2515_reboot_gbl=1` (writes PMK8550 sdam@7148=0x7a + PSCI reset even if USB serial dropped;
#        also honors `OPD2515_SSH_HOST` env var, and if neither is set when serial is missing, automatically
#        probes tablet USB-C ECM `en1` IPv6 link-local via `ui_harness.discover_en1_ssh_target(wait_sec=3.0)`);
#      - `--reboot-from-adb`: on rooted stock Android, dynamically locates PMK8550 sdam@7100 via
#        DT child `of_node/restart@48`, unbinds `qcom-reboot-reason` in RAM only (so shutdown does not
#        overwrite sdam@7148 with fallback "other"=0x3e), writes sdam@7148=(old&1)|0x7a with read-back
#        verify, and runs graceful `adb reboot` -> 0-button GBL Fastboot (NEVER `adb reboot bootloader`,
#        which enters ABL Fastboot; falls back to plain `adb reboot` if root is unavailable).
#   2. Verifies `fastboot getvar product` returns `canoe` within 4 seconds (no infinite wait).
#   3. Executes pure-memory `fastboot boot <img_path>` ONLY (NEVER flash/erase/format).
#   4. Immediately attaches `scripts/usb_console.py` to capture boot logs & execute event-driven probes.
#
# Usage:
#   bash scripts/boot_and_probe.sh [--reboot-from-serial] [--reboot-from-ssh <user@host>] [--reboot-from-adb] [--wait-fastboot SEC] \
#     [--probe <name|path>] [--post-decode <wifi|bt|power|fastchg|touch|video|general|auto|none>] [--summary-out <path>] [--no-strict-exit] \
#     <img_path> <log_path> [usb_console.py args...]
#
#   # Example (already in GBL Fastboot):
#   bash scripts/boot_and_probe.sh out/opd2515-stage6b.img out/bootNN-full.log \
#     --probe wifi_s1 --post-decode wifi
#
#   # Example (in macOS USB-C serial or rooted stock Android -> 0-button auto reboot to GBL Fastboot):
#   bash scripts/boot_and_probe.sh --reboot-from-serial --reboot-from-adb \
#     out/opd2515-stage6b.img out/bootNN-full.log --probe wifi_s1 --post-decode auto
set -euo pipefail

if [[ $# -eq 0 || "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
  sed -n '2,29p' "$0"
  exit 0
fi

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ORIG_ARGS=("$@")

REBOOT_SERIAL=0
REBOOT_SSH="${OPD2515_SSH_HOST:-}"
REBOOT_ADB=0
WAIT_FB=45
PROBE_NAME=""
POST_DECODE="none"
SUMMARY_OUT=""
STRICT_EXIT=1
POSITIONAL=()
USBCON_ARGS=()

while [[ $# -gt 0 ]]; do
  case "$1" in
    --reboot-from-serial)
      REBOOT_SERIAL=1
      shift
      ;;
    --reboot-from-ssh)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --reboot-from-ssh requires a <user@host> argument (e.g. macos@<pad-ip>)" >&2
        exit 1
      fi
      REBOOT_SSH="$2"
      shift 2
      ;;
    --reboot-from-adb)
      REBOOT_ADB=1
      shift
      ;;
    --wait-fastboot)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --wait-fastboot requires a numeric seconds argument" >&2
        exit 1
      fi
      WAIT_FB="$2"
      shift 2
      ;;
    --probe)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --probe requires a probe name (e.g. wifi_s1) or file path" >&2
        exit 1
      fi
      PROBE_NAME="$2"
      shift 2
      ;;
    --post-decode)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --post-decode requires one of: wifi|bt|power|fastchg|touch|video|general|auto|none" >&2
        exit 1
      fi
      POST_DECODE="$2"
      shift 2
      ;;
    --no-strict-exit)
      STRICT_EXIT=0
      shift
      ;;
    --summary-out)
      if [[ $# -lt 2 ]]; then
        echo "ERROR: --summary-out requires a file path" >&2
        exit 1
      fi
      SUMMARY_OUT="$2"
      shift 2
      ;;
    -h|--help)
      sed -n '2,29p' "$0"
      exit 0
      ;;
    *)
      if [[ ${#POSITIONAL[@]} -lt 2 && "$1" != --* ]]; then
        POSITIONAL+=("$1")
      else
        USBCON_ARGS+=("$1")
      fi
      shift
      ;;
  esac
done

case "$POST_DECODE" in
  wifi|bt|power|fastchg|touch|video|general|auto|none) ;;
  *)
    echo "ERROR: invalid --post-decode '$POST_DECODE' (expected wifi|bt|power|fastchg|touch|video|general|auto|none)" >&2
    exit 1
    ;;
esac

if [[ -n "$PROBE_NAME" ]]; then
  PROBE_PATH=""
  if [[ -f "$PROBE_NAME" ]]; then
    PROBE_PATH="$PROBE_NAME"
  elif [[ -f "$ROOT/scripts/probes/${PROBE_NAME}.steps" ]]; then
    PROBE_PATH="$ROOT/scripts/probes/${PROBE_NAME}.steps"
  elif [[ -f "$ROOT/scripts/probes/${PROBE_NAME}" ]]; then
    PROBE_PATH="$ROOT/scripts/probes/${PROBE_NAME}"
  else
    echo "ERROR: probe script not found for '$PROBE_NAME' (checked path and scripts/probes/${PROBE_NAME}.steps)" >&2
    exit 1
  fi
  USBCON_ARGS+=("--script" "$PROBE_PATH")
  if [[ "$STRICT_EXIT" -eq 1 ]]; then
    USBCON_ARGS+=("--strict-exit")
  fi
fi

if [[ ${#POSITIONAL[@]} -lt 2 ]]; then
  echo "ERROR: expected <img_path> <log_path>" >&2
  sed -n '18,29p' "$0" >&2
  exit 1
fi

IMG="${POSITIONAL[0]}"
LOG="${POSITIONAL[1]}"

if [[ ! -f "$IMG" ]]; then
  echo "ERROR: boot image not found: $IMG" >&2
  exit 1
fi

if ! [[ "$WAIT_FB" =~ ^[0-9]+$ ]] || [[ "$WAIT_FB" -lt 4 ]]; then
  echo "ERROR: --wait-fastboot must be an integer >= 4 (got '$WAIT_FB')" >&2
  exit 1
fi

# Acquire cross-worktree L3 (exclusive-boot) device lease (re-entrant if caller already holds exclusive-boot).
if [[ -z "${OPD_LEASE_BOOT_WRAPPED:-}" && "${OPD_LEASE_BYPASS:-0}" != "1" && -f "$ROOT/scripts/device_lease.py" ]]; then
  export OPD_LEASE_BOOT_WRAPPED=1
  exec python3 "$ROOT/scripts/device_lease.py" run \
    --mode exclusive-boot \
    --owner "${OPD_LEASE_OWNER:-boot_and_probe}" \
    --wait "${OPD_LEASE_WAIT_SEC:-300}" \
    -- bash "$0" "${ORIG_ARGS[@]}"
fi

# Informative cross-branch switch notice (reads shared tablet_state.json ledger before rebooting).
if [[ -f "$ROOT/scripts/device_lease.py" ]]; then
  python3 - "$ROOT" <<'PY' || true
import subprocess, sys, time
from pathlib import Path
root = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(root / "scripts"))
import device_lease as dl
st = dl.read_tablet_state()
prev_br = str(st.get("git_branch") or "").strip()
cur_br = ""
try:
    cur_br = subprocess.check_output(
        ["git", "-C", str(root), "rev-parse", "--abbrev-ref", "HEAD"],
        stderr=subprocess.DEVNULL, text=True, timeout=2.0,
    ).strip()
except Exception:
    pass
if prev_br and cur_br and prev_br != cur_br:
    age_s = max(0.0, time.time() - float(st.get("updated_at") or 0.0))
    overlays = st.get("userland_overlays") or {}
    ov_note = f", overlays={list(overlays.keys())}" if overlays else ""
    print(
        f"==> [lease] switching tablet from branch={prev_br} "
        f"(updated {age_s:.0f}s ago{ov_note}) -> {cur_br}",
        flush=True,
    )
PY
fi

if [[ ! -f "$ROOT/work/toolchain/env.sh" && -f "$ROOT/scripts/setup_worktree.sh" ]]; then
  bash "$ROOT/scripts/setup_worktree.sh" --quiet || true
fi

# shellcheck disable=SC1091
source "$ROOT/work/toolchain/env.sh"

get_fastboot_product() {
  python3 -c '
import subprocess, sys
try:
    r = subprocess.run(["fastboot", "getvar", "product"], capture_output=True, text=True, timeout=4.0)
    out = (r.stdout + "\n" + r.stderr)
    for line in out.splitlines():
        if "product:" in line:
            print(line.split("product:", 1)[1].strip())
            sys.exit(0)
    sys.exit(1)
except subprocess.TimeoutExpired:
    print("TIMEOUT: fastboot getvar product exceeded 4s", file=sys.stderr)
    sys.exit(3)
'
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
  echo "ERR: expected 1 writable sdam@7100 restart@48 nvmem, found $matches ($f)" >&2
  exit 1
fi

sz=$(dd if="$f" bs=1 skip=68 count=1 2>/dev/null | od -An -tu1 | tr -d " \n\t\r")
if [ "$sz" != "4" ]; then
  echo "ERR: unexpected sdam@7144 size=$sz (expected 4)" >&2
  exit 2
fi

drv=/sys/bus/platform/drivers/qcom-reboot-reason
if [ -d "$drv" ]; then
  [ -w "$drv/unbind" ] || { echo "ERR: $drv/unbind not writable" >&2; exit 4; }
  for dev in "$drv"/*; do
    [ -L "$dev" ] || continue
    bn=$(basename "$dev")
    [ "$bn" = "module" ] && continue
    echo "$bn" > "$drv/unbind"
    echo "    unbound $bn from qcom-reboot-reason (RAM-only)"
  done
fi

old=$(dd if="$f" bs=1 skip=72 count=1 2>/dev/null | od -An -tu1 | tr -d " \n\t\r")
new=$(( (old & 1) | 122 ))
oct=$(printf "%03o" "$new")
printf "\\$oct" | dd of="$f" bs=1 seek=72 count=1 conv=notrunc 2>/dev/null
rb=$(dd if="$f" bs=1 skip=72 count=1 2>/dev/null | od -An -tu1 | tr -d " \n\t\r")
if [ "$rb" != "$new" ]; then
  echo "ERR: sdam@7148 verify mismatch wr=$new rb=$rb" >&2
  exit 3
fi
echo "    sdam@7148 ($f): $old -> $rb (reason=0x3d GBL one-shot)"
'
  if adb -s "$ser" shell "su -c $(printf '%q' "$remote_script")"; then
    adb -s "$ser" reboot
    return 0
  fi
  return 1
}

DEVS="$(fastboot devices | awk 'NF')"

if [[ -z "$DEVS" && ( "$REBOOT_SERIAL" -eq 1 || -n "$REBOOT_SSH" || "$REBOOT_ADB" -eq 1 ) ]]; then
  SER_PORT=""
  ECM_SSH=""
  ADB_SER=""
  if [[ "$REBOOT_SERIAL" -eq 1 ]]; then
    SER_PORT="$(find_serial_port)"
  fi
  if [[ -z "$SER_PORT" && -z "$REBOOT_SSH" ]]; then
    ECM_SSH="$(find_ecm_ssh_target)"
  fi
  if [[ -z "$SER_PORT" && "$REBOOT_ADB" -eq 1 ]]; then
    ADB_SER="$(find_adb_online)"
  fi

  if [[ -n "$SER_PORT" ]]; then
    echo "==> Sending 0-button 'reboot gbl' over USB-C serial ($SER_PORT)..."
    python3 -u "$ROOT/scripts/usb_console.py" --port "$SER_PORT" --wait 2 --seconds 2.0 --send "reboot gbl" >/dev/null || true
  elif [[ -n "$REBOOT_SSH" ]] && trigger_ssh_gbl_reboot "$REBOOT_SSH"; then
    echo "==> Triggered 0-button 'kern.opd2515_reboot_gbl=1' over SSH ($REBOOT_SSH)..."
  elif [[ -n "$ECM_SSH" ]] && trigger_ssh_gbl_reboot "$ECM_SSH"; then
    echo "==> Triggered 0-button 'kern.opd2515_reboot_gbl=1' over auto-discovered USB-C ECM en1 IPv6 SSH ($ECM_SSH)..."
  elif [[ -n "$ADB_SER" ]]; then
    echo "==> Setting 0-button one-shot GBL reboot on rooted Android ($ADB_SER)..."
    if trigger_adb_gbl_oneshot "$ADB_SER"; then
      echo "==> Graceful 'adb reboot' sent -> expecting 0-button GBL Fastboot..."
    else
      echo "==> Root SDAM one-shot unavailable on $ADB_SER; falling back to plain 'adb reboot' (hold VolUp -> Enter Fastboot)..."
      adb -s "$ADB_SER" reboot
    fi
  else
    echo "ERROR: no fastboot device, no USB-C serial (/dev/cu.usbmodemOPD25151), no reachable SSH (explicit=${REBOOT_SSH:-none}, en1=${ECM_SSH:-none}), and no online ADB device found" >&2
    exit 2
  fi

  echo "==> Waiting up to ${WAIT_FB}s for GBL Fastboot (product=canoe)..."
  DEADLINE=$(( $(date +%s) + WAIT_FB ))
  PRODUCT=""
  while [[ $(date +%s) -lt $DEADLINE ]]; do
    DEVS="$(fastboot devices | awk 'NF')"
    if [[ -n "$DEVS" ]]; then
      if PRODUCT="$(get_fastboot_product 2>/dev/null)" && [[ "$PRODUCT" == "canoe" ]]; then
        break
      fi
      PRODUCT=""
    fi
    sleep 0.6
  done

  if [[ -z "$DEVS" ]]; then
    echo "ERROR: timed out after ${WAIT_FB}s waiting for GBL Fastboot device" >&2
    exit 3
  fi
fi

if [[ -z "$DEVS" ]]; then
  echo "ERROR: no fastboot device detected (pass --reboot-from-serial / --reboot-from-adb, or hold Power + VolUp)" >&2
  exit 2
fi
echo "==> fastboot devices: $DEVS"

# 4-second bounded getvar product verification (Python subprocess timeout avoids missing GNU timeout on macOS)
PRODUCT="$(get_fastboot_product)" || {
  echo "ERROR: fastboot getvar product failed or timed out (4s bound)" >&2
  exit 3
}

if [[ "$PRODUCT" != "canoe" ]]; then
  echo "ERROR: unexpected fastboot product='$PRODUCT' (expected 'canoe')" >&2
  exit 3
fi
echo "==> Verified product: $PRODUCT (memory-only fastboot boot)"

fastboot boot "$IMG"
if [[ -f "$ROOT/scripts/device_lease.py" ]]; then
  python3 "$ROOT/scripts/device_lease.py" state set \
    --os macos \
    --img "$IMG" \
    --repo-root "$ROOT" \
    --owner "${OPD_LEASE_OWNER:-boot_and_probe}" >/dev/null 2>&1 || true
fi
echo "==> Boot sent; attaching USB-C serial console -> $LOG"

if [[ "$POST_DECODE" == "none" ]]; then
  if [[ -n "$SUMMARY_OUT" ]]; then
    USBCON_ARGS+=("--summary-out" "$SUMMARY_OUT")
  fi
  USBCON_RC=0
  if [[ ${#USBCON_ARGS[@]} -gt 0 ]]; then
    python3 -u "$ROOT/scripts/usb_console.py" --wait 45 --log "$LOG" "${USBCON_ARGS[@]}" || USBCON_RC=$?
  else
    python3 -u "$ROOT/scripts/usb_console.py" --wait 45 --log "$LOG" || USBCON_RC=$?
  fi
  # Verify booted `[opd-id]` in serial log against `${IMG}.meta.json` if both exist.
  if [[ -f "$LOG" && -f "${IMG}.meta.json" ]]; then
    ID_RC=0
    python3 - "$LOG" "${IMG}.meta.json" <<'PYIDCHK' || ID_RC=$?
import json, re, sys
from pathlib import Path

log_text = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
meta = json.loads(Path(sys.argv[2]).read_text(encoding="utf-8"))
exp_bid = str(meta.get("build_id") or "").strip()
matches = re.findall(r"\[opd-id\]\s+([^\r\n]+)", log_text)
if not matches or not exp_bid or exp_bid == "unknown":
    sys.exit(0)
last = matches[-1]
kv = dict(re.findall(r"\b([A-Za-z0-9_]+)=([^\s]+)", last))
live_bid = kv.get("build_id", "")
live_boot = kv.get("boot", "")
if live_bid != exp_bid or (live_boot and live_boot != "ramdisk"):
    print(f"ERROR: BOOTED IMAGE MISMATCH: expected build_id={exp_bid} boot=ramdisk, live=[{last}]", file=sys.stderr)
    sys.exit(4)
print(f"==> Verified booted kernel identity: build_id={live_bid} boot={live_boot or 'ramdisk'} (MATCH)")
PYIDCHK
    if [[ "$ID_RC" -ne 0 && "$USBCON_RC" -eq 0 ]]; then
      USBCON_RC="$ID_RC"
    fi
  fi
  exit "$USBCON_RC"
fi

# Run usb_console.py without exec so post-decode always runs afterwards
USBCON_RC=0
if [[ ${#USBCON_ARGS[@]} -gt 0 ]]; then
  python3 -u "$ROOT/scripts/usb_console.py" --wait 45 --log "$LOG" "${USBCON_ARGS[@]}" || USBCON_RC=$?
else
  python3 -u "$ROOT/scripts/usb_console.py" --wait 45 --log "$LOG" || USBCON_RC=$?
fi

LOG_STEM="${LOG%.*}"
if [[ "$LOG_STEM" == "$LOG" ]]; then
  LOG_STEM="$LOG"
fi
SUMMARY_PATH="${SUMMARY_OUT:-${LOG_STEM}-summary.md}"
DECODED_PATH="${LOG_STEM}-decoded.txt"

EFFECTIVE_MODE="$POST_DECODE"
if [[ "$EFFECTIVE_MODE" == "auto" ]]; then
  _PROBE_BASE="$(basename "${PROBE_NAME%.steps}")"
  case "$_PROBE_BASE" in
    wifi*|*airdrop*) EFFECTIVE_MODE="wifi" ;;
    bt*) EFFECTIVE_MODE="bt" ;;
    *fastchg*|*chg*) EFFECTIVE_MODE="fastchg" ;;
    *power*|*stage7*|*hwmon*|*perf*|*coldboot*|*low_fps*|*ufs*) EFFECTIVE_MODE="power" ;;
    *touch*|*kbd*|*pen*|*autorotate*) EFFECTIVE_MODE="touch" ;;
    *video*) EFFECTIVE_MODE="video" ;;
    *)
      if [[ -f "$LOG" ]]; then
        # Only route to Wi-Fi FW decoder when actual FW diag / crash payloads are present,
        # NOT on ordinary boot-time `[wifi]` init lines emitted on every boot.
        if grep -qE 'fw\[[0-9]+\]|SMEM item 611|WPSS crash|wmi diag' "$LOG" 2>/dev/null; then
          EFFECTIVE_MODE="wifi"
        elif grep -qiE '\[fastchg\]|cp_temp|cgcl|vooc|svooc|ufcs|chg_state' "$LOG" 2>/dev/null; then
          EFFECTIVE_MODE="fastchg"
        elif grep -qE '\[bt\]|\[s6\] bt|HCI|BTHCI' "$LOG" 2>/dev/null; then
          EFFECTIVE_MODE="bt"
        elif grep -qE '\[touch\]|\[gesture\]|\[kbd\]|\[hid\]' "$LOG" 2>/dev/null; then
          EFFECTIVE_MODE="touch"
        elif grep -qiE '\[video\]|\[iris\]|vpu' "$LOG" 2>/dev/null; then
          EFFECTIVE_MODE="video"
        elif grep -qE '\[bat\]|\[gpu\]|\[pm\]|\[thermal\]|\[freq\]|\[sys\] snap:' "$LOG" 2>/dev/null; then
          EFFECTIVE_MODE="power"
        else
          EFFECTIVE_MODE="general"
        fi
      else
        EFFECTIVE_MODE="general"
      fi
      ;;
  esac
  unset _PROBE_BASE
fi

if [[ -f "$LOG" ]]; then
  echo "==> Post-decoding log (mode=$EFFECTIVE_MODE) -> $SUMMARY_PATH"
  if [[ "$EFFECTIVE_MODE" == "wifi" ]]; then
    python3 "$ROOT/scripts/fw_cache.py" decode "$LOG" --out "$DECODED_PATH" --summary-out "$SUMMARY_PATH" || true
  else
    python3 - "$LOG" "$SUMMARY_PATH" "$EFFECTIVE_MODE" "$USBCON_RC" "${IMG}.meta.json" <<'PYEOF'
import json, re, sys
from pathlib import Path

log_p = Path(sys.argv[1])
sum_p = Path(sys.argv[2])
mode = sys.argv[3]
usbcon_rc = int(sys.argv[4])
meta_p = Path(sys.argv[5]) if len(sys.argv) > 5 else None
lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()

exp_bid = None
if meta_p and meta_p.is_file():
    try:
        exp_bid = json.loads(meta_p.read_text(encoding="utf-8")).get("build_id")
    except Exception:
        exp_bid = None

opd_ids = [m.group(1).strip() for ln in lines if (m := re.search(r"\[opd-id\]\s+(.+)$", ln))]
live_id_line = opd_ids[-1] if opd_ids else None
live_kv = dict(re.findall(r"\b([A-Za-z0-9_]+)=([^\s]+)", live_id_line)) if live_id_line else {}
id_status = "UNCHECKED"
if exp_bid and exp_bid != "unknown" and live_kv:
    if live_kv.get("build_id") == exp_bid and live_kv.get("boot", "ramdisk") == "ramdisk":
        id_status = "MATCH"
    else:
        id_status = f"MISMATCH (expected={exp_bid}/ramdisk, live={live_kv.get('build_id','?')}/{live_kv.get('boot','?')})"

mode_pats = {
    "bt": r"\[bt\]|\[s6\].*bt|HCI|BTHCI|UART|wpss crash",
    "fastchg": r"\[fastchg\]|\[bat\]|\[penchg\]|vbat|ibat|vbus|ibus|cp_temp|cgcl|taper|vooc|ufcs|chg_susp|chg_state|temp=",
    "touch": r"\[touch\]|\[hid\]|\[kbd\]|\[gesture\]|\[pen\]|\[orient\]|dt_us|mode=|palm|fps",
    "video": r"\[video\]|\[iris\]|vpu|hfi|smmu|codec|decode|encode",
    "power": r"\[bat\]|\[gpu\]|\[pm\]|\[thermal\]|\[freq\]|\[dpu\]|\[sys\] snap:|\[bench\]|\[ufs\]|mV|mA|mW|MHz|temp=|smmu_err=",
    "general": r"\[sys\] snap:|\[bench\]|\[s6\]|\[bat\]|\[gpu\]|\[dpu\]|\[touch\]|\[video\]|\[fastchg\]|\[wifi\]|\[bt\]",
}
crash_re = re.compile(r"PANIC|panic\(cpu|watchdog|crash reason|EMERGENCY OVERTEMP|CORE SMMU FAULT|smmu_err=[1-9]", re.IGNORECASE)
pat = re.compile(mode_pats.get(mode, mode_pats["general"]) + r"|" + crash_re.pattern, re.IGNORECASE)
probe_re = re.compile(r"\[probe\]|PROBE (PASS|FAIL)|ASSERT (PASS|FAIL)|fail-regex", re.IGNORECASE)

hits = [ln.strip() for ln in lines if pat.search(ln)]
panics = [ln.strip() for ln in lines if crash_re.search(ln)]
probes = [ln.strip() for ln in lines if probe_re.search(ln)]

out = [
    f"# Post-Decode Summary ({mode}): `{log_p.name}`",
    "",
    "## Key Metrics",
    f"- Probe exit code: `{usbcon_rc}` | Raw lines: {len(lines)} | Matched lines: {len(hits)} | Crash/Panic/SMMU lines: {len(panics)}",
    f"- Booted identity: `{id_status}` | expected=`{exp_bid or 'n/a'}` | live=`{live_id_line or 'not seen in log'}`",
    "",
]
if probes:
    out.append("## Probe Status")
    for p in probes[:15]:
        out.append(f"- `{p[:160]}`")
    out.append("")
if panics:
    out.append("## Crash / Panic / SMMU Faults")
    for p in panics[:15]:
        out.append(f"- `{p[:160]}`")
    out.append("")

out.append("## Highlights")
for h in hits[:55]:
    if len(h) > 160:
        h = h[:157] + "..."
    out.append(f"- `{h}`")
if len(hits) > 55:
    out.append(f"- ... ({len(hits) - 55} more lines in `{log_p.name}`)")

sum_p.parent.mkdir(parents=True, exist_ok=True)
sum_p.write_text("\n".join(out) + "\n", encoding="utf-8")
PYEOF
  fi
  if [[ -f "${IMG}.meta.json" ]]; then
    ID_RC=0
    python3 - "$LOG" "${IMG}.meta.json" <<'PYIDCHK2' || ID_RC=$?
import json, re, sys
from pathlib import Path

log_text = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace")
meta = json.loads(Path(sys.argv[2]).read_text(encoding="utf-8"))
exp_bid = str(meta.get("build_id") or "").strip()
matches = re.findall(r"\[opd-id\]\s+([^\r\n]+)", log_text)
if not matches or not exp_bid or exp_bid == "unknown":
    sys.exit(0)
last = matches[-1]
kv = dict(re.findall(r"\b([A-Za-z0-9_]+)=([^\s]+)", last))
live_bid = kv.get("build_id", "")
live_boot = kv.get("boot", "")
if live_bid != exp_bid or (live_boot and live_boot != "ramdisk"):
    print(f"ERROR: BOOTED IMAGE MISMATCH: expected build_id={exp_bid} boot=ramdisk, live=[{last}]", file=sys.stderr)
    sys.exit(4)
print(f"==> Verified booted kernel identity: build_id={live_bid} boot={live_boot or 'ramdisk'} (MATCH)")
PYIDCHK2
    if [[ "$ID_RC" -ne 0 && "$USBCON_RC" -eq 0 ]]; then
      USBCON_RC="$ID_RC"
    fi
  fi
  echo "==> Summary ready (read first): $SUMMARY_PATH"
fi

exit "$USBCON_RC"
