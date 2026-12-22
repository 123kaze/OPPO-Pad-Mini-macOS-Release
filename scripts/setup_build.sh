#!/usr/bin/env bash
# Bootstrap the gitignored work/UniXNU checkout from the OPD2515 fork.
#
# All OPD2515 changes to UniXNU, its 5 modified submodules (DarwinBoot,
# RamBlock, ArmSmmu4K, XnuPrelink, AdrenoMetal), and gbl_root_canoe (efisp)
# live directly as commits on the `opd2515` branch under
# https://github.com/GuangYiDing/.
#
# Usage:
#   bash scripts/setup_build.sh                 # clone/pin UniXNU fork & init submodules
#   bash scripts/setup_build.sh --with-gbl      # also clone/pin GuangYiDing/gbl_root_canoe fork
#   bash scripts/setup_build.sh --no-submodules # skip `git submodule update --init`
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK_DIR="$ROOT/work"
UNIXNU_URL="https://github.com/GuangYiDing/UniXNU.git"
UNIXNU_UPSTREAM_URL="https://github.com/UniXNU/UniXNU.git"
UNIXNU_BRANCH="opd2515"
UNIXNU_COMMIT="d040838"
GBL_URL="https://github.com/GuangYiDing/gbl_root_canoe.git"
GBL_UPSTREAM_URL="https://github.com/SuperTurtleDev/gbl_root_canoe.git"
GBL_BRANCH="opd2515"
GBL_COMMIT="121a168"

INIT_SUBMODULES=1
WITH_GBL=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --with-adrenometal)
      echo "Note: --with-adrenometal is now a no-op (AdrenoMetal opd2515 patches are included in the fork submodule)."
      shift
      ;;
    --work-dir)      WORK_DIR="$2"; shift 2 ;;
    --with-gbl)      WITH_GBL=1; shift ;;
    --no-submodules) INIT_SUBMODULES=0; shift ;;
    -h|--help)       sed -n '2,12p' "$0"; exit 0 ;;
    *)               echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

UNIXNU_DIR="$WORK_DIR/UniXNU"
GBL_DIR="$WORK_DIR/gbl_root_canoe"
RUNTIME_DIR="$UNIXNU_DIR/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime"

mkdir -p "$WORK_DIR" "$ROOT/inputs" "$ROOT/out"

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

if [[ "$WITH_GBL" -eq 1 ]]; then
  if [[ ! -d "$GBL_DIR/.git" && ! -f "$GBL_DIR/.git" ]]; then
    echo "==> [optional] Cloning gbl_root_canoe fork ($GBL_URL, branch $GBL_BRANCH)..."
    git clone -b "$GBL_BRANCH" "$GBL_URL" "$GBL_DIR"
    git -C "$GBL_DIR" checkout "$GBL_COMMIT"
    git -C "$GBL_DIR" remote add upstream "$GBL_UPSTREAM_URL" 2>/dev/null || true
  else
    GBL_HEAD="$(git -C "$GBL_DIR" rev-parse --short HEAD)"
    echo "==> [optional] Found existing $GBL_DIR (HEAD=$GBL_HEAD, pinned=$GBL_COMMIT)"
    if [[ "$GBL_HEAD" != "$GBL_COMMIT" ]]; then
      echo "  Hint: to sync to the pinned OPD2515 commit, run:"
      echo "    git -C work/gbl_root_canoe fetch origin && git -C work/gbl_root_canoe checkout $GBL_COMMIT"
    fi
  fi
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
  2. Configure defconfig and fetch pinned upstream sources (XNU, EDK2, corecrypto, etc.):
       (cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig && ./unixnu fetch)
  3. Stage runtime payloads (gpu-addon, owner-trust-gpu, data-306g.dbr) into:
       work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/
  4. Build, pack, and audit the memory-only boot image:
       bash scripts/build_and_audit.sh
EOF
