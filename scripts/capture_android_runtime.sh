#!/usr/bin/env bash
# Strictly READ-ONLY stock Android runtime snapshot collector for OPPO Pad Mini (OPD2515).
# Purpose:
#   Capture a complete, non-empty-verified runtime ground-truth bundle from stock Android
#   before bringing up a new subsystem OR when hitting the 2-Boot Stall Stop-Loss (AGENTS.md Rule 5).
#
# Output goes to gitignored: capture/runtime-diff/<tag>/
# NEVER writes to any UFS partition or modifies persistent device state.
#
# Usage:
#   bash scripts/capture_android_runtime.sh <tag> [--subsys=wifi|bt|power|all]
# Example:
#   bash scripts/capture_android_runtime.sh wifi-active-scan --subsys=wifi
#   bash scripts/capture_android_runtime.sh stage7-idle --subsys=power
set -euo pipefail

if [ $# -lt 1 ]; then
  echo "Usage: $0 <tag> [--subsys=wifi|bt|power|all]" >&2
  exit 1
fi

TAG="$1"
shift
SUBSYS="all"
for arg in "$@"; do
  case "$arg" in
    --subsys=*) SUBSYS="${arg#--subsys=}" ;;
    *) echo "Unknown arg: $arg" >&2; exit 1 ;;
  esac
done

case "$SUBSYS" in
  wifi|bt|power|all) ;;
  *) echo "Invalid --subsys=$SUBSYS (expected: wifi|bt|power|all)" >&2; exit 1 ;;
esac

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$REPO_ROOT/capture/runtime-diff/$TAG"
mkdir -p "$OUT"

su_sh() {
  adb shell "su -c $(printf '%q' "$1")"
}

echo "================================================================"
echo " OPD2515 Stock Android Runtime Diff Collector (Read-Only ADB)"
echo " Tag   : $TAG (subsys=$SUBSYS)"
echo " Output: $OUT (gitignored)"
echo "================================================================"

echo "[1/5] Checking ADB & root (su)..."
adb get-state >/dev/null
su_sh "id" | grep -q "uid=0"
echo "  ADB + root OK."

DBG="$(su_sh 'if [ -d /sys/kernel/debug/regulator ] || [ -d /sys/kernel/debug/clk ]; then echo /sys/kernel/debug; elif [ -d /d/regulator ] || [ -d /d/clk ]; then echo /d; else mount -t debugfs none /sys/kernel/debug 2>/dev/null || true; echo /sys/kernel/debug; fi' | tr -d '\r')"
echo "  debugfs: $DBG"

