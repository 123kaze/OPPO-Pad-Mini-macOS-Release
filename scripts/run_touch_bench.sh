#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One-command automated touch benchmark, A/B comparator (Legacy vs New), and real-device
# 32x48 HBP replay runner. Compiles the exact production kernel headers with ASan+UBSan.
#
# Usage:
#   bash scripts/run_touch_bench.sh                  # Full A/B table + save out/touch-bench-latest.json + diff vs baseline
#   bash scripts/run_touch_bench.sh --save-baseline  # Also save current metrics to out/touch-bench-baseline.json
#   bash scripts/run_touch_bench.sh --replay f.hbp   # Replay recorded real-device frames from `touch record <N>`
#   bash scripts/run_touch_bench.sh --record 20 f.hbp # Capture 20 live frames from USB-C serial & replay them immediately

set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

mkdir -p out
BIN="$(mktemp -t opd2515_touch_bench)"
trap 'rm -f "$BIN"' EXIT

clang++ -std=c++17 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined \
  -Iboard/opd2515/package tests/touch_eval_bench.cpp -o "$BIN"

SAVE_BASE=0
REPLAY_FILE=""
RECORD_N=""
RECORD_OUT=""

while [[ $# -gt 0 ]]; do
  case "$1" in
    --save-baseline) SAVE_BASE=1; shift ;;
    --replay) REPLAY_FILE="$2"; shift 2 ;;
    --record) RECORD_N="$2"; RECORD_OUT="$3"; shift 3 ;;
    *) echo "Unknown arg: $1"; exit 2 ;;
  esac
done

if [[ -n "$RECORD_N" ]]; then
  echo "==> Capturing ${RECORD_N} raw 32x48 HBP frames from USB-C serial -> ${RECORD_OUT}..."
  mkdir -p "$(dirname "$RECORD_OUT")"
  python3 - "$RECORD_N" "$RECORD_OUT" << 'PY'
import glob, os, select, sys, termios, time
n = int(sys.argv[1])
out_path = sys.argv[2]
ports = sorted(glob.glob("/dev/cu.usbmodem*"))
if not ports:
    print("ERROR: no /dev/cu.usbmodem* serial device found. Connect OPD2515 first.", file=sys.stderr)
    sys.exit(1)
fd = os.open(ports[0], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
attrs = termios.tcgetattr(fd)
attrs[0] = attrs[1] = attrs[3] = 0
attrs[2] = (attrs[2] & ~termios.CSIZE) | termios.CS8 | termios.CREAD | termios.CLOCAL
attrs[4] = attrs[5] = termios.B115200
termios.tcsetattr(fd, termios.TCSANOW, attrs)
termios.tcflush(fd, termios.TCIFLUSH)
os.write(fd, f"touch record {n}\r\n".encode())
buf = []
pending = ""
frames = 0
rows_in_frame = 0
deadline = time.time() + max(15.0, n * 0.6)
while time.time() < deadline:
    if frames >= n and rows_in_frame >= 96:
        break
    r, _, _ = select.select([fd], [], [], 0.25)
    if not r:
        continue
    chunk = os.read(fd, 16384).decode("utf-8", errors="ignore")
    if not chunk:
        continue
    pending += chunk
    while "\n" in pending:
        line, pending = pending.split("\n", 1)
        s = line.strip()
        if s.startswith("FRAME "):
            frames += 1
            rows_in_frame = 0
            buf.append(s + "\n")
        elif frames > 0 and s and (s[0].isdigit() or (s[0] == "-" and len(s) > 1 and s[1].isdigit())):
            rows_in_frame += 1
            buf.append(s + "\n")
os.close(fd)
with open(out_path, "w") as f:
    f.writelines(buf)
print(f"Captured {frames}/{n} frames ({len(buf)} lines) -> {out_path}")
if frames == 0:
    sys.exit(1)
PY
  "$BIN" --replay "$RECORD_OUT"
  exit 0
fi

if [[ -n "$REPLAY_FILE" ]]; then
  "$BIN" --replay "$REPLAY_FILE"
  exit 0
fi

"$BIN" --compare --json out/touch-bench-latest.json

if [[ "$SAVE_BASE" -eq 1 ]]; then
  cp out/touch-bench-latest.json out/touch-bench-baseline.json
  echo "Saved baseline -> out/touch-bench-baseline.json"
elif [[ -f out/touch-bench-baseline.json ]]; then
  python3 - << 'PY'
import json
with open("out/touch-bench-baseline.json") as f: base = json.load(f)["new"]
with open("out/touch-bench-latest.json") as f: cur = json.load(f)["new"]
diffs = [(k, base.get(k), cur.get(k)) for k in cur if base.get(k) != cur.get(k)]
if not diffs:
    print("DIFF vs out/touch-bench-baseline.json: 0 regressions, identical metrics.")
else:
    print("DIFF vs out/touch-bench-baseline.json:")
    for k, b, c in diffs:
        print(f"  {k}: {b} -> {c}")
PY
fi
