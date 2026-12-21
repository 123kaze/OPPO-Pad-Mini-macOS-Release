#!/usr/bin/env bash
# Build the zero-libc static AArch64 eBPF kprobe tracer for OPD2515 on macOS.
# Output goes to gitignored: work/ebpf/opd2515_ebpf_trace
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC_DIR="$REPO_ROOT/scripts/ebpf"
OUT_DIR="$REPO_ROOT/work/ebpf"
mkdir -p "$OUT_DIR"

CLANG="/opt/homebrew/opt/llvm/bin/clang"
LD_LLD="/opt/homebrew/bin/ld.lld"
if [ ! -x "$CLANG" ]; then
  echo "ERROR: LLVM clang not found at $CLANG (need upstream LLVM with bpf + aarch64 targets)" >&2
  exit 1
fi
if [ ! -x "$LD_LLD" ]; then
  LD_LLD="$REPO_ROOT/work/toolchain/LLVM-23.1.5-macOS-ARM64/bin/ld.lld"
fi

echo "[build_ebpf] 1/3 Compiling BPF object (target=bpfel)..."
"$CLANG" --target=bpfel -O2 -Wall -Wextra -fno-stack-protector -g0 \
  -I"$SRC_DIR" \
  -c "$SRC_DIR/opd2515_trace.bpf.c" \
  -o "$OUT_DIR/opd2515_trace.bpf.o"

echo "[build_ebpf] 2/3 Generating embedded BPF instruction header..."
python3 "$SRC_DIR/gen_bpf_header.py" \
  "$OUT_DIR/opd2515_trace.bpf.o" \
  "$OUT_DIR/bpf_progs_gen.h"

echo "[build_ebpf] 3/3 Compiling static arm64 Linux loader..."
"$CLANG" --target=aarch64-linux-musl -O2 -Wall -Wextra \
  -ffreestanding -nostdlib -fno-stack-protector -fno-pic -fno-pie \
  -I"$SRC_DIR" -I"$OUT_DIR" \
  -c "$SRC_DIR/opd2515_loader.c" \
  -o "$OUT_DIR/opd2515_loader.o"

"$LD_LLD" -m aarch64linux -static -nostdlib -e _start \
  -o "$OUT_DIR/opd2515_ebpf_trace" \
  "$OUT_DIR/opd2515_loader.o"

ls -lh "$OUT_DIR/opd2515_ebpf_trace"
file "$OUT_DIR/opd2515_ebpf_trace"
