#!/usr/bin/env bash
# One-command incremental build + bootimg pack + 4-gate mechanical preflight audit
# for OPPO Pad Mini (OPD2515) macOS 27.3 bring-up.
#
# Usage:
#   bash scripts/build_and_audit.sh                      # Gate C fast-fail + kernel + payload + pack + 4-gate audit
#   bash scripts/build_and_audit.sh --build-only         # Gate C fast-fail + kernel + payload only (skip pack & full audit)
#   bash scripts/build_and_audit.sh --pack-and-audit-only # pack bootimg + 4-gate audit only
#   bash scripts/build_and_audit.sh --audit-only         # 4-gate audit only
#   bash scripts/build_and_audit.sh --no-audit           # build + pack without running audit or Gate C fast-fail
#   bash scripts/build_and_audit.sh --no-fast-gate-c     # skip pre-compile Gate C fast-fail (still runs full audit at [3/3])
#   bash scripts/build_and_audit.sh --skip-gate-c        # skip Gate C in [3/3] audit (used when Gate C already passed)
#   bash scripts/build_and_audit.sh --output out/foo.img
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
cd "$ROOT"

ORIG_ARGS=("$@")
AUDIT_ONLY=0
BUILD_ONLY=0
PACK_AND_AUDIT_ONLY=0
RUN_AUDIT=1
FAST_GATE_C=1
SKIP_GATE_C=0
OUTPUT_IMG="out/opd2515-stage6b.img"
OUTPUT_IMG_EXPLICIT=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --audit-only)          AUDIT_ONLY=1; shift ;;
    --build-only)          BUILD_ONLY=1; shift ;;
    --pack-and-audit-only) PACK_AND_AUDIT_ONLY=1; shift ;;
    --no-audit)            RUN_AUDIT=0; FAST_GATE_C=0; shift ;;
    --no-fast-gate-c)      FAST_GATE_C=0; shift ;;
    --skip-gate-c)         SKIP_GATE_C=1; shift ;;
    --output)              OUTPUT_IMG="$2"; OUTPUT_IMG_EXPLICIT=1; shift 2 ;;
    -h|--help)
      sed -n '2,12p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

MODE_COUNT=$((AUDIT_ONLY + BUILD_ONLY + PACK_AND_AUDIT_ONLY))
if [[ "$MODE_COUNT" -gt 1 ]]; then
  echo "ERROR: --audit-only, --build-only, and --pack-and-audit-only are mutually exclusive" >&2
  exit 2
fi

if [[ -f "$ROOT/scripts/setup_worktree.sh" ]]; then
  if [[ ! -e "$ROOT/work" || ! -e "$ROOT/out" || ! -e "$ROOT/inputs" || ! -e "$ROOT/capture" ]]; then
    bash "$ROOT/scripts/setup_worktree.sh" --quiet || true
  fi
  if [[ "$OUTPUT_IMG_EXPLICIT" -eq 0 ]]; then
    OUTPUT_IMG="$(bash "$ROOT/scripts/setup_worktree.sh" --default-output-img)"
  fi
fi

# Serialize concurrent builds targeting the same work/UniXNU tree WITHOUT holding the tablet device lease.
DEVICE_LEASE_PY=""
if [[ -f "$ROOT/scripts/device_lease.py" ]]; then
  DEVICE_LEASE_PY="$ROOT/scripts/device_lease.py"
elif [[ -f "$ROOT/../scripts/device_lease.py" ]]; then
  DEVICE_LEASE_PY="$ROOT/../scripts/device_lease.py"
