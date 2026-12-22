#!/usr/bin/env bash
# OPPO Pad Mini (OPD2515) — Pure Read-Only Vendor Firmware & Sensor Registry Extractor
#
# Pulls YOUR OWN device's proprietary runtime blobs from stock rooted Android
# (never distributed in Git) so macOS 27.3 gets:
#   1. vpu40_1v.mbn          -> Iris 4 hardware video decode (H.264/HEVC/AV1/HDR)
#   2. sensors_registry.bin  -> ADSP SSC IMU + Auto-Rotate (preserving your unit's calibration)
#
# Usage:
#   bash scripts/extract_vendor_fw.sh [out_dir]            # runtime blobs only (default: vendor-fw-out/)
#   bash scripts/extract_vendor_fw.sh --for-build          # also stage build-time GPU/Wi-Fi/video/sensor blobs into inputs/
#
# Safety guarantee: 100% READ-ONLY on Android. Only copies files out via `adb`.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FOR_BUILD=0
OUT_DIR=""
while [[ $# -gt 0 ]]; do
    case "$1" in
        --for-build) FOR_BUILD=1; shift ;;
        -h|--help) sed -n '2,14p' "$0"; exit 0 ;;
        *) OUT_DIR="$1"; shift ;;
    esac
done
OUT_DIR="${OUT_DIR:-${REPO_DIR}/vendor-fw-out}"
STAGE_DIR="${OUT_DIR}/.stage-android"

VIDEO_PINS="${REPO_DIR}/board/opd2515/configs/video-firmware.pins"

sha256_file() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        sha256sum "$1" | awk '{print $1}'
    fi
}

for bin in adb python3 tar; do
    if ! command -v "$bin" >/dev/null 2>&1; then
        echo "ERROR: Missing required tool '$bin'" >&2
        exit 1
    fi
done

echo "[1/4] Checking rooted Android ADB connection (OPD2515)..."
ADB_DEVS=$(adb devices | awk 'NR>1 && $2=="device" {print $1}')
if [[ -z "$ADB_DEVS" ]]; then
    echo "ERROR: No Android ADB device detected. Boot stock Android with USB Debugging enabled." >&2
    exit 1
fi

MODEL=$(adb shell getprop ro.product.model | tr -d '\r')
DEVICE=$(adb shell getprop ro.product.device | tr -d '\r')
if [[ "$MODEL" != *"OPD2515"* && "$DEVICE" != *"OP6548L1"* && "$DEVICE" != *"OPD2515"* ]]; then
    echo "ERROR: Expected OPPO Pad Mini (OPD2515/OP6548L1), got model='$MODEL' device='$DEVICE'" >&2
    exit 1
fi
if ! adb shell su -c "id" 2>/dev/null | grep -q "uid=0"; then
    echo "ERROR: Root (su) permission over ADB is required to read /mnt/vendor/persist/sensors/registry/." >&2
    exit 1
fi
echo "  OK: ${MODEL} (${DEVICE}) with Root ADB"

rm -rf "$STAGE_DIR"
mkdir -p "$OUT_DIR" "$STAGE_DIR/soc0" "$STAGE_DIR/vendor/etc" "$STAGE_DIR/odm/etc" "$STAGE_DIR/mnt/vendor/persist/sensors"

echo "[2/4] Extracting Iris 4 video firmware (vpu40_1v.mbn)..."
VPU_SRC=$(adb shell su -c '
for p in /vendor/firmware/vpu40_1v.mbn /vendor/firmware_mnt/image/vpu40_1v.mbn; do
    if [ -f "$p" ]; then echo "$p"; break; fi
done' | tr -d '\r')

if [[ -z "$VPU_SRC" ]]; then
    echo "ERROR: Could not find vpu40_1v.mbn on device under /vendor/firmware/ or /vendor/firmware_mnt/image/" >&2
    exit 1
fi
adb exec-out "su -c 'cat ${VPU_SRC}'" > "${OUT_DIR}/vpu40_1v.mbn"
VPU_SIZE=$(wc -c < "${OUT_DIR}/vpu40_1v.mbn" | tr -d ' ')
VPU_SHA=$(sha256_file "${OUT_DIR}/vpu40_1v.mbn")
echo "  Extracted ${VPU_SRC} -> ${OUT_DIR}/vpu40_1v.mbn (${VPU_SIZE} B)"
if python3 - "$REPO_DIR" "$VIDEO_PINS" "$VPU_SHA" "$VPU_SIZE" <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, str(Path(sys.argv[1]) / "scripts"))
import firmware_pins
pins = firmware_pins.read_pins(Path(sys.argv[2]))
variants = pins.get("video-firmware/vpu40_1v.mbn", ())
raise SystemExit(0 if firmware_pins.matches_pin(variants, sys.argv[3], int(sys.argv[4])) else 1)
PY
then
    echo "  SHA-256/size matches board/opd2515/configs/video-firmware.pins: ${VPU_SHA}"
