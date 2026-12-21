#!/usr/bin/env python3
"""Firmware disassembly, reverse-call-graph, and Data.msc log decode cache.

Supports closed-source firmware ELFs (Hexagon WPSS wpss_seg06.elf, future ADSP/GMU ELFs)
with persistent caches under gitignored `<repo>/capture/.fw_cache/` (auto-resolving the
git common dir's `capture/` when invoked from a linked worktree).

Zero external dependencies (Python stdlib only).

Usage:
  python3 scripts/fw_cache.py pack-seg <mdt_path> <seg_idx> --out <elf_path>
  python3 scripts/fw_cache.py index   [elf] [--mcpu hexagonv68] [--msc Data.msc] [--force]
  python3 scripts/fw_cache.py show    <start_addr> [end_addr] [--lines 60] [--elf ...]
  python3 scripts/fw_cache.py callers <addr> [--context 2] [--limit 50] [--elf ...]
  python3 scripts/fw_cache.py grep    <regex> [--limit 60] [-i] [--elf ...]
  python3 scripts/fw_cache.py msc     <id_or_regex> [--msc ...] [--limit 50]
  python3 scripts/fw_cache.py decode  <log_path> [--msc ...] [--elf ...] [--out ...] [--summary-out ...] [--filter-only]
  python3 scripts/fw_cache.py status
"""

from __future__ import annotations

import argparse
import bisect
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_ELF_REL = Path("capture/groundtruth/wpss-fw/wpss_seg06.elf")
DEFAULT_MSC_REL = Path("capture/groundtruth/wifi/Data.msc")
INDEX_SCHEMA_VERSION = 1

# Regexes for disassembly parsing & annotation
INSN_LINE_RE = re.compile(r"^\s*([0-9a-fA-F]+):\s+")
LABEL_LINE_RE = re.compile(r"^([0-9a-fA-F]+)\s+<([^>]+)>:\s*$")
# Matches #0x... / ##0x... / #(0x...) not immediately preceded by '+' (avoids struct/stack +#0x offsets)
IMM_HEX_RE = re.compile(r"(?<![+0-9a-zA-Z_])#+\(?(0x[0-9a-fA-F]+)\)?")
HEXAGON_BRANCH_RE = re.compile(r"\b(?:call|jump(?::[nt]+)?)\s+0x([0-9a-fA-F]+)\b")
ARM_BRANCH_RE = re.compile(r"\b(?:blx?|b(?:\.[a-z0-9]+)?)\s+(?:0x)?([0-9a-fA-F]{5,8})\s+<")
ALLOCFRAME_RE = re.compile(r"\ballocframe\s*\(")

# Data.msc parser & printf formatter
MSC_LINE_RE = re.compile(r"^(\d+),([^,]*),(.*)$")
PRINTF_SPEC_RE = re.compile(
    r"%(%|[-+0 #]*\d*(?:\.\d+)?(?:ll|l|hh|h|z|j|t)?[diuoxXpfeEgGaAcspn])"
)

# Serial log patterns for `decode`
DIAG_HDR_RE = re.compile(r"(\[wifi\]\s+WMI DIAG_EVENT\b.*)")
FW_REC_RE = re.compile(
    r"\[wifi\]\s+fw\[(\d+)\]\s+\+(\d+)\s+id=(\d+)\s+b1=([0-9a-fA-F]+)(.*)"
)
HEX_TOKEN_RE = re.compile(r"^(?:0x)?[0-9a-fA-F]+$")
WIFI_CMD_RE = re.compile(r"(\[wifi\]\s+cmd:.*)")
SCAN_EVT_RE = re.compile(r"(\[wifi\]\s+WMI SCAN_EVENT:.*)")
PDEV_BASE_RE = re.compile(r"(\[wifi\]\s+PDEV_BASE:.*)")
PDEV_TX_RE = re.compile(r"(\[wifi\]\s+PDEV_TX:.*)")
PDEV_RX_RE = re.compile(r"(\[wifi\]\s+PDEV_RX:.*)")
SCAN_TABLE_RE = re.compile(r"(\[wifi\]\s+=== WCN7750 Scan Table:.*)")
RX_STATS_RE = re.compile(r"(\[wifi\]\s+RX stats:.*)")
WIFI_STATE_RE = re.compile(r"(\[wifi\]\s+state=.*)")
CRASH_REASON_RE = re.compile(r"(\[rproc\]\s+wpss crash reason.*)")
SMEM_611_START_RE = re.compile(r"SMEM item 611 full text")
SMEM_611_PIPE_RE = re.compile(r"\[rproc\]\s+\|(.*)")
PANIC_RE = re.compile(r"(?:\bPANIC\b|panic\(cpu|Kernel Panic)", re.IGNORECASE)
AP_ROW_RE = re.compile(r"(\[wifi\]\s+\d+\s+-\d+\s+\d{4}\s+.*)")
WIFI_TEMP_RE = re.compile(r"(\[wifi\]\s+(?:WMI )?TEMP\b.*|\[wifi\]\s+temp=.*)", re.IGNORECASE)

# High-frequency low-signal FW log IDs filtered out in --filter-only / summary highlights
NOISY_FW_IDS = {
    701,   # En Soft Abort
    705,   # coex abort
    1029,  # TPCDBG periodic per-pkt power
    5071,  # ADT Profile End
    5073,  # ADT Profile Start
    5336,  # WAL_COEX_*
    5341,  # WAL_COEX_MNGR
    5364,  # WAL_COEX_*
    5367,  # WAL_COEX_*
    5382,  # COEX_BT_INTERVAL
    5383,  # COEX_BT_INTERVAL_START
    5392,  # WAL_COEX_GPM_RECV
    5434,  # COEX_MWS_OTHER
    5441, 5442, 5443, 5444, 5445, 5446, 5447,  # WAL_COEX_WGHTS
    5452,  # WAL_COEX_VDEV_STATE
    5459,  # WAL_COEX_*
    5466,  # WAL_COEX_SCHEDULER
    5498,  # WAL_COEX_SLEEP
    5500,  # WAL_COEX_POWER_CHANGE
    5524,  # WAL_MCI_GPM_SENT
    5530,  # WAL_MCI_GPM_SENT Disable BT
    5539,  # WAL_MCI_GPM_SENT
    5555,  # WHAL_MCI_GPM_SENT
    5562,  # WAL_COEX_BT_ML
    5688, 5690, 5691, 5692, 5693,  # WAL_COEX_UPDATE_AUX*
    7536,  # wpm_change_req
    10478, 10480, 10481, 10482, 10490,  # RESMGR_OCS periodic
    10568, 10569, 10570, 10571, 10574, 10575, 10576, 10577, 10580, 10581,  # RESMGR_CHMMGR
    14685,  # PS_STA_PM_ARB_RESOLVE
    17192,  # Logging debug stats
}

HIGH_SIGNAL_RE = re.compile(
    r"ASSERT|FAIL|ERR|DROP|ABORT|TIMEOUT|CONGEST|CCA_BUSY|CYCLE|SCAN_|HTT|SRNG|"
    r"WMI_CMD_RX|PDEV_PARAM|CHAINMASK|RX_FILTER|rx_filter|TEMP|CAL|SAR|MGMT|"
    r"BEACON|PROBE|FCS|PHYDBG|NOT HANDLED|not handled|whalGetCycleCounters|"
    r"MPDU_FCS|CHANNEL_CONGESTION",
    re.IGNORECASE,
)


