#!/usr/bin/env bash
# OPPO Pad Mini (OPD2515) — Zero-Write Memory-Only macOS 27.3 Fastboot Launcher
#
# Safety guarantees:
#   - Boots a locally built boot.img (default: out/opd2515-stage6b.img or --image FILE).
#   - Probes `fastboot devices` & `fastboot getvar product == canoe` before sending anything.
#   - Strictly runs `fastboot boot` (RAM-only). NEVER flashes/erases any partition!
#   - Optional `--seed <file.dbr[.zst]>` swaps the scratch-data.img seed in a temporary
#     copy (e.g. 96 GiB / 128 GiB seed for 256 GB models).
#   - Optional `--image <file.img[.zst]>` boots a specific local boot image directly.
#   - Optional `--init-data` creates a temporary patched copy with `data-reset=1` for
#     FIRST-TIME initialization of a blank SHNGDATA persistent volume on p16 unixnu.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEFAULT_LOCAL_IMG="${REPO_DIR}/out/opd2515-stage6b.img"
CUSTOM_IMAGE=""

DECOMPRESS_ONLY=0
DRY_RUN=0
INIT_DATA=0
ASSUME_YES=0
CUSTOM_SEED=""
LOG_CAPTURE=0
LOG_FILE=""

usage() {
    cat <<'EOF'
Usage: bash scripts/boot_macos.sh [options]

Options:
  --image FILE        Path to a locally built boot.img (or .img.zst).
                      Default: out/opd2515-stage6b.img (built via docs/BUILD_FROM_SOURCE.md).
  --decompress-only   Only verify/decompress the target image (do not invoke fastboot)
  --dry-run           Verify image & fastboot readiness without booting
  --seed FILE         Use a custom DBRDISK1 Data seed (.dbr or .dbr.zst, e.g. 96 GiB
                      or 128 GiB for 256 GB models) by patching a temporary copy of
                      the local boot image. Never modifies the source image.
  --init-data         FIRST-TIME ONLY: append `data-reset=1` in a temporary boot image copy
                      to initialize (or wipe & recreate) the SHNGDATA persistent Data
                      volume on p16 unixnu. Never use on normal daily boots!
  --yes               Skip interactive confirmation for --init-data
  --log [FILE]        After booting, automatically attach USB-C serial console
                      and save the boot log (default: ./opd2515-boot-<ts>.log)
  -h, --help          Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --decompress-only) DECOMPRESS_ONLY=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
        --seed)
            [[ $# -ge 2 ]] || { echo "ERROR: --seed requires a file path" >&2; exit 2; }
            CUSTOM_SEED="$2"; shift 2 ;;
        --image)
            [[ $# -ge 2 ]] || { echo "ERROR: --image requires a file path" >&2; exit 2; }
            CUSTOM_IMAGE="$2"; shift 2 ;;
        --init-data) INIT_DATA=1; shift ;;
        --yes) ASSUME_YES=1; shift ;;
        --log)
            LOG_CAPTURE=1
            if [[ $# -ge 2 && "$2" != -* ]]; then
                LOG_FILE="$2"; shift 2
            else
                shift
            fi ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: unknown option: $1" >&2; usage; exit 2 ;;
    esac
done

sha256_file() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | awk '{print $1}'
    else
        sha256sum "$1" | awk '{print $1}'
    fi
}

TMP_DIR=""
cleanup() {
    if [[ -n "$TMP_DIR" && -d "$TMP_DIR" ]]; then
        rm -rf "$TMP_DIR"
    fi
}
trap cleanup EXIT

TARGET_IMG="${CUSTOM_IMAGE:-$DEFAULT_LOCAL_IMG}"
if [[ ! -f "$TARGET_IMG" ]]; then
    echo "ERROR: Local boot image not found: $TARGET_IMG" >&2
    echo "  Prebuilt kernel/boot images are no longer distributed in Git/Releases." >&2
    echo "  Build your own local boot image first (docs/BUILD_FROM_SOURCE.md):" >&2
    echo "    bash scripts/setup_build.sh" >&2
    echo "    bash scripts/extract_vendor_fw.sh --for-build" >&2
    echo "    bash scripts/build_and_audit.sh" >&2
    echo "  Or pass an existing local image via: bash scripts/boot_macos.sh --image /path/to/boot.img" >&2
    exit 1
fi

if [[ "$TARGET_IMG" == *.zst ]]; then
    if ! command -v zstd >/dev/null 2>&1; then
        echo "ERROR: zstd is required to decompress $TARGET_IMG" >&2
        exit 1
    fi
    TMP_DIR="$(mktemp -d)"
    BASE_IMG="${TMP_DIR}/boot.img"
    echo "[1/4] Decompressing local boot image $TARGET_IMG..."
    zstd -d -f "$TARGET_IMG" -o "$BASE_IMG"
else
    BASE_IMG="$TARGET_IMG"
fi

echo "[1/4] Verifying local boot image..."
echo "  file:   $BASE_IMG ($(wc -c < "$BASE_IMG" | tr -d ' ') bytes)"
echo "  sha256: $(sha256_file "$BASE_IMG")"

BOOT_IMG="$BASE_IMG"

SEED_LABEL="306 GiB"
if [[ -n "$CUSTOM_SEED" ]]; then
    if [[ ! -f "$CUSTOM_SEED" ]]; then
        echo "ERROR: Custom seed file not found: $CUSTOM_SEED" >&2
        exit 1
    fi
    SEED_GIB=$(python3 - "$CUSTOM_SEED" <<'PY'
import pathlib, shutil, struct, subprocess, sys
p = pathlib.Path(sys.argv[1])
hdr = p.read_bytes()[:4]
if p.suffix == ".zst" or hdr == b"\x28\xb5\x2f\xfd":
    if not shutil.which("zstd"):
        sys.exit("ERROR: zstd required to inspect .dbr.zst")
    proc = subprocess.run(["zstd", "-d", "-c", "-q", str(p)], capture_output=True)
    data = proc.stdout[:32]
else:
    data = p.read_bytes()[:32]
if len(data) < 32 or data[:8] != b"DBRDISK1":
    sys.exit("ERROR: invalid DBRDISK1 seed")
logical = struct.unpack_from("<Q", data, 16)[0]
print(logical // (1024**3))
PY
    )
    SEED_LABEL="${SEED_GIB} GiB (custom seed: $(basename "$CUSTOM_SEED"))"
    echo "  Custom Data seed: ${SEED_LABEL}"
fi

if [[ "$INIT_DATA" -eq 1 ]]; then
    echo ""
    echo "========================================================================"
    echo "  WARNING: --init-data (data-reset=1) MODE"
    echo "  This initializes the ${SEED_LABEL} SHNGDATA persistent APFS Data volume"
    echo "  on p16 unixnu (starting at offset 20 GiB). If macOS Data already exists"
    echo "  on this tablet, ALL macOS user files/apps inside SHNGDATA will be WIPED."
    echo "  (Android userdata and the 16.4 GiB SHNGROOT OS image are untouched.)"
    echo "========================================================================"
    if [[ "$DRY_RUN" -eq 0 && "$ASSUME_YES" -eq 0 ]]; then
        printf "Type 'INIT-DATA' to continue: "
        read -r CONFIRM
        if [[ "$CONFIRM" != "INIT-DATA" ]]; then
            echo "Aborted."
            exit 1
        fi
    fi
fi

if [[ "$INIT_DATA" -eq 1 || -n "$CUSTOM_SEED" ]]; then
    if [[ -z "$TMP_DIR" ]]; then
        TMP_DIR="$(mktemp -d)"
    fi
    BOOT_IMG="${TMP_DIR}/opd2515-macos-27.3-boot-patched.img"
    PATCH_ARGS=()
    if [[ -n "$CUSTOM_SEED" ]]; then
        PATCH_ARGS+=(--replace-seed "$CUSTOM_SEED")
    fi
    if [[ "$INIT_DATA" -eq 1 ]]; then
        PATCH_ARGS+=(--add-arg "data-reset=1")
    fi
    echo "Preparing temporary patched boot image..."
    python3 "${REPO_DIR}/scripts/patch_bootimg_args.py" "$BASE_IMG" "$BOOT_IMG" "${PATCH_ARGS[@]}"
fi

if [[ "$DECOMPRESS_ONLY" -eq 1 ]]; then
    echo "Done (--decompress-only)."
    exit 0
fi

if ! command -v fastboot >/dev/null 2>&1; then
    echo "ERROR: fastboot not found in PATH. Install Android Platform-Tools first." >&2
    exit 1
fi

echo "[3/4] Checking GBL Fastboot device readiness..."
DEVS=$(fastboot devices | awk 'NF >= 2 {print $0}')
if [[ -z "$DEVS" ]]; then
    echo "ERROR: No GBL Fastboot device detected." >&2
    echo "  How to enter GBL Fastboot (stock Android ABL Fastboot is NOT supported):" >&2
    echo "    1. Power off your OPPO Pad Mini." >&2
    echo "    2. Hold Volume Up (Vol+), then press Power until 'Entering Boot Menu' appears; release keys & wait 3s." >&2
    echo "    3. In 'Boot Menu', use Volume keys to highlight 'Enter Fastboot' and press Power." >&2
    echo "    4. When 'FASTBOOT MODE' appears, connect USB-C and re-run this script." >&2
    exit 1
fi
echo "  Detected: $DEVS"

PROD=$(fastboot getvar product 2>&1 | awk -F': ' '/product:/ {print $2; exit}' | tr -d '\r')
echo "  Fastboot product: ${PROD:-unknown}"
if [[ "${PROD}" != "canoe" ]]; then
    echo "ERROR: Expected GBL Fastboot (product=canoe), got '${PROD:-unknown}'!" >&2
    echo "  Stock Android ABL Fastboot is NOT supported. Please enter GBL Fastboot via Boot Menu -> Enter Fastboot." >&2
    exit 1
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[4/4] Dry-run OK. Command that would run:"
    echo "  fastboot boot \"$BOOT_IMG\""
    exit 0
fi

if [[ "$INIT_DATA" -eq 1 ]]; then
    echo "[4/4] Booting macOS 27.3 with data-reset=1 (first-time ${SEED_LABEL} SHNGDATA init)..."
    if [[ -n "$CUSTOM_SEED" ]]; then
        echo "  After macOS reaches desktop, reboot once and run: bash scripts/boot_macos.sh --seed \"$CUSTOM_SEED\""
    else
        echo "  After macOS reaches desktop, reboot once and use normal 'bash scripts/boot_macos.sh' from now on."
    fi
else
    echo "[4/4] Booting macOS 27.3 in RAM (zero writes to boot_a/efisp/GPT)..."
fi
fastboot boot "$BOOT_IMG"

if [[ "$LOG_CAPTURE" -eq 1 ]]; then
    if [[ -z "$LOG_FILE" ]]; then
        LOG_FILE="opd2515-boot-$(date +%Y%m%d-%H%M%S).log"
    fi
    echo ""
    echo "[log] Waiting for USB-C CDC-ACM console -> $LOG_FILE (Ctrl+C to stop)..."
    if [[ "$(uname -s)" == "Darwin" && -f "${REPO_DIR}/scripts/usb_console.py" ]]; then
        python3 "${REPO_DIR}/scripts/usb_console.py" --wait 30 --log "$LOG_FILE" || true
    elif [[ -f "${REPO_DIR}/scripts/collect_logs.py" ]]; then
        sleep 8
        python3 "${REPO_DIR}/scripts/collect_logs.py" --serial-only --watch 60 --out "${LOG_FILE%.log}.zip" || true
    else
        echo "[log] WARN: no serial console helper found under ${REPO_DIR}/scripts/" >&2
    fi
fi
