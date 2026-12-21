#!/usr/bin/env python3
"""Host-side macOS USB-C CDC-ACM serial console reader for OPPO Pad Mini (OPD2515).

Watches for /dev/cu.usbmodem* (VID 0x1209 PID 0x0001, serial OPD2515), opens it at
115200 8N1 raw mode with DTR asserted, streams kernel logs to stdout + a log file,
and optionally sends a monitor command (help, status, replay, reboot).

Zero external dependencies (Python stdlib only).
"""
from __future__ import annotations

import argparse
from dataclasses import dataclass, field
import glob
import os
import re
import select
import sys
import termios
import time
import tty
from pathlib import Path
from typing import Iterable

sys.path.insert(0, str(Path(__file__).resolve().parent))
try:
    from device_lease import DeviceLease, LeaseBusyError, LeaseStrengthError, EXIT_BUSY
except ImportError:
    DeviceLease = None  # type: ignore[assignment]
    LeaseBusyError = RuntimeError  # type: ignore[assignment]
    LeaseStrengthError = RuntimeError  # type: ignore[assignment]
    EXIT_BUSY = 75


# ASCII -> (HID modifier byte, HID usage byte) for US ANSI keyboard.
_SHIFT = 0x02
_ASCII_TO_HID: dict[str, tuple[int, int]] = {
    "\r": (0, 0x28), "\n": (0, 0x28), "\t": (0, 0x2b), " ": (0, 0x2c),
    "\x7f": (0, 0x2a), "\x08": (0, 0x2a),
    "-": (0, 0x2d), "_": (_SHIFT, 0x2d),
    "=": (0, 0x2e), "+": (_SHIFT, 0x2e),
    "[": (0, 0x2f), "{": (_SHIFT, 0x2f),
    "]": (0, 0x30), "}": (_SHIFT, 0x30),
    "\\": (0, 0x31), "|": (_SHIFT, 0x31),
    ";": (0, 0x33), ":": (_SHIFT, 0x33),
    "'": (0, 0x34), "\"": (_SHIFT, 0x34),
    "`": (0, 0x35), "~": (_SHIFT, 0x35),
    ",": (0, 0x36), "<": (_SHIFT, 0x36),
    ".": (0, 0x37), ">": (_SHIFT, 0x37),
    "/": (0, 0x38), "?": (_SHIFT, 0x38),
    "!": (_SHIFT, 0x1e), "@": (_SHIFT, 0x1f), "#": (_SHIFT, 0x20),
    "$": (_SHIFT, 0x21), "%": (_SHIFT, 0x22), "^": (_SHIFT, 0x23),
    "&": (_SHIFT, 0x24), "*": (_SHIFT, 0x25), "(": (_SHIFT, 0x26),
    ")": (_SHIFT, 0x27),
}
for _i in range(26):
    _ASCII_TO_HID[chr(ord("a") + _i)] = (0, 0x04 + _i)
    _ASCII_TO_HID[chr(ord("A") + _i)] = (_SHIFT, 0x04 + _i)
for _i in range(9):
    _ASCII_TO_HID[chr(ord("1") + _i)] = (0, 0x1e + _i)
_ASCII_TO_HID["0"] = (0, 0x27)

_CSI_TO_HID: dict[bytes, tuple[int, int]] = {
    b"[A": (0, 0x52),   # Up
    b"[B": (0, 0x51),   # Down
    b"[C": (0, 0x4f),   # Right
    b"[D": (0, 0x50),   # Left
    b"[H": (0, 0x4a),   # Home
    b"[F": (0, 0x4d),   # End
    b"[3~": (0, 0x4c),  # Delete
    b"[5~": (0, 0x4b),  # PageUp
    b"[6~": (0, 0x4e),  # PageDown
    b"[Z": (_SHIFT, 0x2b),  # Shift+Tab
}


def send_hid_raw(fd: int, mods: int, usage: int) -> None:
    os.write(fd, f"kbd raw {mods:02x} {usage:02x}\n".encode("ascii"))


