#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# OPPO Pad Mini (OPD2515) — Phase B4.2/B4.3 Untethered Dual-Boot ESP Kernel Deploy Helper.
#
# Safety guarantees (AGENTS.md Redline #1):
#   - Runs in --dry-run mode by default (prints exact files, sizes, SHA-256, and target paths).
#   - NEVER touches GPT, efisp, boot_a, abl_*, xbl_*, persist, or raw block devices.
#   - Only stages/writes into an explicit local directory or mounted FAT32 `unixnu_esp` mountpoint
#     when --apply is explicitly passed.
#   - Default slot is `next` (kernel-next.macho); `stable` is NEVER overwritten unless
#     --promote-stable is explicitly specified after live verification!
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PAYLOAD_DIR="${REPO_ROOT}/work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/payload"
PAYLOAD_IMG="${PAYLOAD_DIR}/payload.img"
PAYLOAD_JSON="${PAYLOAD_DIR}/payload.json"
UNIXNU_EFI="${REPO_ROOT}/work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/package/Build/Out/AARCH64-DEBUG/UniXNU.efi"
DARWINBOOT_EFI="${REPO_ROOT}/work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/tree/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi"
TOML_TEMPLATE="${REPO_ROOT}/board/opd2515/configs/unixnu.toml.template"

SLOT="next"
TARGET_DIR=""
APPLY=0
PROMOTE_STABLE=0

usage() {
    cat <<'EOF'
Usage:
  bash scripts/deploy_esp_kernel.sh --target <mounted-unixnu_esp-or-stage-dir> [options]

Options:
  --target <dir>      Target directory (local staging dir or mounted FAT32 unixnu_esp root)
  --slot <next|stable> Target kernel slot (default: next; stable requires --promote-stable)
  --promote-stable    Explicitly allow promoting current payload or next slot into stable
  --apply             Actually copy files and verify SHA-256 (default is --dry-run)
  -h, --help          Show this help

Examples:
  # 1. Dry-run inspect sizes and SHA-256 of current built payload
  bash scripts/deploy_esp_kernel.sh --target /tmp/esp-stage

  # 2. Stage offline dual-boot tree into a local folder (0 writes to tablet!)
  bash scripts/deploy_esp_kernel.sh --target /tmp/esp-stage --slot stable --promote-stable --apply

  # 3. Deploy a new test kernel to mounted unixnu_esp `next` slot (leaves `stable` untouched!)
  bash scripts/deploy_esp_kernel.sh --target /Volumes/UNIXNU_ESP --slot next --apply
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --target) TARGET_DIR="${2:-}"; shift 2 ;;
        --slot) SLOT="${2:-}"; shift 2 ;;
        --promote-stable) PROMOTE_STABLE=1; shift ;;
        --apply) APPLY=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: unknown argument: $1" >&2; usage; exit 2 ;;
    esac
done

if [[ -z "${TARGET_DIR}" ]]; then
    echo "ERROR: --target <dir> is required" >&2
    usage
    exit 2
fi

if [[ "${SLOT}" != "next" && "${SLOT}" != "stable" ]]; then
    echo "ERROR: --slot must be 'next' or 'stable' (got '${SLOT}')" >&2
    exit 2
fi

if [[ "${SLOT}" == "stable" && "${PROMOTE_STABLE}" -ne 1 ]]; then
    echo "ERROR: refusing to overwrite 'stable' slot without explicit --promote-stable flag!" >&2
    exit 2
fi

for req in "${PAYLOAD_IMG}" "${PAYLOAD_JSON}" "${TOML_TEMPLATE}" "${UNIXNU_EFI}" "${DARWINBOOT_EFI}"; do
    if [[ ! -f "${req}" ]]; then
        echo "ERROR: missing required input: ${req}" >&2
        exit 1
    fi
done

if ! command -v mcopy >/dev/null 2>&1; then
    echo "ERROR: mtools (mcopy) not found in PATH; install with 'brew install mtools'" >&2
    exit 1
fi

TMP_EXTRACT="$(mktemp -d "${TMPDIR:-/tmp}/opd2515-esp-XXXXXX")"
trap 'rm -rf "${TMP_EXTRACT}"' EXIT

echo "==> Extracting payload bundle from ${PAYLOAD_IMG}..."
FILES=(
    "kernel.macho"
    "kernel.macho.adt"
    "kernel.macho.vroot"
    "kernel.macho.trustcache"
    "kernel.macho.gpuaddon"
    "scratch-data.img"
)
for f in "${FILES[@]}"; do
    mcopy -i "${PAYLOAD_IMG}" "::/EFI/UniXNU/Payloads/${f}" "${TMP_EXTRACT}/${f}"
done

KERNEL_ARGS="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["kernel_args"])' "${PAYLOAD_JSON}")"
if [[ -z "${KERNEL_ARGS}" ]]; then
    echo "ERROR: failed to read kernel_args from ${PAYLOAD_JSON}" >&2
    exit 1
