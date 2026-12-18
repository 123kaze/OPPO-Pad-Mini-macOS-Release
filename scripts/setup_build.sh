#!/usr/bin/env bash
# Bootstrap the gitignored work/UniXNU checkout and apply OPD2515 patches.
#
# Usage:
#   bash scripts/setup_build.sh                    # clone/pin UniXNU + apply unixnu & DarwinBoot patches
#   bash scripts/setup_build.sh --with-adrenometal # also apply OPD2515 AdrenoMetal cache patch
#   bash scripts/setup_build.sh --no-submodules    # skip `git submodule update --init`
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UNIXNU_DIR="$ROOT/work/UniXNU"
UNIXNU_URL="https://github.com/UniXNU/UniXNU.git"
UNIXNU_COMMIT="46e7331"
RUNTIME_DIR="$UNIXNU_DIR/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime"

WITH_ADRENOMETAL=0
INIT_SUBMODULES=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --with-adrenometal) WITH_ADRENOMETAL=1; shift ;;
    --no-submodules)    INIT_SUBMODULES=0; shift ;;
    -h|--help)          sed -n '2,8p' "$0"; exit 0 ;;
    *)                  echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

apply_series_idempotent() {
  local repo="$1"
  shift
  python3 - "$repo" "$@" <<'PY'
import os, shutil, subprocess, sys, tempfile
from pathlib import Path

repo = Path(sys.argv[1]).resolve()
patches = [Path(p).resolve() for p in sys.argv[2:] if os.path.isfile(p)]
if not patches:
    sys.exit(0)

# Collect all relative paths touched by the series so we can probe stacked patches in a temp copy.
touched = set()
for p in patches:
    out = subprocess.check_output(["git", "apply", "--numstat", str(p)], text=True)
    for line in out.splitlines():
        parts = line.split("\t", 2)
        if len(parts) == 3:
            touched.add(parts[2])

def reverse_series_ok(sub):
    if not sub:
        return True
    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        subprocess.run(["git", "init", "-q"], cwd=td, check=True)
        for rel in touched:
            src = repo / rel
            dst = td_p / rel
            if src.is_file():
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
        for p in reversed(sub):
            r = subprocess.run(["git", "apply", "--reverse", str(p)], cwd=td, capture_output=True)
            if r.returncode != 0:
                return False
        return True

# Find longest already-applied prefix.
applied = 0
for k in range(len(patches), 0, -1):
    if reverse_series_ok(patches[:k]):
        applied = k
        break

for p in patches[:applied]:
    print(f"  SKIP (already applied): {p.name}")

for p in patches[applied:]:
    r_fwd = subprocess.run(["git", "-C", str(repo), "apply", "--check", str(p)], capture_output=True, text=True)
    if r_fwd.returncode == 0:
        subprocess.run(["git", "-C", str(repo), "apply", str(p)], check=True)
        print(f"  APPLIED: {p.name}")
    elif subprocess.run(["git", "-C", str(repo), "apply", "--reverse", "--check", str(p)], capture_output=True).returncode == 0:
        print(f"  SKIP (already applied): {p.name}")
    else:
        print(f"  ERROR: patch does not apply cleanly to {repo}: {p.name}\n{r_fwd.stderr}", file=sys.stderr)
        sys.exit(1)
PY
}

mkdir -p "$ROOT/work" "$ROOT/inputs" "$ROOT/out"

if [[ ! -d "$UNIXNU_DIR/.git" && ! -f "$UNIXNU_DIR/.git" ]]; then
  echo "==> [1/4] Cloning UniXNU ($UNIXNU_URL)..."
  git clone "$UNIXNU_URL" "$UNIXNU_DIR"
  git -C "$UNIXNU_DIR" checkout "$UNIXNU_COMMIT"
else
  echo "==> [1/4] Found existing $UNIXNU_DIR (HEAD=$(git -C "$UNIXNU_DIR" rev-parse --short HEAD))"
fi

if [[ "$INIT_SUBMODULES" -eq 1 ]]; then
  echo "==> [2/4] Updating UniXNU submodules..."
  git -C "$UNIXNU_DIR" submodule update --init --recursive