def run_kbd_passthrough(fd: int, log_f, port: str) -> int:
    """Interactive raw-terminal Mac keyboard passthrough over USB-C serial."""
    stdin_fd = sys.stdin.fileno()
    old_tty = termios.tcgetattr(stdin_fd)
    total = 0
    prefix = False
    esc_buf = b""
    esc_deadline = 0.0
    print(
        f"=== Keyboard passthrough active on {port} ===\r\n"
        "  Type directly into OPD2515 macOS. Prefix Ctrl+]:\r\n"
        "    Ctrl+] s = Cmd+Space (Spotlight) | Ctrl+] t = Cmd+Tab | Ctrl+] w/x = Cmd+W/Q\r\n"
        "    Ctrl+] c/v/a = Cmd+C/V/A         | Ctrl+] k = Wake    | Ctrl+] : = serial cmd\r\n"
        "    Ctrl+] q = quit passthrough\r\n",
        file=sys.stderr,
        flush=True,
    )
    try:
        tty.setraw(stdin_fd)
        while True:
            now = time.monotonic()
            if esc_buf and now >= esc_deadline:
                if esc_buf == b"\x1b":
                    send_hid_raw(fd, 0, 0x29)  # Esc
                esc_buf = b""
            timeout = 0.03 if esc_buf else 0.15
            r, _, _ = select.select([fd, stdin_fd], [], [], timeout)
            if fd in r:
                try:
                    data = os.read(fd, 4096)
                except OSError:
                    print("\r\n=== USB port disconnected ===\r\n", file=sys.stderr, flush=True)
                    break
                if data:
                    total += len(data)
                    sys.stdout.buffer.write(data)
                    sys.stdout.buffer.flush()
                    if log_f:
                        log_f.write(data)
                        log_f.flush()
            if stdin_fd in r:
                chunk = os.read(stdin_fd, 64)
                if not chunk:
                    break
                i = 0
                while i < len(chunk):
                    b = chunk[i:i + 1]
                    i += 1
                    if esc_buf:
                        esc_buf += b
                        tail = esc_buf[1:]
                        if tail in _CSI_TO_HID:
                            m, u = _CSI_TO_HID[tail]
                            send_hid_raw(fd, m, u)
                            esc_buf = b""
                        elif len(esc_buf) >= 5 or (len(esc_buf) == 2 and b not in (b"[", b"O")):
                            esc_buf = b""
                        continue
                    if prefix:
                        prefix = False
                        c = b.decode("latin1")
                        if c == "q":
                            return total
                        elif c == "s":
                            send_hid_raw(fd, 0x08, 0x2c)  # Cmd+Space
                        elif c == "t":
                            send_hid_raw(fd, 0x08, 0x2b)  # Cmd+Tab
                        elif c == "w":
                            send_hid_raw(fd, 0x08, 0x1a)  # Cmd+W
                        elif c == "x":
                            send_hid_raw(fd, 0x08, 0x14)  # Cmd+Q
                        elif c == "c":
                            send_hid_raw(fd, 0x08, 0x06)  # Cmd+C
                        elif c == "v":
                            send_hid_raw(fd, 0x08, 0x19)  # Cmd+V
                        elif c == "a":
                            send_hid_raw(fd, 0x08, 0x04)  # Cmd+A
                        elif c == "k":
                            os.write(fd, b"kbd wake\n")
                        elif c == ":":
                            termios.tcsetattr(stdin_fd, termios.TCSADRAIN, old_tty)
                            try:
                                cmd = input("\n[usbcon cmd]> ").strip()
                                if cmd:
                                    os.write(fd, (cmd + "\n").encode("utf-8"))
                            except EOFError:
                                pass
                            tty.setraw(stdin_fd)
                        elif c == "\x1d":
                            send_hid_raw(fd, 0x01, 0x30)  # literal Ctrl+]
                        continue
                    if b == b"\x1d":  # Ctrl+]
                        prefix = True
                        continue
                    if b == b"\x1b":
                        esc_buf = b"\x1b"
                        esc_deadline = time.monotonic() + 0.05
                        continue
                    val = b[0]
                    ch = b.decode("latin1")
                    if ch in _ASCII_TO_HID:
                        m, u = _ASCII_TO_HID[ch]
                        send_hid_raw(fd, m, u)
                    elif 1 <= val <= 26:
                        # Ctrl+A..Z
                        send_hid_raw(fd, 0x01, 0x04 + (val - 1))
    finally:
        termios.tcsetattr(stdin_fd, termios.TCSADRAIN, old_tty)
    return total