def get_git_common_root() -> Path:
    """Resolve the root of the main repository when invoked from a git worktree."""
    try:
        r = subprocess.run(
            ["git", "-C", str(REPO_ROOT), "rev-parse", "--git-common-dir"],
            capture_output=True,
            text=True,
            timeout=2.0,
        )
        if r.returncode == 0:
            gd = Path(r.stdout.strip())
            if not gd.is_absolute():
                gd = (REPO_ROOT / gd).resolve()
            else:
                gd = gd.resolve()
            if gd.name == ".git":
                return gd.parent
    except Exception:
        pass
    return REPO_ROOT


COMMON_ROOT = get_git_common_root()


def resolve_capture_root() -> Path:
    local_cap = REPO_ROOT / "capture"
    if local_cap.is_dir():
        return local_cap
    common_cap = COMMON_ROOT / "capture"
    if common_cap.is_dir():
        return common_cap
    return local_cap


def resolve_cache_dir(override: str | Path | None) -> Path:
    if override:
        return Path(override).expanduser().resolve()
    return resolve_capture_root() / ".fw_cache"


def _candidate_roots() -> list[Path]:
    roots = [REPO_ROOT]
    if COMMON_ROOT != REPO_ROOT:
        roots.append(COMMON_ROOT)
    return roots


def find_objdump() -> str:
    found = shutil.which("llvm-objdump")
    if found:
        return found

    candidates: list[Path] = []
    for root in _candidate_roots():
        tc = root / "work" / "toolchain"
        candidates.append(tc / "bin" / "llvm-objdump")
        if tc.is_dir():
            for sub in sorted(tc.glob("LLVM*/bin/llvm-objdump"), reverse=True):
                candidates.append(sub)
            for sub in sorted(tc.glob("*/bin/llvm-objdump"), reverse=True):
                if sub not in candidates:
                    candidates.append(sub)
        env_sh = tc / "env.sh"
        if env_sh.is_file():
            try:
                txt = env_sh.read_text(encoding="utf-8", errors="replace")
                for m in re.finditer(r'(/[A-Za-z0-9_./+-]+/bin)\b', txt):
                    candidates.append(Path(m.group(1)) / "llvm-objdump")
            except OSError:
                pass

    candidates.extend([
        Path("/opt/homebrew/opt/llvm/bin/llvm-objdump"),
        Path("/usr/local/opt/llvm/bin/llvm-objdump"),
    ])

    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)

    sys.exit(
        "ERROR: llvm-objdump not found in PATH, work/toolchain/, or /opt/homebrew/opt/llvm/bin/"
    )


def resolve_elf(spec: str | None) -> Path:
    if spec:
        p = Path(spec).expanduser()
        if p.is_file():
            return p.resolve()
        for root in _candidate_roots():
            rel = root / spec
            if rel.is_file():
                return rel.resolve()
        cap = resolve_capture_root()
        if cap.is_dir():
            hits = [
                h for h in sorted(cap.rglob(spec))
                if h.is_file() and ".fw_cache" not in h.parts and ".disasm_cache" not in h.parts
            ]
            if hits:
                return hits[0].resolve()
        sys.exit(f"ERROR: firmware ELF not found: {spec}")

    for root in _candidate_roots():
        cand = root / DEFAULT_ELF_REL
        if cand.is_file():
            return cand.resolve()
    sys.exit(f"ERROR: default firmware ELF not found ({DEFAULT_ELF_REL}); pass --elf <path>")


def resolve_msc(spec: str | None, required: bool = False) -> Path | None:
    if spec is not None:
        if spec.lower() in ("none", ""):
            return None
        p = Path(spec).expanduser()
        if p.is_file():
            return p.resolve()
        for root in _candidate_roots():
            rel = root / spec
            if rel.is_file():
                return rel.resolve()
        sys.exit(f"ERROR: Data.msc not found: {spec}")

    for root in _candidate_roots():
        cand = root / DEFAULT_MSC_REL
        if cand.is_file():
            return cand.resolve()
    if required:
        sys.exit(f"ERROR: default Data.msc not found ({DEFAULT_MSC_REL}); pass --msc <path>")
    return None


def parse_addr(s: str) -> int:
    s = s.strip()
    if s.lower().startswith("0x"):
        return int(s, 16)
    return int(s, 16)


def read_elf_machine(elf_path: Path) -> int:
    try:
        hdr = elf_path.open("rb").read(20)
        if len(hdr) >= 20 and hdr[:4] == b"\x7fELF":
            endian = "<" if hdr[5] == 1 else ">"
            return struct.unpack_from(f"{endian}H", hdr, 18)[0]
    except OSError:
        pass
    return 0


