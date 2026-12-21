#!/usr/bin/env python3
"""Fast single-pass disassembly & symbol index cache for stock OPD2515 vendor .ko files.

Stores caches under gitignored `capture/.disasm_cache/` keyed by module path + mtime/size,
so offline reverse engineering can query any symbol or search instructions in milliseconds
instead of repeatedly spawning `llvm-objdump` on large modules like qca_cld3_wcn7750.ko.

Usage:
  python3 scripts/ko_disasm_cache.py index qca_cld3_wcn7750.ko
  python3 scripts/ko_disasm_cache.py show  qca_cld3_wcn7750.ko init_cmd_send_tlv [sym2 ...]
  python3 scripts/ko_disasm_cache.py find  qca_cld3_wcn7750.ko wmask
  python3 scripts/ko_disasm_cache.py grep  qca_cld3_wcn7750.ko "0x4020" [--limit 40]
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CACHE_DIR = ROOT / "capture" / ".disasm_cache"
TOOLCHAIN_OBJDUMP = ROOT / "work/toolchain/LLVM-23.1.5-macOS-ARM64/bin/llvm-objdump"

SYM_HDR_RE = re.compile(rb"^[0-9a-fA-F]+ <([^>]+)>:\r?$")


def find_objdump() -> str:
    found = shutil.which("llvm-objdump")
    if found:
        return found
    if TOOLCHAIN_OBJDUMP.is_file():
        return str(TOOLCHAIN_OBJDUMP)
    sys.exit("ERROR: llvm-objdump not found (run `source work/toolchain/env.sh` first)")


def resolve_ko(spec: str) -> Path:
    p = Path(spec)
    if p.is_file():
        return p.resolve()
    rel = ROOT / spec
    if rel.is_file():
        return rel.resolve()
    hits = sorted((ROOT / "capture").rglob(spec))
    hits = [h for h in hits if h.is_file() and ".disasm_cache" not in h.parts]
    if hits:
        return hits[0].resolve()
    sys.exit(f"ERROR: module not found under repo or capture/: {spec}")


def cache_paths(ko: Path):
    st = ko.stat()
    key = hashlib.sha256(f"{ko}:{st.st_size}:{st.st_mtime_ns}".encode()).hexdigest()[:16]
    stem = f"{ko.name}.{key}"
    return CACHE_DIR / f"{stem}.asm", CACHE_DIR / f"{stem}.idx.json"


def ensure_index(ko: Path, force: bool = False):
    CACHE_DIR.mkdir(parents=True, exist_ok=True)
    asm_path, idx_path = cache_paths(ko)
    if not force and asm_path.is_file() and idx_path.is_file():
        return asm_path, json.loads(idx_path.read_text())

    objdump = find_objdump()
    tmp_asm = asm_path.with_suffix(".asm.tmp")
    with tmp_asm.open("wb") as out:
        proc = subprocess.run([objdump, "-d", str(ko)], stdout=out, stderr=subprocess.PIPE)
        if proc.returncode != 0:
            tmp_asm.unlink(missing_ok=True)
            sys.exit(f"ERROR: llvm-objdump failed:\n{proc.stderr.decode(errors='replace')}")

    # Single-pass byte-offset index over symbol headers: sym -> [start_off, end_off]
    index = {}
    cur_sym = None
    cur_start = 0
    with tmp_asm.open("rb") as f:
        while True:
            off = f.tell()
            line = f.readline()
            if not line:
                if cur_sym is not None:
                    index[cur_sym] = [cur_start, off]
                break
            m = SYM_HDR_RE.match(line)
            if m:
                if cur_sym is not None:
                    index[cur_sym] = [cur_start, off]
                cur_sym = m.group(1).decode("utf-8", "replace")
                cur_start = off

    tmp_asm.replace(asm_path)
    tmp_idx = idx_path.with_suffix(".json.tmp")
    tmp_idx.write_text(json.dumps(index))
    tmp_idx.replace(idx_path)
    return asm_path, index


def cmd_index(args):
    ko = resolve_ko(args.module)
    asm_path, idx = ensure_index(ko, force=args.force)
    sz_mb = asm_path.stat().st_size / (1024 * 1024)
    print(f"OK: {ko.name} -> {len(idx)} symbols indexed ({sz_mb:.1f} MiB cache @ {asm_path.relative_to(ROOT)})")


def cmd_show(args):
    ko = resolve_ko(args.module)
    asm_path, idx = ensure_index(ko)
    with asm_path.open("rb") as f:
        for sym in args.symbols:
            span = idx.get(sym)
            if span is None:
                print(f"MISSING: {sym}", file=sys.stderr)
                continue
            f.seek(span[0])
            chunk = f.read(span[1] - span[0]).decode("utf-8", "replace")
            if args.max_lines and args.max_lines > 0:
                lines = chunk.splitlines()
                if len(lines) > args.max_lines:
                    chunk = "\n".join(lines[: args.max_lines]) + f"\n... ({len(lines) - args.max_lines} more lines)\n"
            sys.stdout.write(chunk)
            if not chunk.endswith("\n"):
                sys.stdout.write("\n")


def cmd_find(args):
    ko = resolve_ko(args.module)
    _, idx = ensure_index(ko)
    rx = re.compile(args.pattern, re.IGNORECASE)
    matches = [s for s in idx if rx.search(s)]
    for s in matches[: args.limit]:
        print(s)
    if len(matches) > args.limit:
        print(f"... ({len(matches) - args.limit} more matches; pass --limit N)")


def cmd_grep(args):
    ko = resolve_ko(args.module)
    asm_path, _ = ensure_index(ko)
    rx = re.compile(args.pattern, re.IGNORECASE if args.ignore_case else 0)
    cur_sym = "<none>"
    shown = 0
    with asm_path.open("r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.endswith(":\n") and "<" in line and ">:" in line:
                cur_sym = line.split("<", 1)[1].split(">:", 1)[0]
                continue
            if rx.search(line):
                print(f"[{cur_sym}] {line.rstrip()}")
                shown += 1
                if shown >= args.limit:
                    print(f"... (hit --limit {args.limit})")
                    break


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_idx = sub.add_parser("index", help="Build or verify disassembly index cache")
    p_idx.add_argument("module", help="Module filename (searched in capture/) or path")
    p_idx.add_argument("--force", action="store_true")
    p_idx.set_defaults(fn=cmd_index)

    p_show = sub.add_parser("show", help="Print cached disassembly for symbol(s)")
    p_show.add_argument("module")
    p_show.add_argument("symbols", nargs="+")
    p_show.add_argument("--max-lines", type=int, default=0)
    p_show.set_defaults(fn=cmd_show)

    p_find = sub.add_parser("find", help="Search symbol names by regex")
    p_find.add_argument("module")
    p_find.add_argument("pattern")
    p_find.add_argument("--limit", type=int, default=50)
    p_find.set_defaults(fn=cmd_find)

    p_grep = sub.add_parser("grep", help="Search disassembly lines with enclosing symbol name")
    p_grep.add_argument("module")
    p_grep.add_argument("pattern")
    p_grep.add_argument("-i", "--ignore-case", action="store_true")
    p_grep.add_argument("--limit", type=int, default=40)
    p_grep.set_defaults(fn=cmd_grep)

    args = ap.parse_args()
    args.fn(args)


if __name__ == "__main__":
    main()