def find_port(preferred: str | None) -> str | None:
    if preferred:
        return preferred if os.path.exists(preferred) else None
    matches = sorted(glob.glob("/dev/cu.usbmodem*"))
    for m in matches:
        if "OPD2515" in m or "opd2515" in m:
            return m
    return matches[0] if matches else None


def open_serial(port: str) -> int:
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attrs = termios.tcgetattr(fd)
    # Raw 115200 8N1, local, read-enabled, HUPCL (assert DTR on open)
    attrs[0] = 0  # iflag
    attrs[1] = 0  # oflag
    attrs[2] = (attrs[2] & ~(termios.CSIZE | termios.PARENB | termios.CSTOPB)) | termios.CS8 | termios.CREAD | termios.CLOCAL | termios.HUPCL
    attrs[3] = 0  # lflag
    attrs[4] = termios.B115200
    attrs[5] = termios.B115200
    attrs[6][termios.VMIN] = 0
    attrs[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attrs)
    return fd


def _pump_serial(fd: int, log_f, buf: bytearray, timeout: float) -> bool:
    """Read available bytes from serial fd into buf (+ stdout + log_f). Returns False on disconnect."""
    r, _, _ = select.select([fd], [], [], max(0.01, timeout))
    if fd not in r:
        return True
    try:
        data = os.read(fd, 4096)
    except OSError:
        print("\n=== USB port disconnected ===", file=sys.stderr, flush=True)
        return False
    if not data:
        time.sleep(0.02)
        return True
    buf.extend(data)
    sys.stdout.buffer.write(data)
    sys.stdout.buffer.flush()
    if log_f:
        log_f.write(data)
        log_f.flush()
    return True


@dataclass
class ProbeScript:
    main_steps: list[str] = field(default_factory=list)
    on_fail_steps: list[str] = field(default_factory=list)
    always_steps: list[str] = field(default_factory=list)
    fail_regexes: list[str] = field(default_factory=list)
    summary_regex: str | None = None


@dataclass
class ProbeResult:
    total_bytes: int
    failed: bool
    fail_reason: str | None = None
    summary_lines: list[str] = field(default_factory=list)


def parse_probe_script(lines: Iterable[str]) -> ProbeScript:
    """Parse a declarative probe script with @fail-regex, @summary-regex, @on-fail, @always sections."""
    script = ProbeScript()
    section = "main"
    summary_parts: list[str] = []

    for raw in lines:
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("@fail-regex"):
            pat = line[len("@fail-regex") :].strip()
            if pat:
                script.fail_regexes.append(pat)
            continue
        if line.startswith("@summary-regex"):
            pat = line[len("@summary-regex") :].strip()
            if pat:
                summary_parts.append(pat)
            continue
        if line == "@on-fail":
            section = "on_fail"
            continue
        if line == "@always":
            section = "always"
            continue
        if line == "@main":
            section = "main"
            continue

        if section == "main":
            script.main_steps.append(line)
        elif section == "on_fail":
            script.on_fail_steps.append(line)
        elif section == "always":
            script.always_steps.append(line)

    if summary_parts:
        script.summary_regex = "|".join(summary_parts)
    return script


def _check_fail_regexes(
    buf: bytearray,
    scan_pos: int,
    fail_rxs: list[re.Pattern[str]],
    flush_partial: bool = False,
) -> tuple[int, str | None]:
    """Scan new bytes in buf[scan_pos:] against compiled fail regexes.

    Returns (new_scan_pos, fail_reason_or_None). Keeps an incomplete trailing line
    uncommitted unless flush_partial=True so patterns split across reads still match.
    """
    if not fail_rxs or scan_pos >= len(buf):
        return scan_pos, None

    chunk = bytes(buf[scan_pos:])
    last_nl = chunk.rfind(b"\n")
    if last_nl != -1:
        next_pos = scan_pos + last_nl + 1
    elif flush_partial:
        next_pos = len(buf)
    else:
        next_pos = scan_pos

    text = chunk.decode("utf-8", "replace")
    for line in text.splitlines():
        for rx in fail_rxs:
            if rx.search(line):
                snippet = line.strip()
                if len(snippet) > 160:
                    snippet = snippet[:157] + "..."
                return len(buf), f"matched fail-regex /{rx.pattern}/ on: {snippet}"

    return next_pos, None