def load_msc(msc_path: Path | None) -> dict[int, tuple[str, str]]:
    """Load Data.msc into {msg_id: (arg_types, fmt_string)}."""
    if not msc_path or not msc_path.is_file():
        return {}
    entries: dict[int, tuple[str, str]] = {}
    last_id: int | None = None
    with msc_path.open("r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            line = raw.rstrip("\r\n")
            if not line or line.startswith("VERSION:"):
                continue
            m = MSC_LINE_RE.match(line)
            if m:
                mid = int(m.group(1))
                types = m.group(2).strip()
                fmt = m.group(3).strip()
                entries[mid] = (types, fmt)
                last_id = mid
            elif last_id is not None and line.strip():
                t0, f0 = entries[last_id]
                entries[last_id] = (t0, f0 + " " + line.strip())
    return entries


def cache_paths(
    cache_dir: Path, elf: Path, mcpu: str, msc: Path | None
) -> tuple[Path, Path]:
    st = elf.stat()
    msc_key = ""
    if msc and msc.is_file():
        mst = msc.stat()
        msc_key = f"|{msc.resolve()}:{mst.st_size}:{mst.st_mtime_ns}"
    raw_key = f"{elf.resolve()}:{st.st_size}:{st.st_mtime_ns}|{mcpu}{msc_key}"
    h = hashlib.sha256(raw_key.encode("utf-8")).hexdigest()[:16]
    stem = f"{elf.name}.{h}"
    return cache_dir / f"{stem}.asm", cache_dir / f"{stem}.idx.json"


def annotate_disasm_line(line: str, msc: dict[int, tuple[str, str]]) -> tuple[str, bool]:
    """Annotate #0x... / ##0x... / #(0x...) immediates matching Data.msc IDs."""
    if not msc:
        return line, False
    if "immext(" in line or "allocframe(" in line:
        return line, False
    notes: list[str] = []
    seen: set[int] = set()
    for m in IMM_HEX_RE.finditer(line):
        try:
            v = int(m.group(1), 16)
        except ValueError:
            continue
        if (v & 0xF) == 0 and 0x100 <= v <= 0x60000:
            mid = v >> 4
            if mid not in seen and mid in msc:
                seen.add(mid)
                notes.append(f"MSG[{mid}]={msc[mid][1]}")
    if not notes:
        return line, False
    return f"{line}  ;; {' | '.join(notes)}", True


def ensure_index(
    elf: Path,
    cache_dir: Path,
    mcpu: str | None = None,
    msc: Path | None = None,
    force: bool = False,
) -> tuple[Path, dict[str, Any]]:
    cache_dir.mkdir(parents=True, exist_ok=True)
    e_machine = read_elf_machine(elf)
    eff_mcpu = mcpu if mcpu is not None else ("hexagonv68" if e_machine == 164 else "")
    asm_path, idx_path = cache_paths(cache_dir, elf, eff_mcpu, msc)

    if not force and asm_path.is_file() and idx_path.is_file():
        try:
            idx = json.loads(idx_path.read_text(encoding="utf-8"))
            if idx.get("version") == INDEX_SCHEMA_VERSION:
                return asm_path, idx
        except (OSError, json.JSONDecodeError):
            pass

    objdump = find_objdump()
    cmd = [objdump, "-d"]
    if eff_mcpu:
        cmd.append(f"--mcpu={eff_mcpu}")
    cmd.append(str(elf))

    msc_map = load_msc(msc)
    is_hexagon = (e_machine == 164) or eff_mcpu.startswith("hexagon")

    tmp_asm = asm_path.with_suffix(".asm.tmp")
    tmp_idx = idx_path.with_suffix(".json.tmp")

    addr_chunks: list[list[int]] = []   # [addr, line_no, byte_off] every 128 insns
    line_chunks: list[list[int]] = []   # [line_no, byte_off] every 256 lines
    func_addrs: list[int] = []
    func_lines: list[int] = []
    func_seen: set[int] = set()
    callers: dict[str, list[int]] = {}

    text_start: int | None = None
    text_end: int = 0
    insn_count = 0
    line_no = 0
    byte_off = 0
    annotated_count = 0
    pkt_start_addr: int | None = None
    pkt_start_line: int = 0

    proc = subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=1 << 16
    )
    assert proc.stdout is not None and proc.stderr is not None

    try:
        with tmp_asm.open("wb") as out_f:
            for raw_line in proc.stdout:
                line_no += 1
                if (line_no - 1) % 256 == 0:
                    line_chunks.append([line_no, byte_off])

                text = raw_line.decode("utf-8", "replace").rstrip("\r\n")

                lm = LABEL_LINE_RE.match(text)
                if lm:
                    laddr = int(lm.group(1), 16)
                    lname = lm.group(2)
                    if not lname.startswith(".") and laddr not in func_seen:
                        func_seen.add(laddr)
                        func_addrs.append(laddr)
                        func_lines.append(line_no)
                    out_bytes = (text + "\n").encode("utf-8")
                    out_f.write(out_bytes)
                    byte_off += len(out_bytes)
                    continue

                im = INSN_LINE_RE.match(text)
                if im:
                    addr = int(im.group(1), 16)
                    if text_start is None:
                        text_start = addr
                    text_end = addr
                    if insn_count % 128 == 0:
                        addr_chunks.append([addr, line_no, byte_off])
                    insn_count += 1

                    # Track Hexagon VLIW packet start so allocframe inside a multi-insn
                    # packet maps to the true function entry address.
                    if "{" in text:
                        pkt_start_addr = addr
                        pkt_start_line = line_no

                    if ALLOCFRAME_RE.search(text):
                        faddr = pkt_start_addr if pkt_start_addr is not None else addr
                        fline = pkt_start_line if pkt_start_addr is not None else line_no
                        if faddr not in func_seen:
                            func_seen.add(faddr)
                            func_addrs.append(faddr)
                            func_lines.append(fline)

                    if "}" in text:
                        pkt_start_addr = None

                    # Reverse call/jump target map
                    branch_re = HEXAGON_BRANCH_RE if is_hexagon else ARM_BRANCH_RE
                    for bm in branch_re.finditer(text):
                        tgt = bm.group(1).lower().lstrip("0") or "0"
                        lst = callers.get(tgt)
                        if lst is None:
                            callers[tgt] = [line_no]
                        else:
                            lst.append(line_no)

                    text, did_ann = annotate_disasm_line(text, msc_map)
                    if did_ann:
                        annotated_count += 1

                out_bytes = (text + "\n").encode("utf-8")
                out_f.write(out_bytes)
                byte_off += len(out_bytes)
    finally:
        stderr_data = proc.stderr.read()
        rc = proc.wait()

    if rc != 0:
        tmp_asm.unlink(missing_ok=True)
        sys.exit(
            f"ERROR: llvm-objdump exited with code {rc}:\n"
            f"{stderr_data.decode('utf-8', 'replace')}"
        )

    # Ensure func_addrs is sorted (labels + allocframe are already monotonic, verify once)
    if func_addrs and any(func_addrs[i] > func_addrs[i + 1] for i in range(len(func_addrs) - 1)):
        pairs = sorted(zip(func_addrs, func_lines))
        func_addrs = [p[0] for p in pairs]
        func_lines = [p[1] for p in pairs]

    st = elf.stat()
    idx_obj: dict[str, Any] = {
        "version": INDEX_SCHEMA_VERSION,
        "source_path": str(elf.resolve()),
        "source_mtime_ns": st.st_mtime_ns,
        "source_size": st.st_size,
        "e_machine": e_machine,
        "mcpu": eff_mcpu,
        "msc_path": str(msc.resolve()) if msc else "",
        "msc_mtime_ns": msc.stat().st_mtime_ns if (msc and msc.is_file()) else 0,
        "asm_file": asm_path.name,
        "text_start": text_start or 0,
        "text_end": text_end,
        "total_lines": line_no,
        "insn_count": insn_count,
        "annotated_count": annotated_count,
        "addr_chunks": addr_chunks,
        "line_chunks": line_chunks,
        "func_addrs": func_addrs,
        "func_lines": func_lines,
        "callers": callers,
    }

    tmp_asm.replace(asm_path)
    tmp_idx.write_text(json.dumps(idx_obj, separators=(",", ":")), encoding="utf-8")
    tmp_idx.replace(idx_path)
    return asm_path, idx_obj


def find_enclosing_func(idx: dict[str, Any], addr: int) -> tuple[int | None, int | None, int | None]:
    faddrs: list[int] = idx.get("func_addrs", [])
    flines: list[int] = idx.get("func_lines", [])
    if not faddrs:
        return None, None, None
    pos = bisect.bisect_right(faddrs, addr) - 1
    if pos < 0:
        return None, None, None
    next_line = flines[pos + 1] if (pos + 1) < len(flines) else idx.get("total_lines", flines[pos] + 200) + 1
    return faddrs[pos], flines[pos], next_line


def seek_to_line(fp, idx: dict[str, Any], target_line: int) -> int:
    """Seek asm file to <= target_line using sparse line checkpoints. Returns current 1-based line_no."""
    chunks: list[list[int]] = idx.get("line_chunks", [])
    if not chunks or target_line <= 1:
        fp.seek(0)
        return 1
    # chunks are [line_no, byte_off] every 256 lines
    pos = bisect.bisect_right([c[0] for c in chunks], target_line) - 1
    pos = max(0, pos)
    cur_line, off = chunks[pos]
    fp.seek(off)
    while cur_line < target_line:
        if not fp.readline():
            break
        cur_line += 1
    return cur_line


def read_lines_window(asm_path: Path, idx: dict[str, Any], start_line: int, count: int) -> list[tuple[int, str]]:
    start_line = max(1, start_line)
    out: list[tuple[int, str]] = []
    with asm_path.open("rb") as fp:
        cur = seek_to_line(fp, idx, start_line)
        for _ in range(count):
            raw = fp.readline()
            if not raw:
                break
            out.append((cur, raw.decode("utf-8", "replace").rstrip("\r\n")))
            cur += 1
    return out


def seek_to_addr(fp, idx: dict[str, Any], target_addr: int) -> tuple[int, list[tuple[int, str]]]:
    """Seek near target_addr and return (cur_line, buffered_lines_starting_at_or_before_addr)."""
    chunks: list[list[int]] = idx.get("addr_chunks", [])
    if not chunks:
        fp.seek(0)
        cur_line = 1
    else:
        pos = bisect.bisect_right([c[0] for c in chunks], target_addr) - 1
        pos = max(0, pos)
        _, cur_line, off = chunks[pos]
        fp.seek(off)

    ring: list[tuple[int, str]] = []
    while True:
        raw = fp.readline()
        if not raw:
            return cur_line, ring[-4:]
        line = raw.decode("utf-8", "replace").rstrip("\r\n")
        m = INSN_LINE_RE.match(line)
        if m:
            a = int(m.group(1), 16)
            if a >= target_addr:
                # Include preceding packet-start lines if we landed mid-packet
                pre: list[tuple[int, str]] = []
                if "{" not in line:
                    for plno, pline in reversed(ring):
                        pre.append((plno, pline))
                        if "{" in pline:
                            break
                    pre.reverse()
                return cur_line + 1, pre + [(cur_line, line)]
        ring.append((cur_line, line))
        if len(ring) > 8:
            ring.pop(0)
        cur_line += 1


