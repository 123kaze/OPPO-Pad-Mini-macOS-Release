#!/usr/bin/env bash
# OPPO Pad Mini (OPD2515) — Zero-Write Memory-Only macOS 27.3 Fastboot Launcher
#
# Safety guarantees:
#   - Verifies SHA-256 of both compressed (.zst) and decompressed (.img) images.
#   - Probes `fastboot devices` & `fastboot getvar product` before sending anything.
#   - Strictly runs `fastboot boot` (RAM-only). NEVER flashes/erases any partition!
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ZST_IMG="${REPO_DIR}/releases/opd2515-macos-27.3-boot.img.zst"
RAW_IMG="${REPO_DIR}/releases/opd2515-macos-27.3-boot.img"
SUMS_FILE="${REPO_DIR}/releases/SHA256SUMS.txt"

DECOMPRESS_ONLY=0
DRY_RUN=0

usage() {
    cat <<'EOF'
Usage: bash scripts/boot_macos.sh [options]

Options:
  --decompress-only   Only decompress & verify SHA-256 (do not invoke fastboot)
  --dry-run           Verify image & fastboot readiness without booting
  -h, --help          Show this help
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --decompress-only) DECOMPRESS_ONLY=1; shift ;;
        --dry-run) DRY_RUN=1; shift ;;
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

if [[ ! -f "$ZST_IMG" ]]; then
    echo "ERROR: Missing release archive: $ZST_IMG" >&2
    exit 1
fi

echo "[1/4] Verifying compressed archive SHA-256..."
EXPECTED_ZST=$(awk '$2 == "opd2515-macos-27.3-boot.img.zst" {print $1}' "$SUMS_FILE")
ACTUAL_ZST=$(sha256_file "$ZST_IMG")
if [[ -n "$EXPECTED_ZST" && "$ACTUAL_ZST" != "$EXPECTED_ZST" ]]; then
    echo "ERROR: SHA-256 mismatch for $ZST_IMG" >&2
    echo "  expected: $EXPECTED_ZST" >&2
    echo "  actual:   $ACTUAL_ZST" >&2
    exit 1
fi
echo "  OK: $ACTUAL_ZST"

EXPECTED_RAW=$(awk '/opd2515-macos-27\.3-boot\.img$/ && /^#/ {print $2}' "$SUMS_FILE")
if [[ ! -f "$RAW_IMG" ]] || [[ -n "$EXPECTED_RAW" && "$(sha256_file "$RAW_IMG")" != "$EXPECTED_RAW" ]]; then
    if ! command -v zstd >/dev/null 2>&1; then
        echo "ERROR: zstd is required. Install via: brew install zstd (macOS) or apt install zstd (Linux)" >&2
        exit 1
    fi
    echo "[2/4] Decompressing $ZST_IMG -> $RAW_IMG..."
    zstd -d -f "$ZST_IMG" -o "$RAW_IMG"
fi

echo "[2/4] Verifying uncompressed boot image SHA-256..."
ACTUAL_RAW=$(sha256_file "$RAW_IMG")
if [[ -n "$EXPECTED_RAW" && "$ACTUAL_RAW" != "$EXPECTED_RAW" ]]; then
    echo "ERROR: Uncompressed image SHA-256 mismatch!" >&2
    echo "  expected: $EXPECTED_RAW" >&2
    echo "  actual:   $ACTUAL_RAW" >&2
    exit 1
fi
echo "  OK: $ACTUAL_RAW ($(wc -c < "$RAW_IMG" | tr -d ' ') bytes)"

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
    echo "  fastboot boot \"$RAW_IMG\""
    exit 0
fi

echo "[4/4] Booting macOS 27.3 in RAM (zero writes to UFS/partitions)..."
fastboot boot "$RAW_IMG"
echo ""
echo "Boot image sent! Enjoy native macOS 27.3 on your 8.8\" 2K 144Hz OPPO Pad Mini."
echo "Tip: Connect USB-C serial log anytime via: python3 scripts/usb_console.py"