def _wait_regex(
    fd: int,
    log_f,
    buf: bytearray,
    start_off: int,
    pattern: str,
    timeout_s: float,
    fail_rxs: list[re.Pattern[str]] | None = None,
    fail_scan_pos: int = 0,
) -> tuple[bool, bool, int, str | None]:
    """Wait until buf[start_off:] matches regex pattern.

    Returns (matched, connected, updated_fail_scan_pos, fail_reason_or_None).
    """
    rx = re.compile(pattern, re.MULTILINE)
    deadline = time.monotonic() + timeout_s
    rxs = fail_rxs or []
    scan_pos = fail_scan_pos
    while True:
        if rxs:
            scan_pos, fail_reason = _check_fail_regexes(buf, scan_pos, rxs)
            if fail_reason is not None:
                return False, True, scan_pos, fail_reason
        text = buf[start_off:].decode("utf-8", "replace")
        if rx.search(text):
            return True, True, scan_pos, None
        rem = deadline - time.monotonic()
        if rem <= 0:
            if rxs:
                scan_pos, fail_reason = _check_fail_regexes(buf, scan_pos, rxs, flush_partial=True)
                if fail_reason is not None:
                    return False, True, scan_pos, fail_reason
            return False, True, scan_pos, None
        if not _pump_serial(fd, log_f, buf, min(0.15, rem)):
            return False, False, scan_pos, None