def symbolize_addr(asm_path: Path, idx: dict[str, Any], addr: int) -> str:
    """Symbolize a firmware .text address using nearest function start + nearby MSG anchor."""
    faddr, fline, next_fline = find_enclosing_func(idx, addr)
    if faddr is None or fline is None or next_fline is None:
        return f"0x{addr:08x}"
    delta = addr - faddr
    # Search strictly inside enclosing function [fline, next_fline) for the nearest Data.msc anchor.
    # For large functions, read a bounded window around addr as well as the function prologue.
    func_span = max(1, next_fline - fline)
    candidate_lines: list[tuple[int, str]] = []
    if func_span <= 300:
        candidate_lines = read_lines_window(asm_path, idx, fline, func_span)
    else:
        with asm_path.open("rb") as fp:
            cur_line, initial = seek_to_addr(fp, idx, addr)
        approx_line = initial[0][0] if initial else fline
        win_start = max(fline, approx_line - 60)
        win_end = min(next_fline, approx_line + 60)
        candidate_lines = read_lines_window(asm_path, idx, win_start, max(1, win_end - win_start))
        if win_start > fline:
            candidate_lines = read_lines_window(asm_path, idx, fline, min(80, win_start - fline)) + candidate_lines

    anchor = ""
    best_dist = 1 << 30
    for _, ln in candidate_lines:
        if ";; MSG[" in ln:
            # Prefer real Data.msc log strings (which carry "[ file.c : line ]") over accidental constants
            msg_part = ln.split(";; ", 1)[1].strip()
            m = INSN_LINE_RE.match(ln)
            a = int(m.group(1), 16) if m else faddr
            dist = abs(a - addr)
            if "[" not in msg_part or " : " not in msg_part:
                dist += 0x100000
            if dist < best_dist:
                best_dist = dist
                anchor = msg_part
                if len(anchor) > 96:
                    anchor = anchor[:93] + "..."
    if anchor:
        return f"0x{addr:08x} (fn_0x{faddr:08x}+0x{delta:x}) [{anchor}]"
    return f"0x{addr:08x} (fn_0x{faddr:08x}+0x{delta:x})"


# ------------------------- Subcommand: pack-seg -------------------------

def cmd_pack_seg(args: argparse.Namespace) -> None:
    mdt_path = Path(args.mdt_path).expanduser().resolve()
    if not mdt_path.is_file():
        sys.exit(f"ERROR: MDT file not found: {mdt_path}")
    mdt = mdt_path.read_bytes()
    if len(mdt) < 52 or mdt[:4] != b"\x7fELF":
        sys.exit(f"ERROR: invalid ELF header in MDT: {mdt_path}")
    ei_class = mdt[4]
    ei_data = mdt[5]
    if ei_class != 1 or ei_data != 1:
        sys.exit(f"ERROR: unsupported MDT ELF class={ei_class} data={ei_data} (expected ELF32 LE)")

    (
        e_type,
        e_machine,
        e_version,
        _e_entry,
        e_phoff,
        _e_shoff,
        e_flags,
        _e_ehsize,
        e_phentsize,
        e_phnum,
        _e_shentsize,
        _e_shnum,
        _e_shstrndx,
    ) = struct.unpack_from("<HHIIIIIHHHHHH", mdt, 16)

    seg_idx = args.seg_idx
    if seg_idx < 0 or seg_idx >= e_phnum:
        sys.exit(f"ERROR: seg_idx {seg_idx} out of range (0..{e_phnum - 1})")

    ph_off = e_phoff + seg_idx * e_phentsize
    p_type, _p_off, p_vaddr, _p_paddr, p_filesz, p_memsz, p_flags, p_align = struct.unpack_from(
        "<IIIIIIII", mdt, ph_off
    )

    if args.seg_file:
        seg_path = Path(args.seg_file).expanduser().resolve()
    else:
        seg_path = mdt_path.with_suffix(f".b{seg_idx:02d}")
    if not seg_path.is_file():
        sys.exit(f"ERROR: segment payload not found: {seg_path}")

    seg_data = seg_path.read_bytes()
    if p_filesz and len(seg_data) != p_filesz:
        print(
            f"NOTE: {seg_path.name} size ({len(seg_data)}) != PH[{seg_idx}].p_filesz ({p_filesz}); using actual file size",
            file=sys.stderr,
        )

    out_flags = e_flags
    if args.flags is not None:
        out_flags = int(args.flags, 0)
    elif e_machine == 164 and (e_flags & 0xFF00):
        # Qualcomm MDT uses extended Hexagon flags (e.g. 0x8071); normalize to v67/v68-compatible 0x67
        # so llvm-objdump --mcpu=hexagonv68 loads it cleanly.
        out_flags = 0x67

    data_off = 0x1000
    shstrtab = b"\x00.text\x00.shstrtab\x00"
    shstr_off = data_off + len(seg_data)
    shoff = (shstr_off + len(shstrtab) + 3) & ~3

    # ELF32 header (52 bytes)
    e_ident = b"\x7fELF\x01\x01\x01" + b"\x00" * 9
    ehdr = e_ident + struct.pack(
        "<HHIIIIIHHHHHH",
        2,              # ET_EXEC
        e_machine,
        e_version or 1,
        p_vaddr,        # e_entry
        52,             # e_phoff
        shoff,          # e_shoff
        out_flags,
        52,             # e_ehsize
        32,             # e_phentsize
        1,              # e_phnum
        40,             # e_shentsize
        3,              # e_shnum
        2,              # e_shstrndx
    )

    # Program header (32 bytes): PT_LOAD
    phdr = struct.pack(
        "<IIIIIIII",
        1,                              # PT_LOAD
        data_off,                       # p_offset
        p_vaddr,                        # p_vaddr
        p_vaddr,                        # p_paddr
        len(seg_data),                  # p_filesz
        max(len(seg_data), p_memsz),    # p_memsz
        (p_flags & 0x7) or 0x7,         # PF_R|PF_W|PF_X
        p_align if p_align else 0x1000,
    )

    # Section headers (3 * 40 bytes): NULL, .text, .shstrtab
    sh_null = struct.pack("<IIIIIIIIII", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)
    sh_text = struct.pack(
        "<IIIIIIIIII",
        1,              # sh_name -> ".text"
        1,              # SHT_PROGBITS
        6,              # SHF_ALLOC | SHF_EXECINSTR
        p_vaddr,        # sh_addr
        data_off,       # sh_offset
        len(seg_data),  # sh_size
        0, 0, 4, 0,
    )
    sh_str = struct.pack(
        "<IIIIIIIIII",
        7,              # sh_name -> ".shstrtab"
        3,              # SHT_STRTAB
        0,
        0,
        shstr_off,
        len(shstrtab),
        0, 0, 1, 0,
    )

    out_path = Path(args.out).expanduser().resolve()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with out_path.open("wb") as f:
        f.write(ehdr)
        f.write(phdr)
        f.write(b"\x00" * (data_off - len(ehdr) - len(phdr)))
        f.write(seg_data)
        f.write(shstrtab)
        pad = shoff - (shstr_off + len(shstrtab))
        if pad > 0:
            f.write(b"\x00" * pad)
        f.write(sh_null + sh_text + sh_str)

    print(
        f"OK: packed {seg_path.name} (seg {seg_idx}, type={p_type}, vaddr=0x{p_vaddr:08x}, "
        f"{len(seg_data)} B, e_machine={e_machine}, flags=0x{out_flags:x}) -> {out_path}"
    )