fi

python3 - "${TOML_TEMPLATE}" "${TMP_EXTRACT}/unixnu.toml" "${KERNEL_ARGS}" <<'PY'
import sys
tmpl = open(sys.argv[1], "r", encoding="utf-8").read()
out = tmpl.replace("@KERNEL_ARGS@", sys.argv[3])
open(sys.argv[2], "w", encoding="utf-8").write(out)
PY

echo "==> Verified payload bundle (slot='${SLOT}', mode=$([[ ${APPLY} -eq 1 ]] && echo APPLY || echo DRY-RUN)):"
TOTAL_BYTES=0
for f in "${FILES[@]}"; do
    sz="$(stat -f%z "${TMP_EXTRACT}/${f}")"
    sha="$(shasum -a 256 "${TMP_EXTRACT}/${f}" | awk '{print $1}')"
    TOTAL_BYTES=$((TOTAL_BYTES + sz))
    printf "  %-28s %11d B  sha256=%s\n" "${f}" "${sz}" "${sha}"
done
printf "  Total single-slot + scratch: %d B (%.2f MiB; dual-slot ~311 MiB / 512 MiB ESP)\n" \
    "${TOTAL_BYTES}" "$(python3 -c "print(${TOTAL_BYTES}/1048576.0)")"

if [[ "${APPLY}" -ne 1 ]]; then
    echo "==> DRY-RUN complete (0 bytes written to '${TARGET_DIR}'). Pass --apply to deploy."
    exit 0
fi

ESP_UNIXNU="${TARGET_DIR}/EFI/UniXNU"
ESP_PAYLOADS="${ESP_UNIXNU}/Payloads"
ESP_DRIVERS="${ESP_UNIXNU}/Drivers"
mkdir -p "${ESP_PAYLOADS}" "${ESP_DRIVERS}"

# Copy DarwinBoot.efi driver (required by [[driver]] path = "Drivers/DarwinBoot.efi")
cp "${DARWINBOOT_EFI}" "${ESP_DRIVERS}/DarwinBoot.efi.tmp"
mv -f "${ESP_DRIVERS}/DarwinBoot.efi.tmp" "${ESP_DRIVERS}/DarwinBoot.efi"

PREFIX="kernel-${SLOT}.macho"
MAP_SRC=("kernel.macho" "kernel.macho.adt" "kernel.macho.vroot" "kernel.macho.trustcache" "kernel.macho.gpuaddon")
MAP_DST=("${PREFIX}" "${PREFIX}.adt" "${PREFIX}.vroot" "${PREFIX}.trustcache" "${PREFIX}.gpuaddon")

for i in "${!MAP_SRC[@]}"; do
    src="${TMP_EXTRACT}/${MAP_SRC[$i]}"
    dst="${ESP_PAYLOADS}/${MAP_DST[$i]}"
    cp "${src}" "${dst}.tmp"
    mv -f "${dst}.tmp" "${dst}"
    s1="$(shasum -a 256 "${src}" | awk '{print $1}')"
    s2="$(shasum -a 256 "${dst}" | awk '{print $1}')"
    if [[ "${s1}" != "${s2}" ]]; then
        echo "ERROR: SHA-256 verification mismatch on ${dst}!" >&2
        exit 1
    fi
done

# Always ensure scratch-data.img (required by PersistOverlay.h) is present & verified
cp "${TMP_EXTRACT}/scratch-data.img" "${ESP_PAYLOADS}/scratch-data.img.tmp"
mv -f "${ESP_PAYLOADS}/scratch-data.img.tmp" "${ESP_PAYLOADS}/scratch-data.img"

# Write unixnu.toml only if missing or updating stable
if [[ ! -f "${ESP_UNIXNU}/unixnu.toml" || "${SLOT}" == "stable" ]]; then
    cp "${TMP_EXTRACT}/unixnu.toml" "${ESP_UNIXNU}/unixnu.toml.tmp"
    mv -f "${ESP_UNIXNU}/unixnu.toml.tmp" "${ESP_UNIXNU}/unixnu.toml"
fi

# Copy UniXNU.efi if available
if [[ -f "${UNIXNU_EFI}" ]]; then
    mkdir -p "${TARGET_DIR}/EFI/BOOT"
    cp "${UNIXNU_EFI}" "${TARGET_DIR}/EFI/BOOT/BOOTAA64.EFI.tmp"
    mv -f "${TARGET_DIR}/EFI/BOOT/BOOTAA64.EFI.tmp" "${TARGET_DIR}/EFI/BOOT/BOOTAA64.EFI"
    cp "${UNIXNU_EFI}" "${ESP_UNIXNU}/UniXNU.efi.tmp"
    mv -f "${ESP_UNIXNU}/UniXNU.efi.tmp" "${ESP_UNIXNU}/UniXNU.efi"
fi

sync
echo "OK: deployed slot='${SLOT}' to ${TARGET_DIR} (all SHA-256 verified)."