else
    echo "  NOTE: SHA-256=${VPU_SHA} (${VPU_SIZE} B) not in board/opd2515/configs/video-firmware.pins (normal on newer/older OTA)"
fi

echo "[3/4] Extracting & packing ADSP sensor registry (sensors_registry.bin)..."
for f in soc_id hw_platform platform_subtype platform_subtype_id platform_version revision; do
    adb exec-out "su -c 'cat /sys/devices/soc0/${f} 2>/dev/null'" > "${STAGE_DIR}/soc0/${f}" || true
done

adb exec-out "su -c 'tar -cf - -C /vendor/etc sensors 2>/dev/null'" | tar -xf - -C "${STAGE_DIR}/vendor/etc"
adb exec-out "su -c 'tar -cf - -C /odm/etc sensor 2>/dev/null'" | tar -xf - -C "${STAGE_DIR}/odm/etc"
adb exec-out "su -c 'tar -cf - -C /mnt/vendor/persist/sensors registry 2>/dev/null'" | tar -xf - -C "${STAGE_DIR}/mnt/vendor/persist/sensors"

python3 "${REPO_DIR}/scripts/pack_sensors_registry.py" \
    --capture-root "$STAGE_DIR" \
    --out "${OUT_DIR}/sensors_registry.bin"

rm -rf "$STAGE_DIR"

if [[ "$FOR_BUILD" -eq 1 ]]; then
    echo "[3b/4] Extracting build-time GPU & Wi-Fi BDF blobs into inputs/ (for source builds)..."
    mkdir -p "${REPO_DIR}/inputs/gpu-firmware" "${REPO_DIR}/inputs/wifi-bdf" \
             "${REPO_DIR}/inputs/video-firmware" "${REPO_DIR}/inputs/sensors-registry"

    for f in gen80900_gmu.bin gen80900_sqe.fw gen80900_zap.mbn; do
        SRC=$(adb shell su -c "for d in /vendor/firmware /vendor/firmware_mnt/image; do [ -f \"\$d/${f}\" ] && echo \"\$d/${f}\" && break; done" | tr -d '\r')
        if [[ -z "$SRC" ]]; then
            echo "ERROR: Could not find ${f} on device" >&2
            exit 1
        fi
        adb exec-out "su -c 'cat ${SRC}'" > "${REPO_DIR}/inputs/gpu-firmware/${f}"
        echo "  Extracted ${SRC} -> inputs/gpu-firmware/${f}"
    done

    for f in bdwlan.elf regdb.bin; do
        SRC="/odm/etc/wifi/wcn7750/${f}"
        if ! adb shell su -c "[ -f '${SRC}' ]" 2>/dev/null; then
            echo "ERROR: Could not find ${SRC} on device" >&2
            exit 1
        fi
        adb exec-out "su -c 'cat ${SRC}'" > "${REPO_DIR}/inputs/wifi-bdf/${f}"
        echo "  Extracted ${SRC} -> inputs/wifi-bdf/${f}"
    done

    cp "${OUT_DIR}/vpu40_1v.mbn" "${REPO_DIR}/inputs/video-firmware/vpu40_1v.mbn"
    cp "${OUT_DIR}/sensors_registry.bin" "${REPO_DIR}/inputs/sensors-registry/sensors_registry.bin"

    # Verify build-time pins strictly against board/opd2515/configs/*.pins
    for spec in "gpu-firmware.pins:inputs/gpu-firmware" "wifi-bdf.pins:inputs/wifi-bdf"; do
        PINS="${REPO_DIR}/board/opd2515/configs/${spec%%:*}"
        DIR="${REPO_DIR}/${spec#*:}"
        if ! python3 "${REPO_DIR}/scripts/firmware_pins.py" "$PINS" "$DIR"; then
            echo "WARNING: ${spec#*:} firmware pins do not match; resolve before building" >&2
        fi
    done
fi

echo "[4/4] Done! Output files ready in: ${OUT_DIR}"
ls -lh "${OUT_DIR}/vpu40_1v.mbn" "${OUT_DIR}/sensors_registry.bin"
cat <<EOF

Next step (once booted into macOS 27.3):
  Copy BOTH files into /Users/macos/Library/Firmware/ (or /private/var/ngpu/firmware/)
  on the tablet via SSH (USB-C en1 or Wi-Fi), then reboot macOS once:

    ssh macos@<TABLET_IP> "mkdir -p /Users/macos/Library/Firmware"
    scp "${OUT_DIR}/vpu40_1v.mbn" "${OUT_DIR}/sensors_registry.bin" macos@<TABLET_IP>:/Users/macos/Library/Firmware/
EOF