# ------------------------- Subcommand: index -------------------------

def cmd_index(args: argparse.Namespace) -> None:
    elf = resolve_elf(args.elf)
    msc = resolve_msc(args.msc, required=False)
    cache_dir = resolve_cache_dir(args.cache_dir)
    asm_path, idx = ensure_index(
        elf, cache_dir=cache_dir, mcpu=args.mcpu, msc=msc, force=args.force
    )
    sz_mb = asm_path.stat().st_size / (1024 * 1024)
    idx_path = asm_path.with_suffix(".idx.json")
    idx_mb = idx_path.stat().st_size / (1024 * 1024)
    print(
        f"OK: {elf.name} indexed ({idx['insn_count']} insns, {len(idx['func_addrs'])} funcs, "
        f"{len(idx['callers'])} call targets, {idx['annotated_count']} MSG annotations; "
        f"asm={sz_mb:.1f} MiB, idx={idx_mb:.1f} MiB @ {asm_path})"
    )


# ------------------------- Subcommand: show -------------------------

def cmd_show(args: argparse.Namespace) -> None:
    elf = resolve_elf(args.elf)
    msc = resolve_msc(args.msc, required=False)
    cache_dir = resolve_cache_dir(args.cache_dir)
    asm_path, idx = ensure_index(elf, cache_dir=cache_dir, mcpu=args.mcpu, msc=msc)

    start_addr = parse_addr(args.start_addr)
    end_addr = parse_addr(args.end_addr) if args.end_addr else None

    faddr, fline, _ = find_enclosing_func(idx, start_addr)
    if faddr is not None:
        print(f";; Enclosing function start: 0x{faddr:08x} (line {fline}, offset +0x{start_addr - faddr:x})")

    with asm_path.open("rb") as fp:
        cur_line, initial = seek_to_addr(fp, idx, start_addr)
        emitted = 0
        for _, line in initial:
            if end_addr is not None:
                m = INSN_LINE_RE.match(line)
                if m and int(m.group(1), 16) > end_addr:
                    return
            print(line)
            emitted += 1
            if end_addr is None and emitted >= args.lines:
                return

        while True:
            raw = fp.readline()
            if not raw:
                break
            line = raw.decode("utf-8", "replace").rstrip("\r\n")
            if end_addr is not None:
                m = INSN_LINE_RE.match(line)
                if m and int(m.group(1), 16) > end_addr:
                    break
                print(line)
                emitted += 1
            else:
                print(line)
                emitted += 1
                if emitted >= args.lines:
                    break


# ------------------------- Subcommand: callers -------------------------

def cmd_callers(args: argparse.Namespace) -> None:
    elf = resolve_elf(args.elf)
    msc = resolve_msc(args.msc, required=False)
    cache_dir = resolve_cache_dir(args.cache_dir)
    asm_path, idx = ensure_index(elf, cache_dir=cache_dir, mcpu=args.mcpu, msc=msc)

    target = parse_addr(args.addr)
    key = f"{target:x}"
    hits: list[int] = idx.get("callers", {}).get(key, [])
    if not hits:
        print(f"No callers/jumps found targeting 0x{target:08x}")
        return

    print(f"Found {len(hits)} call/jump site(s) targeting 0x{target:08x} (showing up to {args.limit}):")
    ctx = max(0, args.context)
    for i, lno in enumerate(hits[: args.limit], 1):
        window = read_lines_window(asm_path, idx, max(1, lno - ctx), 2 * ctx + 1)
        site_addr = None
        for wlno, wline in window:
            if wlno == lno:
                m = INSN_LINE_RE.match(wline)
                if m:
                    site_addr = int(m.group(1), 16)
                break
        fn_str = ""
        if site_addr is not None:
            faddr, _, _ = find_enclosing_func(idx, site_addr)
            if faddr is not None:
                fn_str = f" in fn_0x{faddr:08x}+0x{site_addr - faddr:x}"
        print(f"\n--- Caller #{i} (line {lno}{fn_str}) ---")
        for wlno, wline in window:
            mark = ">>" if wlno == lno else "  "
            print(f"{mark} {wline}")
    if len(hits) > args.limit:
        print(f"\n... ({len(hits) - args.limit} more callers; pass --limit N)")


# ------------------------- Subcommand: grep -------------------------

def cmd_grep(args: argparse.Namespace) -> None:
    elf = resolve_elf(args.elf)
    msc = resolve_msc(args.msc, required=False)
    cache_dir = resolve_cache_dir(args.cache_dir)
    asm_path, idx = ensure_index(elf, cache_dir=cache_dir, mcpu=args.mcpu, msc=msc)

    flags = re.IGNORECASE if args.ignore_case else 0
    rx = re.compile(args.regex, flags)
    shown = 0
    with asm_path.open("r", encoding="utf-8", errors="replace") as fp:
        for lno, raw in enumerate(fp, 1):
            if rx.search(raw):
                line = raw.rstrip("\r\n")
                m = INSN_LINE_RE.match(line)
                prefix = ""
                if m:
                    a = int(m.group(1), 16)
                    faddr, _, _ = find_enclosing_func(idx, a)
                    if faddr is not None:
                        prefix = f"[fn_0x{faddr:08x}+0x{a - faddr:x}] "
                print(f"{prefix}{line}")
                shown += 1
                if shown >= args.limit:
                    print(f"... (hit --limit {args.limit})")
                    break
    if shown == 0:
        print(f"No matches for /{args.regex}/ in {elf.name}")


# ------------------------- Subcommand: msc -------------------------

def cmd_msc(args: argparse.Namespace) -> None:
    msc_path = resolve_msc(args.msc, required=True)
    entries = load_msc(msc_path)
    q = args.query.strip()

    num: int | None = None
    try:
        if q.lower().startswith("0x"):
            num = int(q, 16)
        elif q.isdigit():
            num = int(q, 10)
    except ValueError:
        num = None

    if num is not None:
        if num in entries:
            types, fmt = entries[num]
            print(f"id={num} (0x{num:x}, shifted=0x{num << 4:x}) types='{types}' | {fmt}")
            return
        if (num & 0xF) == 0 and (num >> 4) in entries:
            mid = num >> 4
            types, fmt = entries[mid]
            print(
                f"id={mid} (0x{mid:x}, from shifted 0x{num:x}) types='{types}' | {fmt}"
            )
            return
        print(f"Data.msc: ID {q} not found")
        return

    rx = re.compile(q, re.IGNORECASE)
    matches = []
    for mid in sorted(entries):
        types, fmt = entries[mid]
        if rx.search(fmt):
            matches.append((mid, types, fmt))
    for mid, types, fmt in matches[: args.limit]:
        print(f"id={mid:5d} (0x{mid << 4:05x}) [{types:8s}] | {fmt}")
    if not matches:
        print(f"Data.msc: no matches for /{q}/")
    elif len(matches) > args.limit:
        print(f"... ({len(matches) - args.limit} more matches; pass --limit N)")


# ------------------------- Subcommand: decode -------------------------

def _to_s32(v: int) -> int:
    v &= 0xFFFFFFFF
    return v - 0x100000000 if v >= 0x80000000 else v


