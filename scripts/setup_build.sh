#!/usr/bin/env bash
# Bootstrap the gitignored work/UniXNU checkout from the OPD2515 fork.
#
# All OPD2515 changes to UniXNU and its 5 modified submodules (DarwinBoot,
# RamBlock, ArmSmmu4K, XnuPrelink, AdrenoMetal) live directly as commits on
# the `opd2515` branch under https://github.com/GuangYiDing/.
#
# Usage:
#   bash scripts/setup_build.sh                 # clone/pin UniXNU fork & init submodules
#   bash scripts/setup_build.sh --no-submodules # skip `git submodule update --init`
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UNIXNU_DIR="$ROOT/work/UniXNU"
UNIXNU_URL="https://github.com/GuangYiDing/UniXNU.git"
UNIXNU_UPSTREAM_URL="https://github.com/UniXNU/UniXNU.git"
UNIXNU_BRANCH="opd2515"
UNIXNU_COMMIT="b44d34c"
RUNTIME_DIR="$UNIXNU_DIR/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime"

INIT_SUBMODULES=1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --with-adrenometal)
      echo "Note: --with-adrenometal is now a no-op (AdrenoMetal opd2515 patches are included in the fork submodule)."
      shift
      ;;
    --no-submodules) INIT_SUBMODULES=0; shift ;;
    -h|--help)       sed -n '2,10p' "$0"; exit 0 ;;
    *)               echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

mkdir -p "$ROOT/work" "$ROOT/inputs" "$ROOT/out"

if [[ ! -d "$UNIXNU_DIR/.git" && ! -f "$UNIXNU_DIR/.git" ]]; then
  echo "==> [1/3] Cloning UniXNU fork ($UNIXNU_URL, branch $UNIXNU_BRANCH)..."
  git clone -b "$UNIXNU_BRANCH" "$UNIXNU_URL" "$UNIXNU_DIR"
  git -C "$UNIXNU_DIR" checkout "$UNIXNU_COMMIT"
  git -C "$UNIXNU_DIR" remote add upstream "$UNIXNU_UPSTREAM_URL" 2>/dev/null || true
else
  CUR_HEAD="$(git -C "$UNIXNU_DIR" rev-parse --short HEAD)"
  echo "==> [1/3] Found existing $UNIXNU_DIR (HEAD=$CUR_HEAD, pinned=$UNIXNU_COMMIT)"
  if [[ "$CUR_HEAD" != "$UNIXNU_COMMIT" ]]; then
    echo "  Hint: to sync to the pinned OPD2515 commit, run:"
    echo "    git -C work/UniXNU fetch origin && git -C work/UniXNU checkout $UNIXNU_COMMIT"
  fi
fi

if [[ "$INIT_SUBMODULES" -eq 1 ]]; then
  echo "==> [2/3] Syncing and updating UniXNU submodules..."
  git -C "$UNIXNU_DIR" submodule sync --recursive
  git -C "$UNIXNU_DIR" submodule update --init --recursive
else
  echo "==> [2/3] Skipping submodule update (--no-submodules)"
fi

echo "==> [3/3] Staging unixnu.local.toml & NativeAdrenoMetal.primelist..."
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