def _run_step_list(
    fd: int,
    log_f,
    buf: bytearray,
    steps: list[str],
    phase_label: str,
    fail_rxs: list[re.Pattern[str]],
    fail_scan_pos: int,
) -> tuple[bool, bool, str | None, int]:
    """Execute one list of steps. Returns (connected, failed, fail_reason, fail_scan_pos)."""
    failed = False
    fail_reason: str | None = None
    connected = True
    scan_pos = fail_scan_pos

    for idx, raw in enumerate(steps, 1):
        step = raw.strip()
        if not step or step.startswith("#"):
            continue

        if fail_rxs:
            scan_pos, fr = _check_fail_regexes(buf, scan_pos, fail_rxs)
            if fr is not None:
                print(f"\n[{phase_label}] FAIL-REGEX TRIGGERED: {fr}", file=sys.stderr, flush=True)
                return connected, True, fr, scan_pos

        if step.startswith("sleep:"):
            dur = float(step.split(":", 1)[1])
            end = time.monotonic() + dur
            while time.monotonic() < end:
                if not _pump_serial(fd, log_f, buf, min(0.15, end - time.monotonic())):
                    connected = False
                    break
                if fail_rxs:
                    scan_pos, fr = _check_fail_regexes(buf, scan_pos, fail_rxs)
                    if fr is not None:
                        print(f"\n[{phase_label}] FAIL-REGEX TRIGGERED: {fr}", file=sys.stderr, flush=True)
                        return connected, True, fr, scan_pos
            if not connected:
                break

        elif step.startswith("wait:") or step.startswith("wait?:") or step.startswith("assert:"):
            is_assert = step.startswith("assert:")
            is_optional = step.startswith("wait?:")
            prefix_len = 7 if is_assert else (6 if is_optional else 5)
            rest = step[prefix_len:]
            timeout_s = 15.0 if is_assert else 30.0
            if "::" in rest:
                pat, t_s = rest.rsplit("::", 1)
                timeout_s = float(t_s)
            else:
                pat = rest
            kind = "ASSERT" if is_assert else ("WAIT?" if is_optional else "WAIT")
            print(f"\n[{phase_label} {idx}/{len(steps)}] {kind} /{pat}/ (timeout {timeout_s:.1f}s)", file=sys.stderr, flush=True)
            ok, conn, scan_pos, fr = _wait_regex(
                fd, log_f, buf, 0, pat, timeout_s, fail_rxs=fail_rxs, fail_scan_pos=scan_pos
            )
            if fr is not None:
                print(f"[{phase_label} {idx}/{len(steps)}] FAIL-REGEX TRIGGERED: {fr}", file=sys.stderr, flush=True)
                return conn, True, fr, scan_pos
            if not ok:
                if is_assert:
                    reason = f"assert timeout ({timeout_s:.1f}s) waiting for /{pat}/"
                    print(f"[{phase_label} {idx}/{len(steps)}] ASSERT FAILED: {reason}", file=sys.stderr, flush=True)
                    return conn, True, reason, scan_pos
                elif is_optional:
                    print(f"[{phase_label} {idx}/{len(steps)}] OPTIONAL TIMEOUT waiting for /{pat}/", file=sys.stderr, flush=True)
                else:
                    reason = f"wait timeout ({timeout_s:.1f}s) waiting for /{pat}/"
                    print(f"[{phase_label} {idx}/{len(steps)}] TIMEOUT waiting for /{pat}/", file=sys.stderr, flush=True)
                    failed = True
                    if fail_reason is None:
                        fail_reason = reason
            if not conn:
                connected = False
                break

        elif step.startswith("send:") or step.startswith("exec:") or step.startswith("exec?:"):
            is_optional = step.startswith("exec?:")
            is_exec = step.startswith("exec:") or is_optional
            body = step[6:] if is_optional else step[5:]
            done_pat = None
            timeout_s = 15.0
            if is_exec:
                parts = body.split("::")
                cmd = parts[0]
                done_pat = parts[1] if len(parts) > 1 and parts[1] else None
                if len(parts) > 2 and parts[2]:
                    timeout_s = float(parts[2])
            else:
                cmd = body
            for attempt in (1, 2):
                mark = len(buf)
                print(
                    f"\n[{phase_label} {idx}/{len(steps)}] SEND '{cmd}'"
                    + (f" (retry {attempt})" if attempt > 1 else ""),
                    file=sys.stderr,
                    flush=True,
                )
                try:
                    os.write(fd, (cmd + "\n").encode("utf-8"))
                except OSError:
                    print("\n=== USB port disconnected ===", file=sys.stderr, flush=True)
                    return False, failed, fail_reason, scan_pos
                # Brief check for `[s6] worker busy` so we automatically back off & retry once
                busy_ok, conn, scan_pos, fr = _wait_regex(
                    fd, log_f, buf, mark, r"worker busy", 0.35, fail_rxs=fail_rxs, fail_scan_pos=scan_pos
                )
                if fr is not None:
                    print(f"[{phase_label} {idx}/{len(steps)}] FAIL-REGEX TRIGGERED: {fr}", file=sys.stderr, flush=True)
                    return conn, True, fr, scan_pos
                if not conn:
                    return False, failed, fail_reason, scan_pos
                if busy_ok and attempt == 1:
                    print(
                        f"[{phase_label} {idx}/{len(steps)}] detected worker busy; backing off 1.5s and retrying...",
                        file=sys.stderr,
                        flush=True,
                    )
                    backoff_end = time.monotonic() + 1.5
                    while time.monotonic() < backoff_end:
                        if not _pump_serial(fd, log_f, buf, min(0.15, backoff_end - time.monotonic())):
                            return False, failed, fail_reason, scan_pos
                        if fail_rxs:
                            scan_pos, fr = _check_fail_regexes(buf, scan_pos, fail_rxs)
                            if fr is not None:
                                print(f"[{phase_label} {idx}/{len(steps)}] FAIL-REGEX TRIGGERED: {fr}", file=sys.stderr, flush=True)
                                return True, True, fr, scan_pos
                    continue
                if done_pat:
                    ok, conn, scan_pos, fr = _wait_regex(
                        fd, log_f, buf, mark, done_pat, timeout_s, fail_rxs=fail_rxs, fail_scan_pos=scan_pos
                    )
                    if fr is not None:
                        print(f"[{phase_label} {idx}/{len(steps)}] FAIL-REGEX TRIGGERED: {fr}", file=sys.stderr, flush=True)
                        return conn, True, fr, scan_pos
                    if not ok:
                        if is_optional:
                            print(
                                f"[{phase_label} {idx}/{len(steps)}] OPTIONAL TIMEOUT waiting for /{done_pat}/ after '{cmd}'",
                                file=sys.stderr,
                                flush=True,
                            )
                        else:
                            reason = f"exec timeout ({timeout_s:.1f}s) waiting for /{done_pat}/ after '{cmd}'"
                            print(
                                f"[{phase_label} {idx}/{len(steps)}] TIMEOUT waiting for /{done_pat}/ after '{cmd}'",
                                file=sys.stderr,
                                flush=True,
                            )
                            failed = True
                            if fail_reason is None:
                                fail_reason = reason
                    if not conn:
                        return False, failed, fail_reason, scan_pos
                break
        else:
            print(f"[{phase_label} {idx}/{len(steps)}] WARNING: unknown step syntax: {step}", file=sys.stderr, flush=True)

    if fail_rxs and not failed:
        scan_pos, fr = _check_fail_regexes(buf, scan_pos, fail_rxs, flush_partial=True)
        if fr is not None:
            print(f"\n[{phase_label}] FAIL-REGEX TRIGGERED: {fr}", file=sys.stderr, flush=True)
            return connected, True, fr, scan_pos

    return connected, failed, fail_reason, scan_pos