def render_msc_format(fmt: str, arg_vals: list[int]) -> str:
    """Safely render a Data.msc C-style printf format string using parsed integer arguments."""
    idx = 0

    def repl(m: re.Match[str]) -> str:
        nonlocal idx
        spec = m.group(1)
        if spec == "%":
            return "%"
        if idx >= len(arg_vals):
            return m.group(0)
        val = arg_vals[idx]
        idx += 1

        conv = spec[-1]
        # Strip C length modifiers (ll, l, hh, h, z, j, t) for Python formatting
        core = re.sub(r"(?:ll|l|hh|h|z|j|t)(?=[diuoxXpfeEgGaAcspn]$)", "", spec)
        try:
            if conv in ("d", "i"):
                sval = _to_s32(val)
                return format(sval, core[:-1] + "d")
            if conv == "u":
                return format(val & 0xFFFFFFFF, core[:-1] + "d")
            if conv in ("x", "X"):
                return format(val & 0xFFFFFFFF, core)
            if conv == "p":
                return f"0x{val & 0xFFFFFFFF:08x}"
            if conv == "c":
                ch = val & 0xFF
                return chr(ch) if 32 <= ch < 127 else f"\\x{ch:02x}"
            if conv == "s":
                return f"0x{val & 0xFFFFFFFF:x}"
            return f"0x{val & 0xFFFFFFFF:x}"
        except Exception:
            return f"0x{val & 0xFFFFFFFF:x}"

    rendered = PRINTF_SPEC_RE.sub(repl, fmt)
    if idx < len(arg_vals):
        extra = " ".join(f"0x{v:x}" for v in arg_vals[idx:])
        rendered += f" [extra: {extra}]"
    return rendered


def parse_hex_args(rest: str) -> tuple[list[int], list[str]]:
    vals: list[int] = []
    bad: list[str] = []
    for tok in rest.strip().split():
        if HEX_TOKEN_RE.match(tok):
            try:
                vals.append(int(tok, 16))
                continue
            except ValueError:
                pass
        bad.append(tok)
    return vals, bad


def extract_smem_stack_words(smem_text: str, text_lo: int, text_hi: int) -> list[int]:
    """Extract 32-bit hex words in StackDump falling inside firmware .text range."""
    m = re.search(r"StackDump from:0x[0-9a-fA-F]+\s+to:0x[0-9a-fA-F]+:([0-9a-fA-F]+)", smem_text)
    if not m:
        return []
    blob = m.group(1)
    words: list[int] = []
    seen: set[int] = set()
    for off in range(0, len(blob) - 7, 8):
        try:
            w = int(blob[off : off + 8], 16)
        except ValueError:
            continue
        if text_lo <= w < text_hi and (w & 0x3) == 0 and w not in seen:
            seen.add(w)
            words.append(w)
    return words


def cmd_decode(args: argparse.Namespace) -> None:
    log_path = Path(args.log_path).expanduser().resolve()
    if not log_path.is_file():
        sys.exit(f"ERROR: log file not found: {log_path}")

    msc_path = resolve_msc(args.msc, required=False)
    msc_map = load_msc(msc_path)
    cache_dir = resolve_cache_dir(args.cache_dir)

    raw_lines = log_path.read_text(encoding="utf-8", errors="replace").splitlines()

    decoded_out: list[str] = []
    pkt_num = 0
    fw_total = 0
    fw_bad_tokens = 0
    fw_unknown_ids = 0

    cmds: list[str] = []
    scan_events: list[str] = []
    scan_tables: list[str] = []
    ap_rows: list[str] = []
    pdev_base: list[str] = []
    pdev_tx: list[str] = []
    pdev_rx: list[str] = []
    rx_stats: list[str] = []
    wifi_states: list[str] = []
    wifi_temps: list[str] = []
    crash_reasons: list[str] = []
    panics: list[str] = []
    highlights: list[tuple[int, str]] = []
    highlights_seen: set[str] = set()
    highlight_id_counts: dict[int, int] = {}

    in_smem_611 = False
    smem_chunks: list[str] = []

    for raw in raw_lines:
        # Handle SMEM item 611 continuation lines
        if SMEM_611_START_RE.search(raw):
            in_smem_611 = True
            decoded_out.append(f">>> {raw.strip()} <<<")
            continue
        if in_smem_611:
            pm = SMEM_611_PIPE_RE.search(raw)
            if pm:
                smem_chunks.append(pm.group(1))
                continue
            else:
                in_smem_611 = False

        if PANIC_RE.search(raw) and "gPanicBase" not in raw and "panic_info" not in raw:
            panics.append(raw.strip())
            decoded_out.append(f"!!! PANIC: {raw.strip()}")

        for rx, bucket in (
            (WIFI_CMD_RE, cmds),
            (SCAN_EVT_RE, scan_events),
            (SCAN_TABLE_RE, scan_tables),
            (PDEV_BASE_RE, pdev_base),
            (PDEV_TX_RE, pdev_tx),
            (PDEV_RX_RE, pdev_rx),
            (RX_STATS_RE, rx_stats),
            (WIFI_STATE_RE, wifi_states),
            (WIFI_TEMP_RE, wifi_temps),
            (CRASH_REASON_RE, crash_reasons),
        ):
            m = rx.search(raw)
            if m:
                s = m.group(1).strip()
                bucket.append(s)
                decoded_out.append(f">>> {s} <<<")

        am = AP_ROW_RE.search(raw)
        if am:
            s = am.group(1).strip()
            ap_rows.append(s)
            decoded_out.append(f"  {s}")

        dm = DIAG_HDR_RE.search(raw)
        if dm:
            pkt_num += 1
            hdr = dm.group(1).strip()
            if not args.filter_only:
                decoded_out.append(f"\n=== PKT #{pkt_num}: {hdr} ===")
            continue

        fm = FW_REC_RE.search(raw)
        if fm:
            fw_total += 1
            rec_idx = int(fm.group(1))
            dt = int(fm.group(2))
            mid = int(fm.group(3))
            rest = fm.group(5)
            arg_vals, bad = parse_hex_args(rest)
            if bad:
                fw_bad_tokens += len(bad)

            entry = msc_map.get(mid)
            if entry is not None:
                _, fmt = entry
                msg = render_msc_format(fmt, arg_vals)
            else:
                fw_unknown_ids += 1
                args_str = " ".join(f"0x{v:x}" for v in arg_vals)
                msg = f"<unknown id={mid}> args=[{args_str}]"

            if bad:
                msg += f" [skipped bad tokens: {' '.join(bad)}]"

            line_str = f"  [{pkt_num:02d}.{rec_idx:02d}] +{dt:7d} id={mid:5d} | {msg}"
            is_noisy = mid in NOISY_FW_IDS
            is_signal = (not is_noisy) and (bool(HIGH_SIGNAL_RE.search(msg)) or mid not in NOISY_FW_IDS)

            if not args.filter_only or not is_noisy:
                decoded_out.append(line_str)

            if (not is_noisy) and HIGH_SIGNAL_RE.search(msg):
                highlight_id_counts[mid] = highlight_id_counts.get(mid, 0) + 1
                dedup_key = f"{mid}:{msg[:80]}"
                if dedup_key not in highlights_seen and highlight_id_counts[mid] <= 2:
                    highlights_seen.add(dedup_key)
                    highlights.append((mid, f"[{pkt_num:02d}.{rec_idx:02d}] id={mid} {msg}"))
            continue

    # Parse SMEM item 611 + symbolize crash/stack addresses if ELF cache available
    smem_text = "".join(smem_chunks)
    assert_addrs: list[int] = []
    smem_regs: dict[str, str] = {}
    if smem_text:
        for am in re.finditer(r"Asserted in:(0x[0-9a-fA-F]+):(0x[0-9a-fA-F]+)", smem_text):
            for g in (am.group(1), am.group(2)):
                v = int(g, 16)
                if v not in assert_addrs:
                    assert_addrs.append(v)
        for rk in ("PC", "LR", "SP", "FP", "SSR", "BADVA"):
            rm = re.search(rf"\b{rk}=(0x[0-9a-fA-F]+)", smem_text)
            if rm:
                smem_regs[rk] = rm.group(1)
    for cr in crash_reasons:
        for am in re.finditer(r"0x([0-9a-fA-F]{8})", cr):
            v = int(am.group(1), 16)
            if 0xC0002000 <= v < 0xC0640000 and v not in assert_addrs:
                assert_addrs.append(v)

    stack_words = extract_smem_stack_words(smem_text, 0xC0002000, 0xC0640000)

    # Load ELF cache for symbolization if crash/stack addresses exist or --elf explicitly passed
    sym_asm: Path | None = None
    sym_idx: dict[str, Any] | None = None
    if assert_addrs or stack_words or args.elf:
        elf_candidate: Path | None = None
        if args.elf:
            elf_candidate = resolve_elf(args.elf)
        else:
            for root in _candidate_roots():
                c = root / DEFAULT_ELF_REL
                if c.is_file():
                    elf_candidate = c.resolve()
                    break
        if elf_candidate is not None:
            try:
                sym_asm, sym_idx = ensure_index(
                    elf_candidate, cache_dir=cache_dir, mcpu=args.mcpu, msc=msc_path
                )
            except SystemExit:
                sym_asm, sym_idx = None, None

    symbolized_asserts: list[str] = []
    symbolized_stack: list[str] = []
    if sym_asm and sym_idx:
        for a in assert_addrs:
            symbolized_asserts.append(symbolize_addr(sym_asm, sym_idx, a))
        for w in stack_words:
            symbolized_stack.append(symbolize_addr(sym_asm, sym_idx, w))
    else:
        symbolized_asserts = [f"0x{a:08x}" for a in assert_addrs]
        symbolized_stack = [f"0x{w:08x}" for w in stack_words]

    if smem_text or symbolized_asserts or symbolized_stack:
        decoded_out.append("\n=== SMEM Item 611 Crash & Stack Symbolization ===")
        if smem_regs:
            decoded_out.append(
                "  Regs: " + " ".join(f"{k}={v}" for k, v in smem_regs.items())
            )
        if symbolized_asserts:
            decoded_out.append("  Asserted / Crash PCs:")
            for s in symbolized_asserts:
                decoded_out.append(f"    {s}")
        if symbolized_stack:
            decoded_out.append(f"  Stack .text frames ({len(symbolized_stack)}):")
            for s in symbolized_stack:
                decoded_out.append(f"    {s}")

    decoded_text = "\n".join(decoded_out) + ("\n" if decoded_out else "")
    if args.out:
        out_p = Path(args.out).expanduser().resolve()
        out_p.parent.mkdir(parents=True, exist_ok=True)
        out_p.write_text(decoded_text, encoding="utf-8")
        print(
            f"OK: decoded {fw_total} FW diag records ({pkt_num} pkts, {fw_bad_tokens} bad tokens skipped) -> {out_p}"
        )
    elif not args.summary_out:
        sys.stdout.write(decoded_text)

    if args.summary_out:
        md_lines = _build_summary_md(
            log_path=log_path,
            raw_line_count=len(raw_lines),
            pkt_num=pkt_num,
            fw_total=fw_total,
            fw_bad_tokens=fw_bad_tokens,
            fw_unknown_ids=fw_unknown_ids,
            cmds=cmds,
            scan_events=scan_events,
            scan_tables=scan_tables,
            ap_rows=ap_rows,
            pdev_base=pdev_base,
            pdev_tx=pdev_tx,
            pdev_rx=pdev_rx,
            rx_stats=rx_stats,
            wifi_states=wifi_states,
            wifi_temps=wifi_temps,
            crash_reasons=crash_reasons,
            panics=panics,
            smem_regs=smem_regs,
            symbolized_asserts=symbolized_asserts,
            symbolized_stack=symbolized_stack,
            highlights=highlights,
            highlight_id_counts=highlight_id_counts,
        )
        sum_p = Path(args.summary_out).expanduser().resolve()
        sum_p.parent.mkdir(parents=True, exist_ok=True)
        sum_p.write_text("\n".join(md_lines) + "\n", encoding="utf-8")
        print(f"OK: wrote {len(md_lines)}-line summary -> {sum_p}")