else
  echo "==> [2/4] Skipping submodule update (--no-submodules)"
fi

echo "==> [3/4] Applying OPD2515 patches..."
apply_series_idempotent "$UNIXNU_DIR" "$ROOT"/board/opd2515/patches/unixnu/*.patch

if [[ -d "$UNIXNU_DIR/drivers/DarwinBoot" ]]; then
  apply_series_idempotent "$UNIXNU_DIR/drivers/DarwinBoot" "$ROOT"/board/opd2515/patches/darwinboot/*.patch
fi

if [[ -d "$UNIXNU_DIR/kits/XnuPrelink" ]]; then
  apply_series_idempotent "$UNIXNU_DIR/kits/XnuPrelink" "$ROOT"/board/opd2515/patches/xnuprelink/*.patch
fi

if [[ -d "$UNIXNU_DIR/drivers/RamBlock" ]]; then
  apply_series_idempotent "$UNIXNU_DIR/drivers/RamBlock" "$ROOT"/board/opd2515/patches/ramblock/*.patch
fi

if [[ -d "$UNIXNU_DIR/kits/ArmSmmu4K" ]]; then
  apply_series_idempotent "$UNIXNU_DIR/kits/ArmSmmu4K" "$ROOT"/board/opd2515/patches/armsmmu4k/*.patch
fi

if [[ "$WITH_ADRENOMETAL" -eq 1 && -d "$UNIXNU_DIR/drivers/AdrenoMetal" ]]; then
  apply_series_idempotent "$UNIXNU_DIR/drivers/AdrenoMetal" "$ROOT"/board/opd2515/patches/adrenometal/*.patch
fi

echo "==> [4/4] Staging unixnu.local.toml & NativeAdrenoMetal.primelist..."
LOCAL_TOML="$UNIXNU_DIR/unixnu.local.toml"
if [[ ! -f "$LOCAL_TOML" ]]; then
  cp "$ROOT/board/opd2515/configs/unixnu.local.toml.example" "$LOCAL_TOML"
  # Auto-detect LLVM bin directory if available
  LLVM_BIN=""
  for cand in \
    "$ROOT/work/toolchain/LLVM-23.1.5-macOS-ARM64/bin" \
    "$(command -v brew >/dev/null 2>&1 && brew --prefix llvm 2>/dev/null)/bin"; do
    if [[ -n "$cand" && -x "$cand/clang" ]]; then
      LLVM_BIN="$cand"
      break
    fi
  done
  if [[ -n "$LLVM_BIN" ]]; then
    python3 - "$LOCAL_TOML" "$LLVM_BIN" <<'PY'
import sys, pathlib
p = pathlib.Path(sys.argv[1])
txt = p.read_text().replace('clang_bin = "/opt/homebrew/opt/llvm/bin"', f'clang_bin = "{sys.argv[2]}"')
p.write_text(txt)
PY
  fi
  echo "  Created $LOCAL_TOML (clang_bin=${LLVM_BIN:-edit manually})"
else
  echo "  Keeping existing $LOCAL_TOML"
fi

mkdir -p "$RUNTIME_DIR"
if [[ ! -f "$RUNTIME_DIR/NativeAdrenoMetal.primelist" ]]; then
  cp "$ROOT/board/opd2515/configs/NativeAdrenoMetal.primelist" "$RUNTIME_DIR/NativeAdrenoMetal.primelist"
  echo "  Staged $RUNTIME_DIR/NativeAdrenoMetal.primelist"
fi

cat <<'EOF'

Setup complete! Next steps (see docs/BUILD_FROM_SOURCE.md for full details):
  1. Extract build-time proprietary firmware from YOUR OWN rooted OPD2515:
       bash scripts/extract_vendor_fw.sh --for-build
  2. Fetch pinned upstream sources (XNU, EDK2, corecrypto, etc.) and configure:
       (cd work/UniXNU && ./unixnu fetch && ./unixnu defconfig)
  3. Stage runtime payloads (gpu-addon, owner-trust-gpu, data-306g.dbr) into:
       work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/
  4. Build, pack, and audit the memory-only boot image:
       bash scripts/build_and_audit.sh
EOF