echo "[2/5] Capturing core hardware runtime state (regulator / clk / gpio / dmesg)..."
su_sh "cat '$DBG/regulator/regulator_summary' 2>/dev/null || true" > "$OUT/regulator_summary.txt"
su_sh "cat '$DBG/clk/clk_summary' 2>/dev/null || true" > "$OUT/clk_summary.txt"
su_sh "
for f in '$DBG/gpio' /sys/kernel/debug/pinctrl/*/pinmux-pins /sys/kernel/debug/pinctrl/*/pinconf-pins; do
  if [ -r \"\$f\" ]; then
    echo \"===== \$f =====\"
    cat \"\$f\" 2>/dev/null || true
  fi
done
" > "$OUT/gpio_pinctrl.txt"
su_sh "dmesg 2>/dev/null || true" > "$OUT/dmesg.txt"
su_sh "getprop | grep -iE 'oplus|ro\.product|ro\.board|wifi|wlan|wcn|bt|bluetooth|vendor\.qti|power|thermal' | sort" > "$OUT/props.txt"

if [ "$SUBSYS" = "wifi" ] || [ "$SUBSYS" = "all" ]; then
  echo "[3/5] Capturing Wi-Fi runtime state (configs, WCNSS_qcom_cfg.ini, iface, ipc_logging)..."
  mkdir -p "$OUT/wifi"
  su_sh '
    echo "=== Wi-Fi ini / bdf / regdb candidates ==="
    find /vendor/firmware_mnt /vendor/etc /odm/etc /data/vendor/wifi -maxdepth 5 \
      \( -iname "*WCNSS_qcom_cfg*" -o -iname "*bdwlan*" -o -iname "*regdb*" -o -iname "*wcn7750*" \) 2>/dev/null | sort
    echo "=== ip / iw state ==="
    ip link show wlan0 2>/dev/null || true
    iw dev wlan0 info 2>/dev/null || true
    iw reg get 2>/dev/null || true
    iw dev wlan0 scan dump 2>/dev/null | head -n 120 || true
  ' > "$OUT/wifi/wifi_state.txt"

  # Locate first non-empty WCNSS_qcom_cfg.ini across real vendor/odm/data paths
  INI_PATH="$(su_sh 'for p in /vendor/etc/wifi/wcn7750/WCNSS_qcom_cfg.ini /odm/etc/wifi/wcn7750/WCNSS_qcom_cfg.ini /vendor/etc/wifi/WCNSS_qcom_cfg.ini /odm/etc/wifi/WCNSS_qcom_cfg.ini /vendor/firmware_mnt/image/WCNSS_qcom_cfg.ini /vendor/firmware/wlan/qca_cld/WCNSS_qcom_cfg.ini /vendor/firmware/wlan/qca_cld/wcn7750/WCNSS_qcom_cfg.ini; do [ -s "$p" ] && echo "$p" && break; done' | tr -d '\r')"
  if [ -n "$INI_PATH" ]; then
    echo "  found WCNSS_qcom_cfg.ini at $INI_PATH"
    su_sh "cat '$INI_PATH'" > "$OUT/wifi/WCNSS_qcom_cfg.ini"
  else
    : > "$OUT/wifi/WCNSS_qcom_cfg.ini"
  fi

  # Dump relevant ipc_logging rings (icnss / wlan / cnss / qmi / wmi / smd / glink)
  su_sh "
    for d in '$DBG'/ipc_logging/*; do
      [ -d \"\$d\" ] || continue
      name=\$(basename \"\$d\")
      case \"\$name\" in
        *icnss*|*cnss*|*wlan*|*wmi*|*htc*|*ce*|*qmi*|*wpss*|*qrtr*|*smp2p*)
          echo \"===== IPC_LOG: \$name =====\"
          cat \"\$d/log\" 2>/dev/null || true
          ;;
      esac
    done
  " > "$OUT/wifi/ipc_wifi_wpss.txt"
else
  echo "[3/5] Skipping Wi-Fi (subsys=$SUBSYS)."
fi

if [ "$SUBSYS" = "bt" ] || [ "$SUBSYS" = "all" ]; then
  echo "[4/5] Capturing Bluetooth runtime state (uart/slimbus/btpower/ipc_logging)..."
  mkdir -p "$OUT/bt"
  su_sh "
    echo '=== bt sysfs / power ==='
    find /sys/devices -maxdepth 5 -iname '*bt*' 2>/dev/null | head -n 80
    echo '=== bt ipc_logging ==='
    for d in '$DBG'/ipc_logging/*; do
      [ -d \"\$d\" ] || continue
      name=\$(basename \"\$d\")
      case \"\$name\" in
        *bt*|*uart*|*geni*|*slim*|*qca*)
          echo \"===== IPC_LOG: \$name =====\"
          cat \"\$d/log\" 2>/dev/null || true
          ;;
      esac
    done
  " > "$OUT/bt/bt_state_and_ipc.txt"
else
  echo "[4/5] Skipping Bluetooth (subsys=$SUBSYS)."
fi

if [ "$SUBSYS" = "power" ] || [ "$SUBSYS" = "all" ]; then
  echo "[5/5] Capturing Stage-7 power/perf runtime state (cpufreq, devfreq, thermal, rpmh/sleep)..."
  mkdir -p "$OUT/power"
  su_sh '
    echo "=== CPUFREQ ==="
    for c in /sys/devices/system/cpu/cpufreq/policy*; do
      [ -d "$c" ] || continue
      echo "--- $(basename "$c") ---"
      for k in affected_cpus scaling_governor scaling_min_freq scaling_max_freq scaling_cur_freq scaling_available_frequencies; do
        [ -r "$c/$k" ] && printf "  %-30s: %s\n" "$k" "$(cat "$c/$k" 2>/dev/null)"
      done
    done
    echo "=== DEVFREQ (DDR/GPU/LLCC) ==="
    for d in /sys/class/devfreq/*; do
      [ -d "$d" ] || continue
      printf "%-36s cur=%-12s min=%-12s max=%-12s gov=%s\n" \
        "$(basename "$d")" \
        "$(cat "$d/cur_freq" 2>/dev/null || echo -)" \
        "$(cat "$d/min_freq" 2>/dev/null || echo -)" \
        "$(cat "$d/max_freq" 2>/dev/null || echo -)" \
        "$(cat "$d/governor" 2>/dev/null || echo -)"
    done
    echo "=== THERMAL ZONES ==="
    for z in /sys/class/thermal/thermal_zone*; do
      [ -d "$z" ] || continue
      printf "%-18s type=%-28s temp=%s\n" \
        "$(basename "$z")" \
        "$(cat "$z/type" 2>/dev/null || echo -)" \
        "$(cat "$z/temp" 2>/dev/null || echo -)"
    done
    echo "=== RPMH / SUBSYSTEM SLEEP STATS ==="
    for f in /sys/power/system_sleep/stats /sys/power/rpmh_stats/master_stats /sys/power/soc_sleep/stats; do
      if [ -r "$f" ]; then
        echo "--- $f ---"
        cat "$f" 2>/dev/null || true
      fi
    done
  ' > "$OUT/power/perf_power_snapshot.txt"
else
  echo "[5/5] Skipping Power/Perf (subsys=$SUBSYS)."
fi

echo ""
echo "================ NON-EMPTY CAPTURE AUDIT ================"
EMPTY_COUNT=0
while IFS= read -r f; do
  [ -z "$f" ] && continue
  sz="$(wc -c < "$f" | tr -d ' ')"
  rel="${f#$OUT/}"
  if [ "$sz" -eq 0 ]; then
    printf "  [WARN: EMPTY 0 B!]  %s\n" "$rel"
    EMPTY_COUNT=$((EMPTY_COUNT + 1))
  else
    printf "  [OK %10s B]  %s\n" "$sz" "$rel"
  fi
done < <(find "$OUT" -type f | sort)

echo "========================================================="
if [ "$EMPTY_COUNT" -gt 0 ]; then
  echo "WARNING: $EMPTY_COUNT file(s) are 0 bytes — inspect permissions/paths BEFORE relying on them!"
  exit 2
fi
echo "ALL CAPTURED FILES NON-EMPTY -> $OUT"