def _build_summary_md(
    *,
    log_path: Path,
    raw_line_count: int,
    pkt_num: int,
    fw_total: int,
    fw_bad_tokens: int,
    fw_unknown_ids: int,
    cmds: list[str],
    scan_events: list[str],
    scan_tables: list[str],
    ap_rows: list[str],
    pdev_base: list[str],
    pdev_tx: list[str],
    pdev_rx: list[str],
    rx_stats: list[str],
    wifi_states: list[str],
    wifi_temps: list[str],
    crash_reasons: list[str],
    panics: list[str],
    smem_regs: dict[str, str],
    symbolized_asserts: list[str],
    symbolized_stack: list[str],
    highlights: list[tuple[int, str]],
    highlight_id_counts: dict[int, int],
) -> list[str]:
    """Build a crisp <= 80-line Markdown summary for direct agent consumption."""
    max_lines = 80
    lines: list[str] = [
        f"# FW / Serial Log Summary: `{log_path.name}`",
        "",
        "## Key Metrics",
        f"- Raw lines: {raw_line_count} | WMI DIAG pkts: {pkt_num} | FW records: {fw_total} (bad tokens skipped: {fw_bad_tokens}, unk IDs: {fw_unknown_ids})",
        f"- Commands: {', '.join(c.replace('[wifi] cmd: ', '') for c in cmds[:12]) or '(none)'}",
        f"- Crashes: {len(crash_reasons)} WPSS crash(es), {len(panics)} kernel PANIC line(s) | Scan events: {len(scan_events)} | AP rows: {len(ap_rows)}",
    ]
    if wifi_states:
        lines.append(f"- Final state: `{wifi_states[-1]}`")
    if wifi_temps:
        lines.append(f"- Temp: `{wifi_temps[-1]}`")

    lines.extend(["", "## Scan / PDEV Stats"])
    for st in scan_tables[-3:]:
        lines.append(f"- `{st}`")
    for row in ap_rows[:6]:
        lines.append(f"  - `{row}`")
    for se in scan_events[-6:]:
        lines.append(f"- `{se}`")
    for pb in pdev_base[-2:]:
        lines.append(f"- `{pb}`")
    for pt in pdev_tx[-2:]:
        lines.append(f"- `{pt}`")
    for pr in pdev_rx[-2:]:
        lines.append(f"- `{pr}`")
    if rx_stats:
        lines.append(f"- `{rx_stats[-1]}`")
    if len(lines) > 2 and lines[-1] == "## Scan / PDEV Stats":
        lines.append("- (no scan/PDEV lines captured)")

    lines.extend(["", "## Crash / SMEM Stack"])
    if not crash_reasons and not panics and not symbolized_stack:
        lines.append("- Clean (no WPSS crash or kernel PANIC detected)")
    else:
        for cr in crash_reasons[:3]:
            lines.append(f"- `{cr}`")
        for p in panics[:3]:
            lines.append(f"- PANIC: `{p[:140]}`")
        if smem_regs:
            lines.append("- Regs: " + ", ".join(f"`{k}={v}`" for k, v in smem_regs.items()))
        for sa in symbolized_asserts[:4]:
            lines.append(f"- Assert: `{sa}`")
        for sf in symbolized_stack[:10]:
            lines.append(f"- Stack: `{sf}`")

    lines.extend(["", "## Key Filtered FW Diag Highlights"])
    budget = max(0, max_lines - len(lines) - 1)
    if not highlights:
        lines.append("- (no filtered FW diag highlights)")
    else:
        shown_ids: set[int] = set()
        for mid, h in highlights[:budget]:
            cnt = highlight_id_counts.get(mid, 1)
            suffix = f" (x{cnt} total)" if cnt > 2 and mid not in shown_ids else ""
            shown_ids.add(mid)
            max_body = 150 - len(suffix)
            if len(h) > max_body:
                h = h[: max_body - 3] + "..."
            lines.append(f"- `{h}{suffix}`")
        if len(highlights) > budget and len(lines) < max_lines:
            lines.append(f"- ... ({len(highlights) - budget} additional highlights omitted)")

    return lines[:max_lines]


