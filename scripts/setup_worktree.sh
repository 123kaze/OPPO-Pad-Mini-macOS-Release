#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
# Hydrate gitignored shared workspace links (work, inputs, capture, out) in a
# linked Git worktree from the main repository checkout, and compute isolated
# per-worktree default boot image paths.
#
# Safe to run from either the main checkout (no-op) or any linked worktree
# (including external paths such as ~/.t3/worktrees/...).
#
# Usage:
#   bash scripts/setup_worktree.sh [--quiet] [--root <worktree_dir>]
#   bash scripts/setup_worktree.sh --default-output-img [--root <worktree_dir>]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
QUIET=0
PRINT_DEFAULT_IMG=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    --quiet|-q)
      QUIET=1
      shift
      ;;
    --default-output-img)
      PRINT_DEFAULT_IMG=1
      shift
      ;;
    --root)
      [[ $# -ge 2 ]] || { echo "ERROR: --root requires a directory argument" >&2; exit 2; }
      ROOT="$(cd "$2" && pwd -P)"
      shift 2
      ;;
    -h|--help)
      sed -n '2,13p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

resolve_main_root() {
  local common_dir
  common_dir="$(git -C "$ROOT" rev-parse --git-common-dir 2>/dev/null || true)"
  if [[ -z "$common_dir" ]]; then
    echo "$ROOT"
    return 0
  fi
  if [[ "$common_dir" != /* ]]; then
    common_dir="$ROOT/$common_dir"
  fi
  if [[ -d "$common_dir" ]]; then
    (cd "$common_dir/.." && pwd -P)
  else
    echo "$ROOT"
  fi
}

realpath_py() {
  python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$1"
}

MAIN_ROOT="$(resolve_main_root)"
IS_LINKED_WT=0
if [[ "$MAIN_ROOT" != "$ROOT" ]]; then
  IS_LINKED_WT=1
fi

if [[ "$PRINT_DEFAULT_IMG" -eq 1 ]]; then
  if [[ "$IS_LINKED_WT" -eq 0 ]]; then
    echo "out/opd2515-stage6b.img"
    exit 0
  fi
  raw_label="$(git -C "$ROOT" symbolic-ref --quiet --short HEAD 2>/dev/null || basename "$ROOT")"
  slug="$(printf '%s' "$raw_label" | tr -cs 'A-Za-z0-9._-' '-' | sed 's/^-*//; s/-*$//' | cut -c1-48)"
  if [[ -z "$slug" ]]; then
    slug="worktree"
  fi
  echo "out/opd2515-wt-${slug}.img"
  exit 0
fi

if [[ "$IS_LINKED_WT" -eq 0 ]]; then
  if [[ "$QUIET" -eq 0 ]]; then
    echo "[setup_worktree] Main checkout ($ROOT); no worktree symlinks needed."
  fi
  exit 0
fi

LINKED_COUNT=0
KEPT_COUNT=0
MISSING_NAMES=()

for name in work inputs capture out; do
  src="$MAIN_ROOT/$name"
  dst="$ROOT/$name"
  if [[ ! -e "$src" ]]; then
    MISSING_NAMES+=("$name")
    continue
  fi
  target="$(realpath_py "$src")"
  if [[ -e "$dst" ]]; then
    KEPT_COUNT=$((KEPT_COUNT + 1))
    continue
  fi
  if [[ -L "$dst" ]]; then
    # Heal stale/broken symlink left behind by a moved checkout.
    ln -sfn "$target" "$dst"
  else
    ln -s "$target" "$dst"
  fi
  LINKED_COUNT=$((LINKED_COUNT + 1))
  if [[ "$QUIET" -eq 0 ]]; then
    echo "[setup_worktree] linked $name -> $target"
  fi
done

if [[ "$QUIET" -eq 0 ]]; then
  echo "[setup_worktree] ready: $ROOT (linked=$LINKED_COUNT kept=$KEPT_COUNT main=$MAIN_ROOT)"
  if [[ ${#MISSING_NAMES[@]} -gt 0 ]]; then
    echo "[setup_worktree] note: not present in main checkout (skipped): ${MISSING_NAMES[*]}"
  fi
fi