def run_probe_session(
    fd: int,
    log_f,
    steps: list[str],
    tail_seconds: float,
    summary_regex: str | None,
    *,
    fail_regexes: list[str] | None = None,
    on_fail_steps: list[str] | None = None,
    always_steps: list[str] | None = None,
    summary_out: Path | None = None,
) -> ProbeResult:
    """Execute event-driven serial probe steps with @fail-regex, assert:, @on-fail, and @always support.

    Supported step forms:
      wait:<regex>[::<timeout_s>]          Wait for regex anywhere in stream (default 30s; timeout marks failed)
      wait?:<regex>[::<timeout_s>]         Optional non-failing wait
      assert:<regex>[::<timeout_s>]        Assert regex matches (default 15s); timeout immediately jumps to @on-fail
      send:<cmd>                           Send one command line (auto-retries once on [s6] worker busy)
      exec:<cmd>::<done_regex>[::<t_s>]    Send cmd and wait for done_regex in NEW output (default 15s)
      exec?:<cmd>::<done_regex>[::<t_s>]   Optional non-failing exec
      sleep:<seconds>                      Brief settle delay while still draining serial output
    """
    buf = bytearray()
    compiled_fail_rxs = [re.compile(p) for p in (fail_regexes or [])]
    on_fail_list = list(on_fail_steps or [])
    always_list = list(always_steps or [])

    connected, failed, fail_reason, scan_pos = _run_step_list(
        fd, log_f, buf, steps, "probe", compiled_fail_rxs, 0
    )

    on_fail_ran = False
    if failed and connected and on_fail_list:
        on_fail_ran = True
        print(
            f"\n=== Probe FAILED ({fail_reason}); running {len(on_fail_list)} @on-fail diagnostic step(s) ===",
            file=sys.stderr,
            flush=True,
        )
        connected, _, _, scan_pos = _run_step_list(
            fd, log_f, buf, on_fail_list, "on-fail", [], scan_pos
        )

    if connected and always_list:
        print(
            f"\n=== Running {len(always_list)} @always step(s) ===",
            file=sys.stderr,
            flush=True,
        )
        connected, _, _, scan_pos = _run_step_list(
            fd, log_f, buf, always_list, "always", [], scan_pos
        )

    if connected and tail_seconds > 0:
        end = time.monotonic() + tail_seconds
        while time.monotonic() < end:
            if not _pump_serial(fd, log_f, buf, min(0.15, end - time.monotonic())):
                connected = False
                break
            if not failed and compiled_fail_rxs:
                scan_pos, fr = _check_fail_regexes(buf, scan_pos, compiled_fail_rxs)
                if fr is not None:
                    failed = True
                    fail_reason = fr
                    print(f"\n[probe-tail] FAIL-REGEX TRIGGERED: {fr}", file=sys.stderr, flush=True)
                    break

    if failed and connected and on_fail_list and not on_fail_ran:
        print(
            f"\n=== Probe FAILED ({fail_reason}); running {len(on_fail_list)} @on-fail diagnostic step(s) ===",
            file=sys.stderr,
            flush=True,
        )
        _run_step_list(fd, log_f, buf, on_fail_list, "on-fail", [], scan_pos)

    status_str = "FAIL" if failed else "PASS"
    reason_suffix = f" ({fail_reason})" if fail_reason else ""
    print(f"\n=== Probe Status: {status_str}{reason_suffix} ===", file=sys.stderr, flush=True)

    summary_lines: list[str] = []
    if summary_regex:
        rx = re.compile(summary_regex)
        print("\n=== Probe Summary ===", file=sys.stderr, flush=True)
        for line in buf.decode("utf-8", "replace").splitlines():
            if rx.search(line):
                summary_lines.append(line)
                print("  " + line, file=sys.stderr)
        sys.stderr.flush()

    if summary_out:
        summary_out.parent.mkdir(parents=True, exist_ok=True)
        out_lines = [
            "# USB Console Probe Summary",
            "",
            f"- Status: **{status_str}**",
            f"- Captured bytes: {len(buf)}",
        ]
        if fail_reason:
            out_lines.append(f"- Failure reason: `{fail_reason}`")
        if summary_regex:
            out_lines.append(f"- Summary regex: `{summary_regex}`")
            out_lines.append("")
            out_lines.append("## Matched Lines")
            if summary_lines:
                for sl in summary_lines:
                    out_lines.append(f"- `{sl}`")
            else:
                out_lines.append("- (no lines matched summary regex)")
        summary_out.write_text("\n".join(out_lines) + "\n", encoding="utf-8")

    return ProbeResult(
        total_bytes=len(buf),
        failed=failed,
        fail_reason=fail_reason,
        summary_lines=summary_lines,
    )