# ------------------------- Subcommand: status -------------------------

def cmd_status(args: argparse.Namespace) -> None:
    cache_dir = resolve_cache_dir(args.cache_dir)
    print(f"FW cache dir: {cache_dir}")
    if not cache_dir.is_dir():
        print("  (empty — not created yet)")
        return
    idxs = sorted(cache_dir.glob("*.idx.json"))
    if not idxs:
        print("  (no cached firmware indexes)")
        return
    for idx_p in idxs:
        try:
            idx = json.loads(idx_p.read_text(encoding="utf-8"))
        except Exception as e:
            print(f"  {idx_p.name}: unreadable ({e})")
            continue
        asm_p = cache_dir / idx.get("asm_file", "")
        asm_mb = asm_p.stat().st_size / (1024 * 1024) if asm_p.is_file() else 0.0
        idx_mb = idx_p.stat().st_size / (1024 * 1024)
        print(
            f"  - {Path(idx.get('source_path', '?')).name} "
            f"[mcpu={idx.get('mcpu') or 'default'}] "
            f"insns={idx.get('insn_count', 0)} funcs={len(idx.get('func_addrs', []))} "
            f"call_tgts={len(idx.get('callers', {}))} msgs={idx.get('annotated_count', 0)} "
            f"asm={asm_mb:.1f}MiB idx={idx_mb:.1f}MiB"
        )


# ------------------------- CLI Entrypoint -------------------------

def _add_common_cache_args(p: argparse.ArgumentParser, with_elf: bool = True, with_msc: bool = True) -> None:
    p.add_argument("--cache-dir", default=None, help="Override cache directory (default: capture/.fw_cache)")
    if with_elf:
        p.add_argument("--elf", default=None, help="Firmware ELF path (default: capture/groundtruth/wpss-fw/wpss_seg06.elf)")
        p.add_argument("--mcpu", default=None, help="Target CPU for llvm-objdump (default: hexagonv68 for Hexagon ELFs)")
    if with_msc:
        p.add_argument("--msc", default=None, help="Data.msc path (default: capture/groundtruth/wifi/Data.msc)")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cache-dir", dest="top_cache_dir", default=None, help="Override cache directory")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_pack = sub.add_parser("pack-seg", help="Wrap a Qualcomm split-firmware segment (.bXX) using .mdt into a loadable ELF")
    p_pack.add_argument("mdt_path", help="Path to Qualcomm .mdt file (e.g. wpss.mdt)")
    p_pack.add_argument("seg_idx", type=int, help="Program header segment index (e.g. 6 for wpss.b06)")
    p_pack.add_argument("--out", required=True, help="Output ELF path")
    p_pack.add_argument("--seg-file", default=None, help="Explicit segment file (default: <mdt_stem>.b<idx:02d>)")
    p_pack.add_argument("--flags", default=None, help="Override ELF e_flags (hex or dec)")
    p_pack.set_defaults(fn=cmd_pack_seg)

    p_idx = sub.add_parser("index", help="Disassemble firmware ELF once, annotate Data.msc IDs, and build lookup indexes")
    p_idx.add_argument("elf", nargs="?", default=None, help="Firmware ELF path (optional; defaults to wpss_seg06.elf)")
    p_idx.add_argument("--mcpu", default=None, help="Target CPU for llvm-objdump (default: hexagonv68 for Hexagon)")
    p_idx.add_argument("--msc", default=None, help="Data.msc path (default: capture/groundtruth/wifi/Data.msc)")
    p_idx.add_argument("--cache-dir", default=None, help="Override cache directory")
    p_idx.add_argument("--force", action="store_true", help="Rebuild cache even if already up to date")
    p_idx.set_defaults(fn=cmd_index)

    p_show = sub.add_parser("show", help="Fast slice lookup from cached annotated disassembly")
    p_show.add_argument("start_addr", help="Start address (hex, e.g. 0xc025890c)")
    p_show.add_argument("end_addr", nargs="?", default=None, help="Optional inclusive end address (hex)")
    p_show.add_argument("--lines", type=int, default=60, help="Lines to print if end_addr omitted (default 60)")
    _add_common_cache_args(p_show)
    p_show.set_defaults(fn=cmd_show)

    p_call = sub.add_parser("callers", help="Instant reverse lookup of all call/jump sites targeting <addr>")
    p_call.add_argument("addr", help="Target address (hex, e.g. 0xc023700c)")
    p_call.add_argument("--context", type=int, default=2, help="Lines of context before/after each call site (default 2)")
    p_call.add_argument("--limit", type=int, default=50, help="Maximum call sites to show (default 50)")
    _add_common_cache_args(p_call)
    p_call.set_defaults(fn=cmd_callers)

    p_grep = sub.add_parser("grep", help="Fast regex search across cached annotated disassembly & MSG annotations")
    p_grep.add_argument("regex", help="Regular expression to match")
    p_grep.add_argument("--limit", type=int, default=60, help="Maximum matching lines (default 60)")
    p_grep.add_argument("-i", "--ignore-case", action="store_true", help="Case-insensitive search")
    _add_common_cache_args(p_grep)
    p_grep.set_defaults(fn=cmd_grep)

    p_msc = sub.add_parser("msc", help="Search Data.msc by numeric ID (dec/hex) or case-insensitive regex")
    p_msc.add_argument("query", help="Numeric message ID (e.g. 6727 or 0x1a47) or regex")
    p_msc.add_argument("--msc", default=None, help="Data.msc path")
    p_msc.add_argument("--limit", type=int, default=50, help="Maximum matches for regex query (default 50)")
    p_msc.set_defaults(fn=cmd_msc)

    p_dec = sub.add_parser("decode", help="Decode WMI DIAG_EVENT / Data.msc logs and symbolize SMEM crash stacks")
    p_dec.add_argument("log_path", help="Serial log file path")
    p_dec.add_argument("--out", default=None, help="Write full decoded log to this path")
    p_dec.add_argument("--summary-out", default=None, help="Write <=80-line Markdown summary to this path")
    p_dec.add_argument("--filter-only", action="store_true", help="Filter out high-frequency noisy coex/PM diag IDs")
    _add_common_cache_args(p_dec)
    p_dec.set_defaults(fn=cmd_decode)

    p_st = sub.add_parser("status", help="List cached firmware indexes and sizes")
    p_st.add_argument("--cache-dir", default=None, help="Override cache directory")
    p_st.set_defaults(fn=cmd_status)

    args = ap.parse_args()
    if getattr(args, "cache_dir", None) is None and args.top_cache_dir is not None:
        args.cache_dir = args.top_cache_dir
    args.fn(args)


if __name__ == "__main__":
    main()