fi
if [[ -z "${OPD_BUILD_LOCK_WRAPPED:-}" && "${OPD_BUILD_LOCK_BYPASS:-0}" != "1" && -n "$DEVICE_LEASE_PY" ]]; then
  export OPD_BUILD_LOCK_WRAPPED=1
  if [[ ${#ORIG_ARGS[@]} -gt 0 ]]; then
    exec python3 "$DEVICE_LEASE_PY" run \
      --resource build \
      --build-root "$ROOT/work/UniXNU" \
      --mode exclusive-build \
      --owner "${OPD_LEASE_OWNER:-build_and_audit}" \
      --wait "${OPD_BUILD_WAIT_SEC:-600}" \
      -- bash "$0" "${ORIG_ARGS[@]}"
  else
    exec python3 "$DEVICE_LEASE_PY" run \
      --resource build \
      --build-root "$ROOT/work/UniXNU" \
      --mode exclusive-build \
      --owner "${OPD_LEASE_OWNER:-build_and_audit}" \
      --wait "${OPD_BUILD_WAIT_SEC:-600}" \
      -- bash "$0"
  fi
fi

OUT_BASE="$ROOT/work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos"
UNIXNU_EFI="$OUT_BASE/package/Build/Out/AARCH64-DEBUG/UniXNU.efi"
PAYLOAD_IMG="$OUT_BASE/payload/payload.img"
DARWINBOOT_EFI="$OUT_BASE/tree/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi"

if [[ -f "$ROOT/work/toolchain/env.sh" ]]; then
  # shellcheck disable=SC1091
  source "$ROOT/work/toolchain/env.sh"
elif command -v brew >/dev/null 2>&1; then
  _LLVM_PREFIX="$(brew --prefix llvm 2>/dev/null || true)"
  if [[ -n "$_LLVM_PREFIX" && -d "$_LLVM_PREFIX/bin" ]]; then
    case ":$PATH:" in
      *":$_LLVM_PREFIX/bin:"*) ;;
      *) export PATH="$PATH:$_LLVM_PREFIX/bin" ;;
    esac
  fi
  unset _LLVM_PREFIX
fi

T_START=$SECONDS

DID_FAST_GATE_C=0
if [[ "$AUDIT_ONLY" -eq 0 && "$PACK_AND_AUDIT_ONLY" -eq 0 && "$RUN_AUDIT" -eq 1 && "$FAST_GATE_C" -eq 1 && "$SKIP_GATE_C" -eq 0 ]]; then
  echo "==> [0/3] Fast-Fail Gate C (parallel cached Mac host ASan/UBSan unit tests)..."
  T0=$SECONDS
  python3 "$ROOT/scripts/preflight_audit.py" --gate-c-only
  DID_FAST_GATE_C=1
  echo "    done in $((SECONDS - T0))s"
fi

if [[ "$AUDIT_ONLY" -eq 0 && "$PACK_AND_AUDIT_ONLY" -eq 0 ]]; then
  echo "==> [1/3] Building kernel & payload (UNIXNU_DEVICE=$ROOT/board/opd2515)..."
  T1=$SECONDS
  (
    cd "$ROOT/work/UniXNU"
    unset SDKROOT
    UNIXNU_DEVICE="$ROOT/board/opd2515" ./unixnu kernel
    UNIXNU_DEVICE="$ROOT/board/opd2515" ./unixnu payload
  )
  echo "    done in $((SECONDS - T1))s"
fi

if [[ "$AUDIT_ONLY" -eq 0 && "$BUILD_ONLY" -eq 0 ]]; then
  if [[ ! -f "$UNIXNU_EFI" && -f "$ROOT/releases/efi/UniXNU.efi" ]]; then
    echo "    (using open-source releases/efi/UniXNU.efi)"
    UNIXNU_EFI="$ROOT/releases/efi/UniXNU.efi"
  fi
  if [[ ! -f "$DARWINBOOT_EFI" && -f "$ROOT/releases/efi/DarwinBoot.efi" ]]; then
    echo "    (using open-source releases/efi/DarwinBoot.efi)"
    DARWINBOOT_EFI="$ROOT/releases/efi/DarwinBoot.efi"
  fi
  echo "==> [2/3] Packing memory-only boot image -> $OUTPUT_IMG..."
  T2=$SECONDS
  mkdir -p "$(dirname "$OUTPUT_IMG")"
  python3 "$ROOT/scripts/pack_bootimg.py" \
    --unixnu-efi "$UNIXNU_EFI" \
    --payload "$PAYLOAD_IMG" \
    --darwinboot-efi "$DARWINBOOT_EFI" \
    --output "$OUTPUT_IMG"
  python3 - "$OUTPUT_IMG" "$OUT_BASE/tree/build/opd2515-drivers/build-identity.json" "$OUT_BASE/kernel/kernel.macho" <<'PYMETA'
import datetime, hashlib, json, sys
from pathlib import Path

img_path = Path(sys.argv[1])
id_path = Path(sys.argv[2])
km_path = Path(sys.argv[3])
meta_path = Path(str(img_path) + ".meta.json")

def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        while True:
            b = f.read(4 << 20)
            if not b:
                break
            h.update(b)
    return h.hexdigest()

ident = {}
if id_path.is_file():
    try:
        ident = json.loads(id_path.read_text(encoding="utf-8"))
    except Exception:
        ident = {}

meta = {
    "schema_version": 1,
    "build_id": ident.get("build_id", "unknown"),
    "release": ident.get("release", "unknown"),
    "git_sha": ident.get("git_sha", "unknown"),
    "dirty": bool(ident.get("dirty", False)),
    "built_utc": ident.get("built_utc") or datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "expected_boot": "ramdisk",
    "bootimg_path": str(img_path),
    "bootimg_size": img_path.stat().st_size,
    "bootimg_sha256": sha256_file(img_path),
    "kernel_macho_sha256": sha256_file(km_path) if km_path.is_file() else "",
}
meta_path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
print(f"  build_id            : {meta['build_id']} (meta -> {meta_path})")
PYMETA
  echo "    done in $((SECONDS - T2))s"
fi

if [[ "$RUN_AUDIT" -eq 1 && "$BUILD_ONLY" -eq 0 ]]; then
  echo "==> [3/3] Running pre-flight audit (scripts/preflight_audit.py)..."
  T3=$SECONDS
  AUDIT_ARGS=(--boot-img "$OUTPUT_IMG")
  if [[ "$SKIP_GATE_C" -eq 1 || "$DID_FAST_GATE_C" -eq 1 ]]; then
    AUDIT_ARGS+=(--skip-gate-c)
  fi
  python3 "$ROOT/scripts/preflight_audit.py" "${AUDIT_ARGS[@]}"
  echo "    done in $((SECONDS - T3))s"
fi

echo "==> Total elapsed: $((SECONDS - T_START))s"