def run_probe_steps(fd: int, log_f, steps: list[str], tail_seconds: float, summary_regex: str | None) -> int:
    """Backward-compatible wrapper around run_probe_session returning captured byte count."""
    res = run_probe_session(fd, log_f, steps, tail_seconds, summary_regex)
    return res.total_bytes


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", default=None, help="Explicit /dev/cu.usbmodem* path")
    ap.add_argument("--wait", type=float, default=30.0, help="Seconds to wait for port to appear (default 30)")
    ap.add_argument("--seconds", type=float, default=15.0, help="Capture duration once connected (0 = forever)")
    ap.add_argument("--send", action="append", default=[], help="Command line to send after connect (e.g. status, replay, reboot)")
    ap.add_argument("--step", action="append", default=[], help="Event-driven probe step: wait[?]:<rx>[::<t>] | assert:<rx>[::<t>] | send:<cmd> | exec[?]:<cmd>::<done_rx>[::<t>] | sleep:<s>")
    ap.add_argument("--script", type=Path, default=None, help="Declarative probe script file (supports @fail-regex, @summary-regex, @on-fail, @always)")
    ap.add_argument("--fail-regex", action="append", default=[], help="Regex triggering immediate failure + @on-fail diagnostic steps (repeatable)")
    ap.add_argument("--on-fail-step", action="append", default=[], help="Fallback diagnostic step executed only when probe fails (repeatable)")
    ap.add_argument("--on-fail-script", type=Path, default=None, help="File containing fallback diagnostic steps executed on failure")
    ap.add_argument("--tail", type=float, default=1.0, help="Extra seconds to drain after --step/--script completes (default 1.0)")
    ap.add_argument("--summary-regex", default=None, help="Print matching log lines as a compact summary on stderr (overrides @summary-regex)")
    ap.add_argument("--summary-out", type=Path, default=None, help="Write probe status, failure reason, and matched summary lines to this path")
    ap.add_argument("--strict-exit", action="store_true", help="Exit with status 4 if probe fails (default exit 0 so post-decode hooks always run)")
    ap.add_argument("--interactive", "-i", action="store_true", help="Interactive console mode (type usbcon commands while streaming logs)")
    ap.add_argument("--kbd", action="store_true", help="Live Mac keyboard passthrough into OPD2515 macOS HID keyboard (Ctrl+] q to quit)")
    ap.add_argument("--log", type=Path, default=None, help="Save captured bytes to this file")
    ap.add_argument("--lease-wait", type=float, default=float(os.environ.get("OPD_LEASE_WAIT_SEC", "180")), help="Max seconds to wait in device lease FIFO queue (default 180)")
    ap.add_argument("--no-lease", action="store_true", help="Emergency bypass of device lease lock (same as OPD_LEASE_BYPASS=1)")
    args = ap.parse_args()

    parsed = ProbeScript()
    if args.script:
        parsed = parse_probe_script(args.script.read_text(encoding="utf-8").splitlines())

    probe_steps = list(parsed.main_steps) + list(args.step)
    fail_regexes = list(parsed.fail_regexes) + list(args.fail_regex)
    on_fail_steps = list(parsed.on_fail_steps) + list(args.on_fail_step)
    if args.on_fail_script:
        for raw in args.on_fail_script.read_text(encoding="utf-8").splitlines():
            s = raw.strip()
            if s and not s.startswith("#"):
                on_fail_steps.append(s)
    always_steps = list(parsed.always_steps)
    effective_summary_regex = args.summary_regex if args.summary_regex is not None else parsed.summary_regex

    lease_ctx = None
    if DeviceLease is not None and not args.no_lease:
        eff_ttl = max(120.0, args.wait + (args.seconds if args.seconds > 0 else 300.0) + 60.0)
        lease_ctx = DeviceLease(
            mode="exclusive-ui",
            owner=os.environ.get("OPD_LEASE_OWNER") or f"usb_console:pid={os.getpid()}",
            wait_sec=args.lease_wait,
            ttl_sec=eff_ttl,
        )
        try:
            lease_ctx.__enter__()
        except LeaseBusyError as exc:
            print(str(exc), file=sys.stderr, flush=True)
            raise SystemExit(EXIT_BUSY)
        except LeaseStrengthError as exc:
            print(f"ERROR: {exc}", file=sys.stderr, flush=True)
            raise SystemExit(2)

    try:
        deadline = time.monotonic() + args.wait
        port = None
        while True:
            port = find_port(args.port)
            if port:
                break
            if time.monotonic() >= deadline:
                raise SystemExit(f"TIMEOUT: no /dev/cu.usbmodem* port appeared within {args.wait:.1f}s")
            time.sleep(0.2)

        print(f"=== Connected to {port} ===", file=sys.stderr, flush=True)
        fd = open_serial(port)
        log_f = None
        if args.log:
            args.log.parent.mkdir(parents=True, exist_ok=True)
            log_f = args.log.open("wb")

        start = time.monotonic()
        sent = False
        total = 0
        probe_result: ProbeResult | None = None
        try:
            if args.kbd:
                if args.send:
                    for line in args.send:
                        os.write(fd, (line + "\n").encode("utf-8"))
                        time.sleep(0.1)
                total = run_kbd_passthrough(fd, log_f, port)
            elif probe_steps or on_fail_steps or always_steps:
                probe_result = run_probe_session(
                    fd,
                    log_f,
                    probe_steps,
                    args.tail,
                    effective_summary_regex,
                    fail_regexes=fail_regexes,
                    on_fail_steps=on_fail_steps,
                    always_steps=always_steps,
                    summary_out=args.summary_out,
                )
                total = probe_result.total_bytes
            else:
                watch_fds = [fd, sys.stdin.fileno()] if args.interactive else [fd]
                while True:
                    now = time.monotonic()
                    if not sent and args.send and (now - start) >= 0.5:
                        for line in args.send:
                            os.write(fd, (line + "\n").encode("utf-8"))
                            time.sleep(0.1)
                        sent = True
                    if not args.interactive and args.seconds > 0 and (now - start) >= args.seconds:
                        break
                    timeout = 0.2 if (args.interactive or args.seconds <= 0) else min(0.2, max(0.01, args.seconds - (now - start)))
                    r, _, _ = select.select(watch_fds, [], [], timeout)
                    if fd in r:
                        try:
                            data = os.read(fd, 4096)
                        except OSError:
                            print("\n=== USB port disconnected ===", file=sys.stderr, flush=True)
                            break
                        if not data:
                            time.sleep(0.05)
                            continue
                        total += len(data)
                        sys.stdout.buffer.write(data)
                        sys.stdout.buffer.flush()
                        if log_f:
                            log_f.write(data)
                            log_f.flush()
                    if args.interactive and sys.stdin.fileno() in r:
                        line = sys.stdin.readline()
                        if not line:
                            break
                        os.write(fd, line.encode("utf-8"))
        except KeyboardInterrupt:
            pass
        finally:
            os.close(fd)
            if log_f:
                log_f.close()
        print(f"\n=== Captured {total} bytes from {port} ===", file=sys.stderr, flush=True)
        if args.strict_exit and probe_result is not None and probe_result.failed:
            raise SystemExit(4)
    finally:
        if lease_ctx is not None:
            lease_ctx.__exit__(None, None, None)


if __name__ == "__main__":
    main()
