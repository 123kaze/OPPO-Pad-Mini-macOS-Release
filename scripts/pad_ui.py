#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unified host-side macOS GUI automation CLI & Python API for OPPO Pad Mini (OPD2515).

Zero third-party Python dependencies (Python 3 stdlib only). Reuses:
  - scripts/device_lease.py   (cross-worktree physical device lease & FIFO queue)
  - scripts/ui_harness.py     (USB-C ECM en1 IPv6 auto-discovery & SSH ControlMaster)
  - scripts/usb_console.py    (CDC-ACM serial port discovery & raw 115200 8N1 open)
  - scripts/fb_snap_decode.py (RLE16 framebuffer snapshot parser & RGB888 PNG writer)

Designed both as a direct CLI for agents (`python3 scripts/pad_ui.py ...`) and as an
importable automation foundation (`from pad_ui import PadUI`) for `scripts/verify_*.py`.

Exit codes:
  0  - success
  1  - general runtime / remote command failure
  2  - CLI usage / invalid argument / lease strength error
  3  - connection error (serial port absent or SSH unreachable)
  4  - assertion / wait / serial command timeout
  75 - device lease busy (sysexits EX_TEMPFAIL)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import select
import shlex
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from device_lease import (  # noqa: E402
    DeviceLease,
    EXIT_BUSY,
    LeaseBusyError,
    LeaseStrengthError,
    get_status as get_lease_status,
)
from fb_snap_decode import (  # noqa: E402
    assemble_and_verify,
    parse_snapshots_from_text,
    write_rgb888_png,
)
from ui_harness import TabletSsh, discover_en1_ssh_target  # noqa: E402
from usb_console import find_port, open_serial  # noqa: E402

# Native GT9966 / BOE XN254 portrait panel dimensions (Opd2515TouchGesture.h).
PANEL_W = 1680
PANEL_H = 2520
PANEL_MAX_X = PANEL_W - 1  # 1679
PANEL_MAX_Y = PANEL_H - 1  # 2519

VALID_ROTATIONS = (0, 90, 180, 270)
SIM_GESTURES = ("move_tap", "rclick", "scroll", "3f_up", "4f_toggle", "drag")
SWIPE_DIRECTIONS = ("up", "down", "left", "right")
TOUCH_ROUTES = ("hid", "gest")
MAX_CONTACTS = 5
CONSUMER_ALIASES: dict[str, int] = {
    "br+": 0x6F,
    "brightness_up": 0x6F,
    "br-": 0x70,
    "brightness_down": 0x70,
    "vol+": 0xE9,
    "vol_up": 0xE9,
    "vol-": 0xEA,
    "vol_down": 0xEA,
    "mute": 0xE2,
    "play": 0xCD,
    "play_pause": 0xCD,
    "next": 0xB5,
    "prev": 0xB6,
    "pwr": 0x30,
    "power": 0x30,
}

# Unified exit codes.
EXIT_OK = 0
EXIT_ERROR = 1
EXIT_USAGE = 2
EXIT_CONNECT = 3
EXIT_TIMEOUT = 4
EXIT_LEASE_BUSY = EXIT_BUSY  # 75

_FB_HASH_RE = re.compile(
    r"\[fb-hash\]\s+roi=(\d+),(\d+),(\d+),(\d+)\s+hash=(0x[0-9a-fA-F]+)\s+"
    r"luma=(\d+)\s+samples=(\d+)\s+step=(\d+)\s+flip=(\d+)\s+ms=(\d+)"
)
_URL_RE = re.compile(r"^[a-zA-Z][a-zA-Z0-9+.-]*://")


class PadUIError(RuntimeError):
    """Base error for PadUI operations."""

    exit_code: int = EXIT_ERROR


class PadUIUsageError(PadUIError):
    exit_code: int = EXIT_USAGE


class PadUIConnectError(PadUIError):
    exit_code: int = EXIT_CONNECT


class PadUITimeoutError(PadUIError):
    exit_code: int = EXIT_TIMEOUT


def _clamp_int(val: float, lo: int, hi: int) -> int:
    iv = int(round(val))
    return lo if iv < lo else (hi if iv > hi else iv)


def _clamp_float(val: float, lo: float, hi: float) -> float:
    return lo if val < lo else (hi if val > hi else val)


def normalize_rotation(rot_deg: int) -> int:
    """Normalize display rotation degrees to {0, 90, 180, 270}."""
    if isinstance(rot_deg, bool) or not isinstance(rot_deg, (int, float)):
        raise ValueError(f"Invalid rotation degree: {rot_deg!r}")
    r = int(round(rot_deg)) % 360
    if r not in VALID_ROTATIONS:
        raise ValueError(f"Unsupported rotation {rot_deg!r}; expected one of {VALID_ROTATIONS}")
    return r


def sips_rotate_deg(rot_deg: int) -> int:
    """Return clockwise degrees to pass to `sips -r` to un-rotate a raw `fb snap` upright.

    Matches Boot #126 hardware-verified convention in scripts/verify_autorotate_s2_s3.py:
      0 -> 0 | 90 -> 90 CW | 180 -> 180 | 270 -> 270 CW
    """
    return normalize_rotation(rot_deg)


def logical_size(rot_deg: int) -> tuple[int, int]:
    """Return (width, height) of the upright logical screen for rot_deg."""
    r = normalize_rotation(rot_deg)
    return (PANEL_H, PANEL_W) if r in (90, 270) else (PANEL_W, PANEL_H)


def logical_max(rot_deg: int) -> tuple[int, int]:
    """Return inclusive (max_x, max_y) of the upright logical screen for rot_deg."""
    w, h = logical_size(rot_deg)
    return w - 1, h - 1


def logical_to_sensor(
    lx: float,
    ly: float,
    rot_deg: int,
    *,
    norm: bool = False,
) -> tuple[int, int]:
    """Map upright logical screen coords (pixels or [0,1] normalized, top-left origin)
    back to native GT9966 portrait sensor coords (0..1679, 0..2519).

    Matches `opd2515_touch::logicalToPhysPx` in board/opd2515/package/Opd2515TouchGesture.h
    and is the exact inverse of `sips -r <rot_deg>` clockwise rotation:
      0°:   px = lx,          py = ly
      90°:  px = ly,          py = 2519 - lx
      180°: px = 1679 - lx,   py = 2519 - ly
      270°: px = 1679 - ly,   py = lx
    """
    r = normalize_rotation(rot_deg)
    max_x, max_y = logical_max(r)
    if norm:
        ix = _clamp_int(_clamp_float(lx, 0.0, 1.0) * max_x, 0, max_x)
        iy = _clamp_int(_clamp_float(ly, 0.0, 1.0) * max_y, 0, max_y)
    else:
        ix = _clamp_int(lx, 0, max_x)
        iy = _clamp_int(ly, 0, max_y)

    if r == 90:
        px, py = iy, PANEL_MAX_Y - ix
    elif r == 180:
        px, py = PANEL_MAX_X - ix, PANEL_MAX_Y - iy
    elif r == 270:
        px, py = PANEL_MAX_X - iy, ix
    else:
        px, py = ix, iy
    return px, py


def sensor_to_logical(
    px: float,
    py: float,
    rot_deg: int,
    *,
    norm: bool = False,
) -> tuple[int, int] | tuple[float, float]:
    """Map native GT9966 portrait sensor coords (0..1679, 0..2519) to upright logical coords.

    Matches `opd2515_touch::physToLogicalPx` in board/opd2515/package/Opd2515TouchGesture.h:
      0°:   lx = px,          ly = py
      90°:  lx = 2519 - py,   ly = px
      180°: lx = 1679 - px,   ly = 2519 - py
      270°: lx = py,          ly = 1679 - px
    """
    r = normalize_rotation(rot_deg)
    ix = _clamp_int(px, 0, PANEL_MAX_X)
    iy = _clamp_int(py, 0, PANEL_MAX_Y)

    if r == 90:
        lx, ly = PANEL_MAX_Y - iy, ix
    elif r == 180:
        lx, ly = PANEL_MAX_X - ix, PANEL_MAX_Y - iy
    elif r == 270:
        lx, ly = iy, PANEL_MAX_X - ix
    else:
        lx, ly = ix, iy

    if norm:
        max_x, max_y = logical_max(r)
        return lx / max_x, ly / max_y
    return lx, ly


def parse_roi(raw: str | tuple[int, int, int, int] | None) -> tuple[int, int, int, int] | None:
    if raw is None or raw == "":
        return None
    if isinstance(raw, tuple):
        if len(raw) != 4:
            raise PadUIUsageError(f"ROI must have 4 integers (x,y,w,h), got {raw!r}")
        return tuple(int(v) for v in raw)  # type: ignore[return-value]
    parts = [p.strip() for p in str(raw).split(",")]
    if len(parts) != 4:
        raise PadUIUsageError(f"ROI must be x,y,w,h, got {raw!r}")
    try:
        vals = tuple(int(p) for p in parts)
    except ValueError as exc:
        raise PadUIUsageError(f"ROI must be integers x,y,w,h, got {raw!r}") from exc
    return vals  # type: ignore[return-value]


def parse_fb_hash(text: str) -> dict[str, Any] | None:
    m = None
    for m in _FB_HASH_RE.finditer(text):
        pass
    if not m:
        return None
    return {
        "roi": [int(m.group(1)), int(m.group(2)), int(m.group(3)), int(m.group(4))],
        "hash": m.group(5).lower(),
        "luma": int(m.group(6)),
        "samples": int(m.group(7)),
        "step": int(m.group(8)),
        "flip": int(m.group(9)),
        "ms": int(m.group(10)),
    }


def _clean_serial_output(raw: str, sent_cmd: str | None = None) -> str:
    text = raw.replace("\r\n", "\n").replace("\r", "\n")
    lines = text.split("\n")
    if sent_cmd is not None:
        cmd_s = sent_cmd.strip()
        while lines and lines[0].strip() in ("", cmd_s, f"> {cmd_s}", f"usbcon> {cmd_s}"):
            lines.pop(0)
    while lines and not lines[0].strip():
        lines.pop(0)
    while lines and not lines[-1].strip():
        lines.pop()
    return "\n".join(lines)


def _normalize_ssh_spec(spec: str) -> tuple[str, bool]:
    """Return (user@host, is_ipv6) for a target string or user@host spec."""
    s = spec.strip()
    if "@" in s:
        user, host = s.split("@", 1)
    else:
        user, host = "macos", s
    host = host.strip()
    if host.startswith("[") and host.endswith("]"):
        host = host[1:-1]
    is_v6 = ":" in host
    return f"{user}@{host}", is_v6


class _PadSsh(TabletSsh):
    """TabletSsh extension supporting IPv4/IPv6 user@host specs, BatchMode, and stdin bytes."""

    def __init__(self, spec: str):
        dest, is_v6 = _normalize_ssh_spec(spec)
        self.dest = dest
        self.is_v6 = is_v6
        super().__init__(dest.split("@", 1)[1])
        digest = hashlib.sha256(dest.encode("utf-8")).hexdigest()[:10]
        self.ctl = str(Path(tempfile.gettempdir()) / f"opd2515-padui-{os.getpid()}-{digest}.sock")

    def base_args(self) -> list[str]:
        args = ["ssh"]
        if self.is_v6:
            args.append("-6")
        args += [
            "-o", "BatchMode=yes",
            "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=/dev/null",
            "-o", "LogLevel=ERROR",
            "-o", "ConnectTimeout=6",
            "-o", "ControlMaster=auto",
            "-o", f"ControlPath={self.ctl}",
            "-o", "ControlPersist=60",
            self.dest,
        ]
        return args

    def exec_with_input(
        self,
        cmd: str,
        *,
        input_bytes: bytes | None = None,
        timeout: float = 20.0,
    ) -> tuple[int, str, str]:
        try:
            proc = subprocess.run(
                self.base_args() + [cmd],
                input=input_bytes,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired as exc:
            raise PadUITimeoutError(f"SSH command timed out after {timeout:.1f}s: {cmd}") from exc
        except OSError as exc:
            raise PadUIConnectError(f"Failed to launch ssh: {exc}") from exc
        return (
            proc.returncode,
            proc.stdout.decode("utf-8", errors="replace"),
            proc.stderr.decode("utf-8", errors="replace"),
        )

    def close(self) -> None:
        if os.path.exists(self.ctl):
            subprocess.run(
                ["ssh", "-O", "exit", "-o", f"ControlPath={self.ctl}", "-o", "LogLevel=ERROR", self.dest],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=5.0,
            )


def resolve_consumer_usage(spec: str | int) -> int:
    """Resolve a HID Consumer usage alias (e.g. 'vol+', 'br-', 'mute') or hex int (0..0x3ff)."""
    if isinstance(spec, int) and not isinstance(spec, bool):
        val = spec
    else:
        s = str(spec).strip().lower()
        if s in CONSUMER_ALIASES:
            return CONSUMER_ALIASES[s]
        try:
            val = int(s, 16)
        except ValueError as exc:
            raise PadUIUsageError(
                f"Unknown consumer key {spec!r}; pass hex 0..3ff or one of {sorted(CONSUMER_ALIASES)}"
            ) from exc
    if val < 0 or val > 0x3FF:
        raise PadUIUsageError(f"Consumer usage out of range 0..0x3ff: {spec!r}")
    return val


def swipe_endpoints(
    direction: str,
    cx: float = 0.5,
    cy: float = 0.5,
    distance: float = 0.4,
) -> tuple[float, float, float, float]:
    """Compute clamped normalized (x1, y1, x2, y2) for a directional swipe in upright space."""
    d_name = direction.strip().lower()
    if d_name not in SWIPE_DIRECTIONS:
        raise PadUIUsageError(f"Invalid swipe direction {direction!r}; expected one of {SWIPE_DIRECTIONS}")
    if distance <= 0.0 or distance > 1.0:
        raise PadUIUsageError(f"Swipe distance must be in (0, 1], got {distance}")
    half = distance * 0.5
    if d_name == "up":
        x1, y1, x2, y2 = cx, cy + half, cx, cy - half
    elif d_name == "down":
        x1, y1, x2, y2 = cx, cy - half, cx, cy + half
    elif d_name == "left":
        x1, y1, x2, y2 = cx + half, cy, cx - half, cy
    else:
        x1, y1, x2, y2 = cx - half, cy, cx + half, cy
    return (
        _clamp_float(x1, 0.0, 1.0),
        _clamp_float(y1, 0.0, 1.0),
        _clamp_float(x2, 0.0, 1.0),
        _clamp_float(y2, 0.0, 1.0),
    )


def parse_touch_perf(text: str) -> dict[str, Any]:
    """Parse key telemetry fields from `touch perf` output."""
    res: dict[str, Any] = {}
    for key, pat in (
        ("dt_p50_us", r"dt_p50=(\d+)"),
        ("dt_p95_us", r"dt_p95=(\d+)"),
        ("dt_p99_us", r"dt_p99=(\d+)"),
        ("hz", r"hz=([0-9.]+)"),
        ("target_us", r"target_us=(\d+)"),
        ("spi_khz", r"spi_khz=(\d+)"),
        ("spi_us", r"spi_us=(\d+)"),
        ("kbd_wake_p50_us", r"kbdWakeP50=(\d+)"),
        ("kbd_wake_p95_us", r"kbdWakeP95=(\d+)"),
        ("kbd_wake_cnt", r"kbdWakeCnt=(\d+)"),
        ("palm_rejects", r"palm=(\d+)"),
        ("spi_err", r"spiErr=(\d+)"),
        ("mode", r"mode=(\w+)"),
    ):
        m = re.search(pat, text)
        if not m:
            continue
        raw = m.group(1)
        if raw.isdigit():
            res[key] = int(raw)
        elif key == "hz":
            res[key] = float(raw)
        else:
            res[key] = raw
    return res


def parse_kbd_status(status_text: str, inject_text: str = "") -> dict[str, Any]:
    """Parse `kbd status` and optional `kbd inject status` output."""
    res: dict[str, Any] = {}
    m = re.search(r"dev=(\d+)\(sent=(\d+)\s+err=(\d+)\s+rc=(0x[0-9a-fA-F]+)\)\s+queued=(\d+)\s+drop=(\d+)", status_text)
    if m:
        res.update({
            "dev": int(m.group(1)),
            "sent": int(m.group(2)),
            "err": int(m.group(3)),
            "rc": m.group(4).lower(),
            "queued": int(m.group(5)),
            "drop": int(m.group(6)),
        })
    if inject_text:
        inj: dict[str, Any] = {}
        for key, pat in (
            ("set_cnt", r"setCnt=(\d+)"),
            ("drop_cnt", r"dropCnt=(\d+)"),
            ("err_cnt", r"errCnt=(\d+)"),
            ("active_mods", r"activeMods=(0x[0-9a-fA-F]+)"),
            ("wdog_releases", r"wdogReleases=(\d+)"),
        ):
            mi = re.search(pat, inject_text)
            if mi:
                v = mi.group(1)
                inj[key] = int(v) if v.isdigit() else v.lower()
        mr = re.search(r"rect=\[(\d+),(\d+),(\d+),(\d+)\]", inject_text)
        if mr:
            inj["direct_rect"] = [int(mr.group(i)) for i in range(1, 5)]
        mh = re.search(r"directHits=(\d+)/(\d+)", inject_text)
        if mh:
            inj["direct_hits"] = [int(mh.group(1)), int(mh.group(2))]
        if inj:
            res["inject"] = inj
    return res


def _validate_route(route: str) -> str:
    r = route.strip().lower()
    if r not in TOUCH_ROUTES:
        raise PadUIUsageError(f"Invalid touch route {route!r}; expected one of {TOUCH_ROUTES}")
    return r


def _parse_contact_spec(spec: str, default_id: int) -> tuple[int, float, float]:
    """Parse 'x,y' or 'id:x,y' into (id, x, y)."""
    s = spec.strip()
    if ":" in s:
        id_s, xy_s = s.split(":", 1)
        cid = int(id_s.strip())
    else:
        cid, xy_s = default_id, s
    parts = [p.strip() for p in xy_s.split(",")]
    if len(parts) != 2:
        raise PadUIUsageError(f"Contact must be 'x,y' or 'id:x,y', got {spec!r}")
    return cid, float(parts[0]), float(parts[1])


def _parse_finger_drag_spec(spec: str, default_id: int) -> tuple[int, float, float, float, float]:
    """Parse 'x1,y1:x2,y2' or 'id:x1,y1:x2,y2' into (id, x1, y1, x2, y2)."""
    parts = [p.strip() for p in spec.strip().split(":")]
    if len(parts) == 2:
        cid, p0_s, p1_s = default_id, parts[0], parts[1]
    elif len(parts) == 3:
        cid, p0_s, p1_s = int(parts[0]), parts[1], parts[2]
    else:
        raise PadUIUsageError(f"Finger drag must be 'x1,y1:x2,y2' or 'id:x1,y1:x2,y2', got {spec!r}")
    xy0 = [p.strip() for p in p0_s.split(",")]
    xy1 = [p.strip() for p in p1_s.split(",")]
    if len(xy0) != 2 or len(xy1) != 2:
        raise PadUIUsageError(f"Finger drag coordinates must be pairs, got {spec!r}")
    return cid, float(xy0[0]), float(xy0[1]), float(xy1[0]), float(xy1[1])


def _normalize_contact(item: Any, default_id: int) -> tuple[int, float, float]:
    if isinstance(item, dict):
        return int(item.get("id", default_id)), float(item["x"]), float(item["y"])
    if isinstance(item, str):
        return _parse_contact_spec(item, default_id)
    if isinstance(item, (tuple, list)):
        if len(item) == 2:
            return default_id, float(item[0]), float(item[1])
        if len(item) == 3:
            return int(item[0]), float(item[1]), float(item[2])
    raise PadUIUsageError(f"Invalid contact specification: {item!r}")


def _normalize_finger_drag(item: Any, default_id: int) -> tuple[int, float, float, float, float]:
    if isinstance(item, dict):
        return (
            int(item.get("id", default_id)),
            float(item["x1"]),
            float(item["y1"]),
            float(item["x2"]),
            float(item["y2"]),
        )
    if isinstance(item, str):
        return _parse_finger_drag_spec(item, default_id)
    if isinstance(item, (tuple, list)):
        if len(item) == 4:
            return default_id, float(item[0]), float(item[1]), float(item[2]), float(item[3])
        if len(item) == 5:
            return int(item[0]), float(item[1]), float(item[2]), float(item[3]), float(item[4])
    raise PadUIUsageError(f"Invalid finger drag specification: {item!r}")


def multi_swipe_fingers(
    direction: str,
    fingers: int,
    *,
    cx: float = 0.5,
    cy: float = 0.5,
    distance: float = 0.4,
    spacing: float = 0.07,
) -> list[tuple[int, float, float, float, float]]:
    """Build 1..5 parallel normalized upright finger trajectories for a directional swipe."""
    if fingers < 1 or fingers > MAX_CONTACTS:
        raise PadUIUsageError(f"fingers must be in 1..{MAX_CONTACTS}, got {fingers}")
    x1, y1, x2, y2 = swipe_endpoints(direction, cx=cx, cy=cy, distance=distance)
    d_name = direction.strip().lower()
    horiz = d_name in ("left", "right")
    out: list[tuple[int, float, float, float, float]] = []
    center_idx = (fingers - 1) * 0.5
    for i in range(fingers):
        off = (i - center_idx) * spacing
        if horiz:
            fx1, fy1 = x1, _clamp_float(y1 + off, 0.0, 1.0)
            fx2, fy2 = x2, _clamp_float(y2 + off, 0.0, 1.0)
        else:
            fx1, fy1 = _clamp_float(x1 + off, 0.0, 1.0), y1
            fx2, fy2 = _clamp_float(x2 + off, 0.0, 1.0), y2
        out.append((i, fx1, fy1, fx2, fy2))
    return out


def _validate_ascii_printable(text: str, *, cmd_name: str) -> None:
    if "\n" in text or "\r" in text:
        raise PadUIUsageError(
            f"`{cmd_name}` does not accept newlines; use `paste` for multiline text."
        )
    for ch in text:
        code = ord(ch)
        if code < 0x20 or code > 0x7E:
            raise PadUIUsageError(
                f"`{cmd_name}` only supports printable ASCII (got {ch!r}); use `paste` for Unicode/CJK text."
            )


@dataclass
class PadUI:
    """Reusable session-oriented client for automating OPD2515 macOS GUI.

    Holds a single DeviceLease (unless `use_lease=False`) and lazily reuses both
    the USB-C CDC-ACM serial fd and the SSH ControlMaster socket across calls.
    """

    host: str | None = None
    port: str | None = None
    lease_mode: str = "exclusive-ui"
    lease_owner: str | None = None
    lease_wait: float = 30.0
    lease_try: bool = False
    use_lease: bool = True
    serial_timeout: float = 6.0
    ssh_discover_wait: float = 5.0
    rotation_override: int | None = None
    verbose: bool = False

    _lease: DeviceLease | None = None
    _serial_fd: int | None = None
    _serial_port: str | None = None
    _ssh: _PadSsh | None = None
    _ssh_iface: str | None = None
    _ssh_target: str | None = None
    _ssh_discover_failed: bool = False
    _cached_rot: int | None = None
    _cached_rot_ts: float = 0.0

    def __enter__(self) -> "PadUI":
        if self.use_lease and self._lease is None:
            owner = (
                self.lease_owner
                or os.environ.get("OPD_LEASE_OWNER")
                or f"pad_ui:{self.lease_mode}"
            )
            self._lease = DeviceLease(
                mode=self.lease_mode,
                owner=owner,
                wait_sec=self.lease_wait,
                try_only=self.lease_try,
                verbose=self.verbose,
            )
            self._lease.__enter__()
        return self

    def __exit__(self, exc_type, exc, tb) -> None:
        self.close()

    def close(self) -> None:
        if self._ssh is not None:
            try:
                self._ssh.close()
            except Exception:
                pass
            self._ssh = None
        if self._serial_fd is not None:
            try:
                os.close(self._serial_fd)
            except OSError:
                pass
            self._serial_fd = None
        if self._lease is not None:
            lease = self._lease
            self._lease = None
            lease.__exit__(None, None, None)

    def _log(self, msg: str) -> None:
        if self.verbose:
            print(f"[pad_ui] {msg}", file=sys.stderr, flush=True)

    # ── Serial transport ────────────────────────────────────────────────────

    def _drain_fd(self, fd: int, idle_sec: float, max_sec: float) -> int:
        drained = 0
        now = time.monotonic()
        hard_deadline = now + max_sec
        idle_deadline = now + idle_sec
        while True:
            now = time.monotonic()
            if now >= hard_deadline or now >= idle_deadline:
                break
            wait = min(0.04, idle_deadline - now, hard_deadline - now)
            r, _, _ = select.select([fd], [], [], max(0.005, wait))
            if not r:
                continue
            try:
                chunk = os.read(fd, 65536)
            except BlockingIOError:
                continue
            except OSError as exc:
                raise PadUIConnectError(f"USB serial disconnected during drain: {exc}") from exc
            if chunk:
                drained += len(chunk)
                idle_deadline = time.monotonic() + idle_sec
        return drained

    def _ensure_serial(self) -> int:
        if self._serial_fd is not None:
            return self._serial_fd
        port = find_port(self.port)
        if not port:
            raise PadUIConnectError(
                f"Serial port not found ({self.port or '/dev/cu.usbmodem*'}). "
                "Check USB-C connection or run `sysctl -w kern.opd2515_usbcon_reconnect=1` via SSH."
            )
        try:
            fd = open_serial(port)
        except OSError as exc:
            raise PadUIConnectError(f"Failed to open serial port {port}: {exc}") from exc
        # Silently flush the ~100 KB kernel boot ring buffer on initial open.
        drained = self._drain_fd(fd, idle_sec=0.14, max_sec=1.8)
        self._log(f"opened {port} (drained {drained} stale bytes)")
        self._serial_fd = fd
        self._serial_port = port
        return fd

    def _reset_serial(self) -> None:
        if self._serial_fd is not None:
            try:
                os.close(self._serial_fd)
            except OSError:
                pass
            self._serial_fd = None

    def serial_exec(
        self,
        cmd: str,
        expect_re: str | None = None,
        *,
        timeout: float | None = None,
        retry_busy: bool = True,
        settle_sec: float = 0.05,
        raw: bool = False,
    ) -> str:
        """Send a single serial command and return only the new output."""
        eff_timeout = self.serial_timeout if timeout is None else float(timeout)
        rx = re.compile(expect_re, re.MULTILINE) if expect_re else None
        fd = self._ensure_serial()
        attempts = (1, 2) if retry_busy else (1,)

        for attempt in attempts:
            self._drain_fd(fd, idle_sec=0.05, max_sec=0.25)
            self._log(f"serial -> {cmd!r}")
            try:
                os.write(fd, (cmd + "\n").encode("utf-8"))
            except OSError as exc:
                self._reset_serial()
                raise PadUIConnectError(f"Failed writing serial command {cmd!r}: {exc}") from exc

            buf = bytearray()
            deadline = time.monotonic() + eff_timeout
            matched = False
            saw_busy = False
            last_rx = time.monotonic()

            while True:
                now = time.monotonic()
                text = buf.decode("utf-8", errors="replace")
                if retry_busy and attempt == 1 and "worker busy" in text:
                    saw_busy = True
                    break
                if rx is not None:
                    m = rx.search(text)
                    if m is not None:
                        # Wait briefly for trailing newline of matched line if absent.
                        if "\n" in text[m.start():] or now >= deadline:
                            matched = True
                            break
                elif buf and (now - last_rx) >= settle_sec:
                    matched = True
                    break

                if now >= deadline:
                    break
                wait = min(0.08, deadline - now)
                r, _, _ = select.select([fd], [], [], max(0.005, wait))
                if not r:
                    continue
                try:
                    chunk = os.read(fd, 65536)
                except BlockingIOError:
                    continue
                except OSError as exc:
                    self._reset_serial()
                    raise PadUIConnectError(f"USB serial disconnected: {exc}") from exc
                if chunk:
                    buf.extend(chunk)
                    last_rx = time.monotonic()

            if saw_busy:
                self._log("serial worker busy; backing off 1.5s and retrying")
                self._drain_fd(fd, idle_sec=0.3, max_sec=1.5)
                continue

            if settle_sec > 0 and matched and rx is not None:
                # Drain any immediate follow-up bytes of the same response.
                extra_end = time.monotonic() + settle_sec
                while time.monotonic() < extra_end:
                    r, _, _ = select.select([fd], [], [], max(0.005, extra_end - time.monotonic()))
                    if not r:
                        break
                    try:
                        chunk = os.read(fd, 65536)
                    except OSError:
                        break
                    if not chunk:
                        break
                    buf.extend(chunk)

            out = buf.decode("utf-8", errors="replace")
            if rx is not None and not matched:
                snippet = _clean_serial_output(out, cmd)[-240:]
                raise PadUITimeoutError(
                    f"Serial timeout ({eff_timeout:.1f}s) waiting for /{expect_re}/ after {cmd!r}"
                    + (f"; got: {snippet!r}" if snippet else "")
                )
            return out if raw else _clean_serial_output(out, cmd)

        raise PadUITimeoutError(f"Serial command {cmd!r} failed after retry")

    # ── SSH transport ───────────────────────────────────────────────────────

    def _ensure_ssh(self) -> _PadSsh:
        if self._ssh is not None:
            return self._ssh
        override = self.host or os.environ.get("OPD2515_SSH_HOST", "").strip()
        if override:
            self._ssh_target = override
            self._ssh_iface = None
        else:
            if self._ssh_discover_failed:
                raise PadUIConnectError(
                    f"Tablet USB-C ECM en1 IPv6 target previously unavailable (host iface={self._ssh_iface}). "
                    "Pass --host <user@addr> or set OPD2515_SSH_HOST to override."
                )
            iface, target = discover_en1_ssh_target(wait_sec=self.ssh_discover_wait)
            self._ssh_iface = iface
            self._ssh_target = target
            if not target:
                self._ssh_discover_failed = True
                raise PadUIConnectError(
                    f"Could not discover tablet USB-C ECM en1 IPv6 target (host iface={iface}). "
                    "Pass --host <user@addr> or set OPD2515_SSH_HOST to override."
                )
        self._log(f"ssh target -> {self._ssh_target}")
        self._ssh = _PadSsh(self._ssh_target)
        return self._ssh

    def ssh_exec(
        self,
        cmd: str,
        *,
        timeout: float = 20.0,
        input_bytes: bytes | None = None,
    ) -> tuple[int, str, str]:
        ssh = self._ensure_ssh()
        return ssh.exec_with_input(cmd, input_bytes=input_bytes, timeout=timeout)

    def _ssh_check(
        self,
        cmd: str,
        *,
        timeout: float = 20.0,
        input_bytes: bytes | None = None,
        desc: str = "SSH command",
    ) -> str:
        rc, out, err = self.ssh_exec(cmd, timeout=timeout, input_bytes=input_bytes)
        if rc == 255:
            raise PadUIConnectError(f"{desc} failed (ssh exit 255): {err.strip() or out.strip()}")
        if rc != 0:
            raise PadUIError(f"{desc} failed (exit {rc}): {err.strip() or out.strip()}")
        return out

    # ── Status & Inspection ─────────────────────────────────────────────────

    def get_rotation(self, *, refresh: bool = False) -> int:
        """Query current macOS display rotation in degrees (0, 90, 180, 270)."""
        if self.rotation_override is not None:
            return normalize_rotation(self.rotation_override)

        now = time.monotonic()
        if not refresh and self._cached_rot is not None and (now - self._cached_rot_ts) < 1.5:
            return self._cached_rot

        # Prefer already-open serial (`touch gesture`) to avoid blocking on SSH discovery during input bursts.
        if self._serial_fd is not None:
            try:
                txt = self.serial_exec("touch gesture", expect_re=r"\brot=\d+", timeout=4.0)
                matches = re.findall(r"\brot=(\d+)", txt)
                if matches:
                    self._cached_rot = normalize_rotation(int(matches[-1]))
                    self._cached_rot_ts = now
                    return self._cached_rot
            except PadUIError:
                pass

        # Next try SSH opd-display-rotate status (or cached rot file) when SSH is available.
        if not self._ssh_discover_failed:
            try:
                rc, out, _ = self.ssh_exec(
                    "/Users/macos/bin/opd-display-rotate status 2>/dev/null || "
                    "cat /tmp/opd2515_display_rot.txt 2>/dev/null || true",
                    timeout=6.0,
                )
                if rc == 0 and out.strip():
                    m = re.search(r"\brot(?:ation)?[=:\s]+(\d+)", out, re.I)
                    if m:
                        self._cached_rot = normalize_rotation(int(m.group(1)))
                        self._cached_rot_ts = now
                        return self._cached_rot
                    m2 = re.fullmatch(r"\s*(\d+)\s*", out)
                    if m2:
                        self._cached_rot = normalize_rotation(int(m2.group(1)))
                        self._cached_rot_ts = now
                        return self._cached_rot
            except PadUIError:
                pass

        if self._serial_fd is None and find_port(self.port):
            try:
                txt = self.serial_exec("touch gesture", expect_re=r"\brot=\d+", timeout=4.0)
                matches = re.findall(r"\brot=(\d+)", txt)
                if matches:
                    self._cached_rot = normalize_rotation(int(matches[-1]))
                    self._cached_rot_ts = now
                    return self._cached_rot
            except PadUIError:
                pass

        return self._cached_rot if self._cached_rot is not None else 0

    def get_touch_mode(self) -> str | None:
        """Read-only query of current `touch mode` (never modifies touch mode per L-07)."""
        txt = self.serial_exec("touch mode", expect_re=r"current=\w+", timeout=4.0)
        m = re.search(r"current=(\w+)", txt)
        return m.group(1) if m else None

    def status(self, *, allow_serial: bool = True) -> dict[str, Any]:
        """Collect serial availability, en1 SSH reachability, device_lease, rotation, and touch mode."""
        lease_info = get_lease_status()
        port = find_port(self.port)
        serial_info: dict[str, Any] = {
            "port": port,
            "present": bool(port),
            "responsive": False,
        }
        ssh_info: dict[str, Any] = {
            "target": None,
            "iface": None,
            "reachable": False,
        }
        touch_mode: str | None = None
        rotation: int | None = None
        live_build: dict[str, Any] = {}

        # SSH reachability check (+ piggbacked live build identity in same round-trip)
        try:
            ssh = self._ensure_ssh()
            ssh_info["target"] = self._ssh_target
            ssh_info["iface"] = self._ssh_iface
            rc, out, _ = ssh.exec_with_input(
                "echo OK; "
                "echo \"BUILD_INFO:$(sysctl -n kern.opd2515.build_info 2>/dev/null || echo NONE)\"; "
                "echo \"BOOT_GUARD:$(sysctl -n kern.opd2515.boot_guard 2>/dev/null || echo NONE)\"; "
                "echo \"BOOTTIME:$(sysctl -n kern.boottime 2>/dev/null || echo NONE)\"; "
                "/Users/macos/bin/opd-display-rotate status 2>/dev/null || "
                "cat /tmp/opd2515_display_rot.txt 2>/dev/null || true",
                timeout=6.0,
            )
            if rc == 0 and out.startswith("OK"):
                ssh_info["reachable"] = True
                binfo = bguard = btime = ""
                rot_lines: list[str] = []
                for ln in out.splitlines()[1:]:
                    if ln.startswith("BUILD_INFO:"):
                        binfo = ln[11:].strip()
                    elif ln.startswith("BOOT_GUARD:"):
                        bguard = ln[11:].strip()
                    elif ln.startswith("BOOTTIME:"):
                        btime = ln[9:].strip()
                    else:
                        rot_lines.append(ln)
                try:
                    import pad_connect as _pc
                    live_build = _pc.parse_build_info(binfo, bguard, btime)
                except Exception:
                    live_build = {}
                rot_text = "\n".join(rot_lines)
                m = re.search(r"\brot(?:ation)?[=:\s]+(\d+)", rot_text, re.I)
                if m:
                    rotation = normalize_rotation(int(m.group(1)))
                else:
                    rest = [x.strip() for x in rot_lines if x.strip()]
                    if rest and rest[0].isdigit():
                        rotation = normalize_rotation(int(rest[0]))
        except PadUIError as exc:
            ssh_info["error"] = str(exc)

        # Serial check (only when lease allows)
        if allow_serial and port:
            try:
                touch_mode = self.get_touch_mode()
                serial_info["responsive"] = touch_mode is not None
                if rotation is None:
                    gtxt = self.serial_exec("touch gesture", expect_re=r"\brot=\d+", timeout=4.0)
                    ms = re.findall(r"\brot=(\d+)", gtxt)
                    if ms:
                        rotation = normalize_rotation(int(ms[-1]))
            except PadUIError as exc:
                serial_info["error"] = str(exc)
        elif not allow_serial and port:
            serial_info["skipped"] = "lease_busy_or_ro"

        if self.rotation_override is not None:
            rotation = normalize_rotation(self.rotation_override)

        # Exclude our own temporary (non-inherited) lease so `status` doesn't report itself as busy.
        own_tok = (
            self._lease.token
            if (self._lease is not None and not self._lease.inherited and self._lease.token)
            else None
        )
        dev_lease = dict(lease_info["device"])
        if own_tok:
            dev_lease["leases"] = [l for l in dev_lease.get("leases", []) if l.get("token") != own_tok]

        local_meta = None
        img_cmp: dict[str, Any] = {"status": "offline", "match": None, "reasons": []}
        try:
            import pad_connect as _pc
            local_meta = _pc.load_image_meta()
            if ssh_info["reachable"]:
                img_cmp = _pc.compare_build_identity(live_build, local_meta)
        except Exception:
            pass

        return {
            "serial": serial_info,
            "ssh": ssh_info,
            "build": live_build or None,
            "local_meta": local_meta,
            "image_match": img_cmp,
            "rotation_deg": rotation,
            "touch_mode": touch_mode,
            "lease": dev_lease,
            "lease_dir": lease_info["lease_dir"],
            "tablet_state": lease_info.get("tablet_state", {}),
        }

    def get_build_identity(self) -> dict[str, Any]:
        """Fast (~50ms) live kernel build identity via SSH `kern.opd2515.build_info`."""
        ssh = self._ensure_ssh()
        rc, out, err = ssh.exec_with_input(
            "echo \"BUILD_INFO:$(sysctl -n kern.opd2515.build_info 2>/dev/null || echo NONE)\"; "
            "echo \"BOOT_GUARD:$(sysctl -n kern.opd2515.boot_guard 2>/dev/null || echo NONE)\"; "
            "echo \"BOOTTIME:$(sysctl -n kern.boottime 2>/dev/null || echo NONE)\"",
            timeout=6.0,
        )
        if rc != 0:
            raise PadUIConnectError(f"Failed to read build_info over SSH (rc={rc}): {err.strip()}")
        binfo = bguard = btime = ""
        for ln in out.splitlines():
            if ln.startswith("BUILD_INFO:"):
                binfo = ln[11:].strip()
            elif ln.startswith("BOOT_GUARD:"):
                bguard = ln[11:].strip()
            elif ln.startswith("BOOTTIME:"):
                btime = ln[9:].strip()
        import pad_connect as _pc
        return _pc.parse_build_info(binfo, bguard, btime)

    def assert_build_identity(
        self,
        *,
        expect_build_id: str = "",
        expect_boot: str = "",
        img: str | Path | None = None,
    ) -> dict[str, Any]:
        """Verify live kernel matches expected build_id/boot/local `.meta.json`; raises PadUIError on mismatch."""
        import pad_connect as _pc
        live = self.get_build_identity()
        local_meta = _pc.load_image_meta(img) if (img or not expect_build_id) else None
        cmp_res = _pc.compare_build_identity(
            live,
            local_meta,
            expect_build_id=expect_build_id,
            expect_boot=expect_boot,
        )
        if cmp_res.get("status") == "mismatch":
            reasons = "; ".join(str(r) for r in cmp_res.get("reasons", []))
            raise PadUIError(f"Live kernel image mismatch: {reasons}")
        return {"live": live, "local_meta": local_meta, "comparison": cmp_res}

    def check_no_reboot(self, initial_boottime_sec: int) -> None:
        """Raise PadUIError if the tablet rebooted during a test (boottime changed)."""
        live = self.get_build_identity()
        cur = live.get("boottime_sec")
        if cur is not None and int(cur) != int(initial_boottime_sec):
            raise PadUIError(
                f"Tablet rebooted mid-test: boottime {initial_boottime_sec} -> {cur} "
                f"(now running build_id={live.get('build_id')} boot={live.get('boot')})"
            )

    # ── Display / Screenshot ────────────────────────────────────────────────

    def fb_hash(self, roi: str | tuple[int, int, int, int] | None = None) -> dict[str, Any]:
        """Fast kernel framebuffer 64-bit hash."""
        r = parse_roi(roi)
        cmd = f"fb hash {r[0]} {r[1]} {r[2]} {r[3]}" if r else "fb hash"
        txt = self.serial_exec(cmd, expect_re=r"\[fb-hash\] roi=", timeout=6.0)
        parsed = parse_fb_hash(txt)
        if not parsed:
            raise PadUIError(f"Failed to parse fb hash output: {txt!r}")
        return parsed

    def shot(
        self,
        out_png: str | Path,
        *,
        raw: bool = False,
        scale: int = 2,
        roi: str | tuple[int, int, int, int] | None = None,
        timeout: float = 20.0,
    ) -> dict[str, Any]:
        """Capture framebuffer via serial `fb snap`, decode PNG, and auto-rotate upright."""
        out_path = Path(out_png)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        eff_scale = int(scale)
        if eff_scale < 1 or eff_scale > 8:
            raise PadUIUsageError(f"scale must be in 1..8, got {eff_scale}")
        r = parse_roi(roi)

        rot_deg = 0 if raw else self.get_rotation()
        cmd = f"fb snap {eff_scale} {r[0]} {r[1]} {r[2]} {r[3]}" if r else f"fb snap {eff_scale}"
        raw_text = self.serial_exec(cmd, expect_re=r"\[fb-snap\] END ", timeout=timeout, settle_sec=0.04, raw=True)

        snaps = parse_snapshots_from_text(raw_text)
        if not snaps:
            raise PadUIError(f"No complete [fb-snap] BEGIN..END block received (len={len(raw_text)})")
        rgb, stats = assemble_and_verify(snaps[-1])

        unrot = 0 if (raw or r is not None) else sips_rotate_deg(rot_deg)
        if unrot in (90, 180, 270):
            tmp_raw = out_path.with_name(f".{out_path.name}.{os.getpid()}.raw.png")
            try:
                write_rgb888_png(tmp_raw, stats["w"], stats["h"], rgb)
                proc = subprocess.run(
                    ["/usr/bin/sips", "-r", str(unrot), str(tmp_raw), "--out", str(out_path)],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    text=True,
                    timeout=15.0,
                )
                if proc.returncode != 0 or not out_path.is_file():
                    raise PadUIError(f"sips rotation failed: {proc.stderr.strip() or proc.stdout.strip()}")
            finally:
                tmp_raw.unlink(missing_ok=True)
            out_w, out_h = (stats["h"], stats["w"]) if unrot in (90, 270) else (stats["w"], stats["h"])
        else:
            write_rgb888_png(out_path, stats["w"], stats["h"], rgb)
            out_w, out_h = stats["w"], stats["h"]

        return {
            "path": str(out_path.resolve()),
            "bytes": out_path.stat().st_size,
            "width": out_w,
            "height": out_h,
            "raw_width": stats["w"],
            "raw_height": stats["h"],
            "scale": stats["scale"],
            "rotation_deg": rot_deg,
            "sips_rotated_deg": unrot,
            "flip": stats["flip"],
            "crc32": f"0x{stats['crc32']:08x}",
            "capture_ms": stats["ms"],
            "non_black_pct": round(stats["non_black_pct"], 2),
            "mean_luma": round(stats["mean_luma"], 2),
        }

    # ── Keyboard (Kernel HID over serial) ───────────────────────────────────

    def key(self, combo: str) -> dict[str, Any]:
        c = combo.strip()
        if not c or any(ch.isspace() for ch in c):
            raise PadUIUsageError(f"Invalid key combo: {combo!r}")
        out = self.serial_exec(f"kbd key {c}", expect_re=r"\[kbd\] (key mods=|unknown key spec)", timeout=4.0)
        if "unknown key spec" in out:
            raise PadUIUsageError(out.strip())
        return {"ok": True, "combo": c, "response": out}

    def type_text(self, text: str) -> dict[str, Any]:
        _validate_ascii_printable(text, cmd_name="type")
        if not text:
            return {"ok": True, "queued": 0, "response": ""}
        out = self.serial_exec(f"kbd type {text}", expect_re=r"\[kbd\] queued \d+ keystrokes", timeout=6.0)
        m = re.search(r"queued (\d+) keystrokes", out)
        return {"ok": True, "queued": int(m.group(1)) if m else len(text), "response": out}

    def enter(self, text: str | None = None) -> dict[str, Any]:
        if text:
            _validate_ascii_printable(text, cmd_name="enter")
            cmd = f"kbd enter {text}"
        else:
            cmd = "kbd enter"
        out = self.serial_exec(cmd, expect_re=r"\[kbd\] queued \d+ keystrokes", timeout=6.0)
        m = re.search(r"queued (\d+) keystrokes", out)
        return {"ok": True, "queued": int(m.group(1)) if m else 1, "response": out}

    def clear_keys(self) -> dict[str, Any]:
        out = self.serial_exec("kbd clear", expect_re=r"\[kbd\] cleared", timeout=4.0)
        return {"ok": True, "response": out}

    def wake(self) -> dict[str, Any]:
        out = self.serial_exec("kbd wake", expect_re=r"\[kbd\] .*wake", timeout=4.0)
        return {"ok": True, "response": out}

    def raw_key(self, mods: int | str, usage: int | str) -> dict[str, Any]:
        """Send raw HID keyboard modifier + usage byte (`kbd raw <mods_hex> <usage_hex>`)."""
        m_val = int(mods, 16) if isinstance(mods, str) else int(mods)
        u_val = int(usage, 16) if isinstance(usage, str) else int(usage)
        if not (0 <= m_val <= 0xFF and 0 <= u_val <= 0xFF):
            raise PadUIUsageError(f"raw_key expects mods/usage in 0x00..0xff, got ({mods!r}, {usage!r})")
        out = self.serial_exec(f"kbd raw {m_val:02x} {u_val:02x}", expect_re=None, timeout=2.0, settle_sec=0.05)
        if "usage:" in out:
            raise PadUIUsageError(out.strip())
        return {"ok": True, "mods": f"0x{m_val:02x}", "usage": f"0x{u_val:02x}", "response": out}

    def cons(self, spec: str | int) -> dict[str, Any]:
        """Send HID Consumer usage (e.g. 'vol+', 'vol-', 'mute', 'br+', 'br-', 'play_pause', 'pwr', or hex)."""
        u_val = resolve_consumer_usage(spec)
        out = self.serial_exec(f"kbd cons {u_val:x}", expect_re=r"\[kbd\] consumer usage=", timeout=4.0)
        return {"ok": True, "usage": f"0x{u_val:04x}", "spec": str(spec), "response": out}

    def kbd_toggle(self) -> dict[str, Any]:
        """Trigger virtual keyboard toggle action to userland (`kbd toggle`)."""
        out = self.serial_exec("kbd toggle", expect_re=r"\[kbd\] queued virtual keyboard toggle", timeout=4.0)
        return {"ok": True, "response": out}

    def kbd_status(self) -> dict[str, Any]:
        """Read-only `kbd status` and `kbd inject status` telemetry."""
        st = self.serial_exec("kbd status", expect_re=r"\[kbd\] dev=", timeout=4.0)
        inj = ""
        try:
            inj = self.serial_exec("kbd inject status", expect_re=r"\[kbd\] inject:", timeout=4.0)
        except PadUIError:
            pass
        parsed = parse_kbd_status(st, inj)
        parsed["raw"] = st
        if inj:
            parsed["raw_inject"] = inj
        return parsed

    # ── Clipboard & Paste ───────────────────────────────────────────────────

    def clip_get(self) -> str:
        """Read macOS tablet clipboard (UTF-8) via SSH `pbpaste`."""
        return self._ssh_check("LANG=en_US.UTF-8 pbpaste", timeout=10.0, desc="pbpaste")

    def clip_set(self, text: str) -> dict[str, Any]:
        """Write UTF-8 text to macOS tablet clipboard via SSH `pbcopy`."""
        data = text.encode("utf-8")
        self._ssh_check("LANG=en_US.UTF-8 pbcopy", input_bytes=data, timeout=10.0, desc="pbcopy")
        return {"ok": True, "bytes": len(data)}

    def paste(self, text: str, *, wait: float = 0.08) -> dict[str, Any]:
        """Copy UTF-8 text via SSH `pbcopy` and send `Cmd+V` over kernel HID."""
        res = self.clip_set(text)
        if wait > 0:
            time.sleep(wait)
        kres = self.key("cmd+v")
        return {"ok": True, "bytes": res["bytes"], "key": kres}

    def copy_all(self, *, wait: float = 0.3) -> str:
        """Send Cmd+A -> Cmd+C over kernel HID, then read back via SSH `pbpaste`."""
        self.key("cmd+a")
        time.sleep(0.08)
        self.key("cmd+c")
        if wait > 0:
            time.sleep(wait)
        return self.clip_get()

    # ── Touch / Pointer (upright logical -> native 1680x2520 sensor) ────────
    # Strictly obeys L-07: NEVER modifies `touch mode`.

    def tap(
        self,
        x: float,
        y: float,
        *,
        norm: bool = False,
        rot: int | None = None,
    ) -> dict[str, Any]:
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx, sy = logical_to_sensor(x, y, rot_deg, norm=norm)
        out = self.serial_exec(f"touch tap {sx} {sy}", expect_re=r"\[hid\] tap .* done", timeout=6.0)
        return {
            "ok": True,
            "action": "tap",
            "logical": [x, y],
            "norm": norm,
            "rotation_deg": rot_deg,
            "sensor": [sx, sy],
            "response": out,
        }

    def drag(
        self,
        x1: float,
        y1: float,
        x2: float,
        y2: float,
        *,
        ms: int = 240,
        norm: bool = False,
        rot: int | None = None,
    ) -> dict[str, Any]:
        if ms < 16 or ms > 5000:
            raise PadUIUsageError(f"drag --ms must be in 16..5000, got {ms}")
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx1, sy1 = logical_to_sensor(x1, y1, rot_deg, norm=norm)
        sx2, sy2 = logical_to_sensor(x2, y2, rot_deg, norm=norm)
        out = self.serial_exec(
            f"touch drag {sx1} {sy1} {sx2} {sy2} {ms}",
            expect_re=r"\[hid\] drag .* done",
            timeout=max(6.0, ms / 1000.0 + 4.0),
        )
        return {
            "ok": True,
            "action": "drag",
            "logical_from": [x1, y1],
            "logical_to": [x2, y2],
            "norm": norm,
            "ms": ms,
            "rotation_deg": rot_deg,
            "sensor_from": [sx1, sy1],
            "sensor_to": [sx2, sy2],
            "response": out,
        }

    def scroll(
        self,
        x: float,
        y: float,
        dy: int,
        *,
        steps: int = 8,
        ms: int = 160,
        norm: bool = False,
        rot: int | None = None,
    ) -> dict[str, Any]:
        if steps < 1 or steps > 240:
            raise PadUIUsageError(f"scroll --steps must be in 1..240, got {steps}")
        if ms < 16 or ms > 10000:
            raise PadUIUsageError(f"scroll --ms must be in 16..10000, got {ms}")
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx, sy = logical_to_sensor(x, y, rot_deg, norm=norm)
        out = self.serial_exec(
            f"touch scroll {sx} {sy} {int(dy)} {int(steps)} {int(ms)}",
            expect_re=r"\[hid\] scroll .* done",
            timeout=max(6.0, ms / 1000.0 + 4.0),
        )
        return {
            "ok": True,
            "action": "scroll",
            "logical": [x, y],
            "norm": norm,
            "dy": int(dy),
            "steps": int(steps),
            "ms": int(ms),
            "rotation_deg": rot_deg,
            "sensor": [sx, sy],
            "response": out,
        }

    def move(self, x: float, y: float, *, norm: bool = False, rot: int | None = None) -> dict[str, Any]:
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx, sy = logical_to_sensor(x, y, rot_deg, norm=norm)
        out = self.serial_exec(f"touch move {sx} {sy}", expect_re=r"\[hid\] move .* done", timeout=6.0)
        return {"ok": True, "action": "move", "logical": [x, y], "norm": norm, "rotation_deg": rot_deg, "sensor": [sx, sy], "response": out}

    def dblclick(self, x: float, y: float, *, norm: bool = False, rot: int | None = None) -> dict[str, Any]:
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx, sy = logical_to_sensor(x, y, rot_deg, norm=norm)
        out = self.serial_exec(f"touch dblclick {sx} {sy}", expect_re=r"\[hid\] dblclick .* done", timeout=6.0)
        return {"ok": True, "action": "dblclick", "logical": [x, y], "norm": norm, "rotation_deg": rot_deg, "sensor": [sx, sy], "response": out}

    def rclick(self, x: float, y: float, *, norm: bool = False, rot: int | None = None) -> dict[str, Any]:
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx, sy = logical_to_sensor(x, y, rot_deg, norm=norm)
        out = self.serial_exec(f"touch rclick {sx} {sy}", expect_re=r"\[hid\] rclick .* done", timeout=6.0)
        return {"ok": True, "action": "rclick", "logical": [x, y], "norm": norm, "rotation_deg": rot_deg, "sensor": [sx, sy], "response": out}

    def hold(
        self,
        x: float,
        y: float,
        *,
        ms: int = 500,
        norm: bool = False,
        rot: int | None = None,
    ) -> dict[str, Any]:
        if ms < 32 or ms > 5000:
            raise PadUIUsageError(f"hold --ms must be in 32..5000, got {ms}")
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx, sy = logical_to_sensor(x, y, rot_deg, norm=norm)
        out = self.serial_exec(
            f"touch hold {sx} {sy} {int(ms)}",
            expect_re=r"\[hid\] hold .* done",
            timeout=max(6.0, ms / 1000.0 + 4.0),
        )
        return {"ok": True, "action": "hold", "logical": [x, y], "norm": norm, "ms": int(ms), "rotation_deg": rot_deg, "sensor": [sx, sy], "response": out}

    def drag2(
        self,
        x1: float,
        y1: float,
        x2: float,
        y2: float,
        *,
        ms: int = 280,
        norm: bool = False,
        rot: int | None = None,
    ) -> dict[str, Any]:
        """Two-finger synchronous drag (direct 5-contact digitizer HID, ~120 Hz interpolation)."""
        if ms < 32 or ms > 5000:
            raise PadUIUsageError(f"drag2 --ms must be in 32..5000, got {ms}")
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx1, sy1 = logical_to_sensor(x1, y1, rot_deg, norm=norm)
        sx2, sy2 = logical_to_sensor(x2, y2, rot_deg, norm=norm)
        out = self.serial_exec(
            f"touch drag2 {sx1} {sy1} {sx2} {sy2} {int(ms)}",
            expect_re=r"\[hid\] drag2 .* done",
            timeout=max(6.0, ms / 1000.0 + 4.0),
        )
        return {
            "ok": True,
            "action": "drag2",
            "logical_from": [x1, y1],
            "logical_to": [x2, y2],
            "norm": norm,
            "ms": int(ms),
            "rotation_deg": rot_deg,
            "sensor_from": [sx1, sy1],
            "sensor_to": [sx2, sy2],
            "response": out,
        }

    def pinch(
        self,
        cx: float,
        cy: float,
        r1: float,
        r2: float,
        *,
        ms: int = 280,
        norm: bool = False,
        rot: int | None = None,
    ) -> dict[str, Any]:
        """Two-finger pinch/zoom centered at (cx, cy) from half-span radius r1 to r2.

        When `norm=True`, r1 and r2 are fractions of the short side (PANEL_MAX_X=1679,
        typically 0.05..0.40) and clamped to [0, min(sx, 1679 - sx)] so both contacts
        stay inside the sensor.
        """
        if ms < 32 or ms > 5000:
            raise PadUIUsageError(f"pinch --ms must be in 32..5000, got {ms}")
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        sx, sy = logical_to_sensor(cx, cy, rot_deg, norm=norm)
        max_r = min(sx, PANEL_MAX_X - sx)
        scale = float(PANEL_MAX_X) if norm else 1.0
        sr1 = _clamp_int(r1 * scale, 0, max_r)
        sr2 = _clamp_int(r2 * scale, 0, max_r)
        out = self.serial_exec(
            f"touch pinch {sx} {sy} {sr1} {sr2} {int(ms)}",
            expect_re=r"\[hid\] pinch .* done",
            timeout=max(6.0, ms / 1000.0 + 4.0),
        )
        return {
            "ok": True,
            "action": "pinch",
            "logical_center": [cx, cy],
            "radii": [r1, r2],
            "norm": norm,
            "ms": int(ms),
            "rotation_deg": rot_deg,
            "sensor_center": [sx, sy],
            "sensor_radii": [sr1, sr2],
            "response": out,
        }

    def swipe(
        self,
        direction: str,
        *,
        fingers: int = 1,
        cx: float = 0.5,
        cy: float = 0.5,
        distance: float = 0.4,
        spacing: float = 0.07,
        ms: int = 240,
        route: str | None = None,
        rot: int | None = None,
    ) -> dict[str, Any]:
        """Convenience 1..5-finger directional swipe in upright normalized coordinates.

        Uses `drag`/`drag2` when `fingers in (1, 2)` and `route is None` for backward
        compatibility; otherwise uses kernel `touch m0`/`mgo` (`multi_drag`) with exact
        perpendicular spacing in upright space and optional `route='hid'|'gest'`.
        """
        if fingers < 1 or fingers > MAX_CONTACTS:
            raise PadUIUsageError(f"swipe --fingers must be in 1..{MAX_CONTACTS}, got {fingers}")
        if fingers in (1, 2) and route is None:
            x1, y1, x2, y2 = swipe_endpoints(direction, cx=cx, cy=cy, distance=distance)
            if fingers == 2:
                res = self.drag2(x1, y1, x2, y2, ms=max(32, int(ms)), norm=True, rot=rot)
            else:
                res = self.drag(x1, y1, x2, y2, ms=int(ms), norm=True, rot=rot)
        else:
            eff_route = _validate_route(route or "hid")
            segs = multi_swipe_fingers(direction, fingers, cx=cx, cy=cy, distance=distance, spacing=spacing)
            res = self.multi_drag(segs, ms=int(ms), route=eff_route, norm=True, rot=rot)
        res["direction"] = direction.strip().lower()
        res["fingers"] = fingers
        return res

    def frame(
        self,
        contacts: list[Any],
        *,
        route: str = "hid",
        norm: bool = False,
        rot: int | None = None,
    ) -> dict[str, Any]:
        """Emit a single raw 0..5-finger touch frame (`touch frame <hid|gest> <n> [id x y ...]`).

        Pass an empty list `[]` to release all contacts.
        """
        r = _validate_route(route)
        if len(contacts) > MAX_CONTACTS:
            raise PadUIUsageError(f"frame supports at most {MAX_CONTACTS} contacts, got {len(contacts)}")
        rot_deg = 0 if not contacts else (self.get_rotation() if rot is None else normalize_rotation(rot))
        mapped: list[list[int]] = []
        parts = ["touch", "frame", r, str(len(contacts))]
        for i, item in enumerate(contacts):
            cid, x, y = _normalize_contact(item, i)
            if cid < 0 or cid > 9:
                raise PadUIUsageError(f"Contact id must be 0..9, got {cid}")
            sx, sy = logical_to_sensor(x, y, rot_deg, norm=norm)
            mapped.append([cid, sx, sy])
            parts += [str(cid), str(sx), str(sy)]
        cmd = " ".join(parts)
        flags = 1 if r == "gest" else 0
        out = self.serial_exec(cmd, expect_re=rf"\[hid\] frame \({len(contacts)},{flags}\) done", timeout=6.0)
        return {
            "ok": True,
            "action": "frame",
            "route": r,
            "count": len(contacts),
            "rotation_deg": rot_deg,
            "sensor_contacts": mapped,
            "response": out,
        }

    def release(self, *, route: str = "hid") -> dict[str, Any]:
        """Lift all synthetic contacts on `route` ('hid' or 'gest')."""
        return self.frame([], route=route)

    def multi_drag(
        self,
        fingers: list[Any],
        *,
        ms: int = 280,
        route: str = "hid",
        keep_down: bool = False,
        norm: bool = False,
        rot: int | None = None,
        _skip_stage: bool = False,
    ) -> dict[str, Any]:
        """1..5-finger simultaneous 120 Hz linear drag via staged `touch m0` + `touch mgo`.

        Each finger entry may be `(x1,y1,x2,y2)`, `(id,x1,y1,x2,y2)`,
        `{'id':0,'x1':...,'y1':...,'x2':...,'y2':...}`, or `'id:x1,y1:x2,y2'`.
        Set `keep_down=True` (`hid+`/`gest+`) to hold contacts down at the end for chaining.
        """
        r = _validate_route(route)
        if not fingers or len(fingers) > MAX_CONTACTS:
            raise PadUIUsageError(f"multi_drag requires 1..{MAX_CONTACTS} fingers, got {len(fingers)}")
        if ms < 8 or ms > 5000:
            raise PadUIUsageError(f"multi_drag --ms must be in 8..5000, got {ms}")
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        n = len(fingers)

        m0_parts = ["touch", "m0", str(n)]
        route_tok = f"{r}+" if keep_down else r
        mgo_parts = ["touch", "mgo", route_tok, str(int(ms))]
        sensor_fingers: list[dict[str, Any]] = []
        for i, item in enumerate(fingers):
            cid, x1, y1, x2, y2 = _normalize_finger_drag(item, i)
            if cid < 0 or cid > 9:
                raise PadUIUsageError(f"Contact id must be 0..9, got {cid}")
            sx1, sy1 = logical_to_sensor(x1, y1, rot_deg, norm=norm)
            sx2, sy2 = logical_to_sensor(x2, y2, rot_deg, norm=norm)
            m0_parts += [str(cid), str(sx1), str(sy1)]
            mgo_parts += [str(sx2), str(sy2)]
            sensor_fingers.append({"id": cid, "from": [sx1, sy1], "to": [sx2, sy2]})

        if not _skip_stage:
            self.serial_exec(" ".join(m0_parts), expect_re=rf"\[touch\] m0 n={n}", timeout=4.0)
        flags = (1 if r == "gest" else 0) | (2 if keep_down else 0)
        out = self.serial_exec(
            " ".join(mgo_parts),
            expect_re=rf"\[hid\] multi \({n},{flags}\) done",
            timeout=max(6.0, ms / 1000.0 + 4.0),
        )
        return {
            "ok": True,
            "action": "multi_drag",
            "route": r,
            "keep_down": keep_down,
            "fingers": n,
            "ms": int(ms),
            "rotation_deg": rot_deg,
            "sensor_fingers": sensor_fingers,
            "response": out,
        }

    def rotate(
        self,
        cx: float,
        cy: float,
        radius: float,
        start_deg: float,
        end_deg: float,
        *,
        ms: int = 360,
        segments: int = 6,
        route: str = "hid",
        norm: bool = False,
        rot: int | None = None,
    ) -> dict[str, Any]:
        """Two-finger circular rotation around (cx, cy) via chained `multi_drag` chords.

        Positive `end_deg - start_deg` rotates clockwise in upright screen space.
        When `norm=True`, `radius` is a fraction of the short side (`min(w, h)`) so the
        arc stays circular in physical pixels.
        """
        r = _validate_route(route)
        if segments < 1 or segments > 24:
            raise PadUIUsageError(f"rotate --segments must be in 1..24, got {segments}")
        if ms < 16 or ms > 5000:
            raise PadUIUsageError(f"rotate --ms must be in 16..5000, got {ms}")
        rot_deg = self.get_rotation() if rot is None else normalize_rotation(rot)
        lw, lh = logical_max(rot_deg)
        short = min(lw, lh)
        ccx = _clamp_float(cx, 0.0, 1.0) * lw if norm else float(cx)
        ccy = _clamp_float(cy, 0.0, 1.0) * lh if norm else float(cy)
        rad_px = float(radius) * short if norm else float(radius)
        if rad_px <= 0.0:
            raise PadUIUsageError(f"rotate radius must be > 0, got {radius}")

        def _pair(deg: float) -> tuple[tuple[float, float], tuple[float, float]]:
            a = math.radians(deg)
            dx = rad_px * math.cos(a)
            dy = rad_px * math.sin(a)
            return (ccx + dx, ccy + dy), (ccx - dx, ccy - dy)

        seg_ms = max(8, int(round(ms / segments)))
        held = False
        try:
            prev0, prev1 = _pair(start_deg)
            for s in range(1, segments + 1):
                cur_deg = start_deg + (end_deg - start_deg) * (s / segments)
                cur0, cur1 = _pair(cur_deg)
                keep = s < segments
                self.multi_drag(
                    [(0, prev0[0], prev0[1], cur0[0], cur0[1]), (1, prev1[0], prev1[1], cur1[0], cur1[1])],
                    ms=seg_ms,
                    route=r,
                    keep_down=keep,
                    norm=False,
                    rot=rot_deg,
                    _skip_stage=(s > 1),
                )
                held = keep
                prev0, prev1 = cur0, cur1
        except Exception:
            if held:
                try:
                    self.release(route=r)
                except Exception:
                    pass
            raise
        return {
            "ok": True,
            "action": "rotate",
            "route": r,
            "center": [cx, cy],
            "radius": radius,
            "start_deg": start_deg,
            "end_deg": end_deg,
            "ms": int(ms),
            "segments": segments,
            "rotation_deg": rot_deg,
        }

    def sim(self, gesture: str, *, allow_mode_change: bool = False) -> dict[str, Any]:
        """Run a built-in kernel gesture fed through `dispatchTouchFrameInternal()`.

        Valid gestures: move_tap, rclick, scroll, 3f_up, 4f_toggle, drag.
        Per L-07, `4f_toggle` is blocked unless `allow_mode_change=True`.
        """
        g = gesture.strip().lower()
        if g not in SIM_GESTURES:
            raise PadUIUsageError(f"Unknown sim gesture {gesture!r}; expected one of {SIM_GESTURES}")
        if g == "4f_toggle" and not allow_mode_change:
            raise PadUIUsageError(
                "Refusing `sim 4f_toggle` without allow_mode_change=True / --allow-mode-change (L-07)."
            )
        out = self.serial_exec(f"touch sim {g}", expect_re=r"\[hid\] simgest .* done", timeout=8.0)
        return {"ok": True, "action": "sim", "gesture": g, "response": out}

    def touch_perf(self) -> dict[str, Any]:
        """Read-only `touch perf` telemetry (120 Hz cadence, latency percentiles, palm/SPI stats)."""
        out = self.serial_exec("touch perf", expect_re=r"\[touch\] perf:", timeout=4.0)
        parsed = parse_touch_perf(out)
        parsed["raw"] = out
        return parsed

    def run_actions(
        self,
        actions: list[dict[str, Any]],
        *,
        stop_on_error: bool = True,
    ) -> dict[str, Any]:
        """Execute a sequence of declarative action dicts inside one PadUI session."""
        results: list[dict[str, Any]] = []
        ok_all = True
        t_start = time.monotonic()

        for idx, step in enumerate(actions):
            if not isinstance(step, dict) or "op" not in step:
                raise PadUIUsageError(f"Action #{idx} must be a dict with an 'op' key")
            op = str(step["op"]).strip().lower()
            t0 = time.monotonic()
            entry: dict[str, Any] = {"index": idx, "op": op}
            try:
                if op == "sleep":
                    dur = float(step["s"]) if "s" in step else float(step.get("ms", 0)) / 1000.0
                    if dur > 0:
                        time.sleep(dur)
                    entry["result"] = {"slept_s": dur}
                elif op == "repeat":
                    count = int(step.get("count", 1))
                    sub_actions = step.get("actions", [])
                    if count < 0 or not isinstance(sub_actions, list):
                        raise PadUIUsageError("repeat requires non-negative 'count' and list 'actions'")
                    reps = []
                    for _ in range(count):
                        reps.append(self.run_actions(sub_actions, stop_on_error=stop_on_error))
                    entry["result"] = {"count": count, "runs": reps}
                elif op == "tap":
                    entry["result"] = self.tap(step["x"], step["y"], norm=bool(step.get("norm", False)), rot=step.get("rot"))
                elif op == "move":
                    entry["result"] = self.move(step["x"], step["y"], norm=bool(step.get("norm", False)), rot=step.get("rot"))
                elif op == "dblclick":
                    entry["result"] = self.dblclick(step["x"], step["y"], norm=bool(step.get("norm", False)), rot=step.get("rot"))
                elif op == "rclick":
                    entry["result"] = self.rclick(step["x"], step["y"], norm=bool(step.get("norm", False)), rot=step.get("rot"))
                elif op == "hold":
                    entry["result"] = self.hold(step["x"], step["y"], ms=int(step.get("ms", 500)), norm=bool(step.get("norm", False)), rot=step.get("rot"))
                elif op == "drag":
                    entry["result"] = self.drag(step["x1"], step["y1"], step["x2"], step["y2"], ms=int(step.get("ms", 240)), norm=bool(step.get("norm", False)), rot=step.get("rot"))
                elif op == "drag2":
                    entry["result"] = self.drag2(step["x1"], step["y1"], step["x2"], step["y2"], ms=int(step.get("ms", 280)), norm=bool(step.get("norm", False)), rot=step.get("rot"))
                elif op == "pinch":
                    entry["result"] = self.pinch(step["cx"], step["cy"], step["r1"], step["r2"], ms=int(step.get("ms", 280)), norm=bool(step.get("norm", False)), rot=step.get("rot"))
                elif op == "swipe":
                    entry["result"] = self.swipe(
                        step["direction"],
                        fingers=int(step.get("fingers", 1)),
                        cx=float(step.get("cx", 0.5)),
                        cy=float(step.get("cy", 0.5)),
                        distance=float(step.get("distance", 0.4)),
                        spacing=float(step.get("spacing", 0.07)),
                        ms=int(step.get("ms", 240)),
                        route=step.get("route"),
                        rot=step.get("rot"),
                    )
                elif op == "frame":
                    entry["result"] = self.frame(
                        step.get("contacts", []),
                        route=str(step.get("route", "hid")),
                        norm=bool(step.get("norm", False)),
                        rot=step.get("rot"),
                    )
                elif op == "release":
                    entry["result"] = self.release(route=str(step.get("route", "hid")))
                elif op == "multi_drag":
                    entry["result"] = self.multi_drag(
                        step["fingers"],
                        ms=int(step.get("ms", 280)),
                        route=str(step.get("route", "hid")),
                        keep_down=bool(step.get("keep_down", False)),
                        norm=bool(step.get("norm", False)),
                        rot=step.get("rot"),
                    )
                elif op == "rotate":
                    entry["result"] = self.rotate(
                        step["cx"],
                        step["cy"],
                        step["radius"],
                        step["start_deg"],
                        step["end_deg"],
                        ms=int(step.get("ms", 360)),
                        segments=int(step.get("segments", 6)),
                        route=str(step.get("route", "hid")),
                        norm=bool(step.get("norm", False)),
                        rot=step.get("rot"),
                    )
                elif op == "scroll":
                    entry["result"] = self.scroll(
                        step["x"],
                        step["y"],
                        int(step["dy"]),
                        steps=int(step.get("steps", 8)),
                        ms=int(step.get("ms", 160)),
                        norm=bool(step.get("norm", False)),
                        rot=step.get("rot"),
                    )
                elif op == "sim":
                    entry["result"] = self.sim(step["gesture"], allow_mode_change=bool(step.get("allow_mode_change", False)))
                elif op == "key":
                    entry["result"] = self.key(step["combo"])
                elif op == "raw_key":
                    entry["result"] = self.raw_key(step["mods"], step["usage"])
                elif op == "cons":
                    entry["result"] = self.cons(step["key"])
                elif op == "type":
                    entry["result"] = self.type_text(step["text"])
                elif op == "enter":
                    entry["result"] = self.enter(step.get("text"))
                elif op == "clear":
                    entry["result"] = self.clear_keys()
                elif op == "wake":
                    entry["result"] = self.wake()
                elif op == "kbd_toggle":
                    entry["result"] = self.kbd_toggle()
                elif op == "paste":
                    entry["result"] = self.paste(step["text"], wait=float(step.get("wait", 0.08)))
                elif op == "open":
                    entry["result"] = self.open_target(step["target"], as_app=bool(step.get("app", False)))
                elif op == "wait_app":
                    entry["result"] = self.wait_app(step["name"], timeout=float(step.get("timeout", 10.0)), interval=float(step.get("interval", 0.5)), regex=bool(step.get("regex", False)))
                elif op == "wait_frame_change":
                    entry["result"] = self.wait_frame_change(timeout=float(step.get("timeout", 10.0)), interval=float(step.get("interval", 0.25)), roi=step.get("roi"))
                elif op == "shot":
                    entry["result"] = self.shot(step["out"], raw=bool(step.get("raw", False)), scale=int(step.get("scale", 2)), roi=step.get("roi"))
                elif op == "fb_hash":
                    entry["result"] = self.fb_hash(roi=step.get("roi"))
                elif op == "frontmost":
                    entry["result"] = self.frontmost()
                elif op == "touch_perf":
                    entry["result"] = self.touch_perf()
                elif op == "kbd_status":
                    entry["result"] = self.kbd_status()
                else:
                    raise PadUIUsageError(f"Unknown action op in run_actions: {op!r}")
                entry["ok"] = True
            except Exception as exc:
                entry["ok"] = False
                entry["error"] = str(exc)
                ok_all = False
                entry["elapsed_ms"] = round((time.monotonic() - t0) * 1000.0, 1)
                results.append(entry)
                if stop_on_error:
                    break
                continue
            entry["elapsed_ms"] = round((time.monotonic() - t0) * 1000.0, 1)
            results.append(entry)

        return {
            "ok": ok_all,
            "steps_run": len(results),
            "steps_total": len(actions),
            "elapsed_ms": round((time.monotonic() - t_start) * 1000.0, 1),
            "results": results,
        }

    # ── Apps & Aqua GUI Session ─────────────────────────────────────────────

    def open_target(self, target: str, *, as_app: bool = False) -> dict[str, Any]:
        """Open a URL, file path, or application in the tablet Aqua session."""
        t = target.strip()
        if not t:
            raise PadUIUsageError("open target cannot be empty")
        is_url = bool(_URL_RE.match(t))
        is_path = t.startswith("/") or t.startswith("~")
        use_app = as_app or (not is_url and not is_path)
        if use_app:
            cmd = f"open -a {shlex.quote(t)}"
        else:
            cmd = f"open {shlex.quote(t)}"
        self._ssh_check(cmd, timeout=15.0, desc=f"open {t}")
        return {"ok": True, "target": t, "mode": "app" if use_app else "open"}

    def frontmost(self) -> dict[str, Any]:
        """Return frontmost application name, bundle id, pid, and front window title (if permitted)."""
        script = (
            'FRONT=$(/usr/bin/lsappinfo front 2>/dev/null || true); '
            'INFO=$(/usr/bin/lsappinfo info "$FRONT" 2>/dev/null | head -n 8 || true); '
            'printf "%s\\n---WIN---\\n" "$INFO"; '
            '/usr/bin/osascript -e \'tell application "System Events" to try\' '
            '-e \'name of front window of (first application process whose frontmost is true)\' '
            '-e \'on error\' -e \'""\' -e \'end try\' 2>/dev/null || true'
        )
        out = self._ssh_check(script, timeout=10.0, desc="frontmost")
        info_part, _, win_part = out.partition("---WIN---")
        app = None
        bundle_id = None
        pid: int | None = None
        m_name = re.search(r'"LSDisplayName"\s*=\s*"([^"]*)"', info_part)
        if m_name:
            app = m_name.group(1)
        else:
            m_hdr = re.search(r'^\s*"([^"]+)"\s+ASN:', info_part, re.M)
            if m_hdr:
                app = m_hdr.group(1)
        m_bid = re.search(r'(?:"CFBundleIdentifier"|bundleID)\s*=\s*"([^"]*)"', info_part)
        if m_bid:
            bundle_id = m_bid.group(1)
        m_pid = re.search(r'(?:"pid"|\bpid)\s*=\s*(\d+)', info_part)
        if m_pid:
            pid = int(m_pid.group(1))
        window = win_part.strip() or None
        if not app:
            # Fallback to osascript app name if lsappinfo returned nothing.
            rc, oa, _ = self.ssh_exec(
                '/usr/bin/osascript -e \'tell application "System Events" to name of first application process whose frontmost is true\' 2>/dev/null || true',
                timeout=6.0,
            )
            if rc == 0 and oa.strip():
                app = oa.strip()
        return {
            "app": app,
            "bundle_id": bundle_id,
            "pid": pid,
            "window": window,
        }

    def agent_snap(self) -> dict[str, Any]:
        """Run `opd-agent snap` (or lightweight inline fallback) for daemon PIDs & .ips count."""
        rc, out, _ = self.ssh_exec(
            "if [ -x /Users/macos/bin/opd-agent ]; then /Users/macos/bin/opd-agent snap; "
            "elif [ -x /usr/local/bin/opd-agent ]; then /usr/local/bin/opd-agent snap; "
            "else echo '__NO_AGENT__'; fi",
            timeout=10.0,
        )
        if rc == 0 and "__NO_AGENT__" not in out:
            line = out.strip().splitlines()[-1] if out.strip() else ""
            if line.startswith("{"):
                try:
                    return json.loads(line)
                except json.JSONDecodeError:
                    pass
        # Lightweight inline fallback matching tools/tablet/opd-agent.sh schema.
        fallback_cmd = (
            'PIDS=""; '
            'for p in WindowServer loginwindow airportd bluetoothd coreaudiod ControlCenter OPDTouchControl; do '
            '  pid="$(pgrep -x "$p" 2>/dev/null | head -n 1)"; PIDS="${PIDS}\\"$p\\":${pid:-0},"; '
            'done; '
            'IPS="$(ls -1 /Library/Logs/DiagnosticReports/*.ips /Users/macos/Library/Logs/DiagnosticReports/*.ips 2>/dev/null | wc -l | tr -d " ")"; '
            'printf "{\\"pids\\":{%s},\\"ips_count\\":%s,\\"fallback\\":true}\\n" "${PIDS%,}" "${IPS:-0}"'
        )
        out2 = self._ssh_check(fallback_cmd, timeout=10.0, desc="agent_snap fallback")
        return json.loads(out2.strip().splitlines()[-1])

    # ── Automation Wait / Assertion Primitives ──────────────────────────────

    def wait_app(
        self,
        name: str,
        *,
        timeout: float = 10.0,
        interval: float = 0.5,
        regex: bool = False,
    ) -> dict[str, Any]:
        """Poll `frontmost()` until frontmost app matches `name` (case-insensitive substring or regex)."""
        rx = re.compile(name, re.IGNORECASE) if regex else None
        needle = name.lower()
        start = time.monotonic()
        deadline = start + max(0.0, timeout)
        attempts = 0
        last_info: dict[str, Any] = {}

        while True:
            attempts += 1
            last_info = self.frontmost()
            app = (last_info.get("app") or "").strip()
            bundle = (last_info.get("bundle_id") or "").strip()
            matched = (
                bool(rx.search(app) or (bundle and rx.search(bundle)))
                if rx
                else (needle in app.lower() or (bool(bundle) and needle in bundle.lower()))
            )
            if matched:
                return {
                    "matched": True,
                    "target": name,
                    "frontmost": last_info,
                    "attempts": attempts,
                    "elapsed_s": round(time.monotonic() - start, 3),
                }
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise PadUITimeoutError(
                    f"Timed out after {timeout:.1f}s ({attempts} attempts) waiting for app {name!r}; "
                    f"last frontmost={last_info.get('app')!r}"
                )
            time.sleep(min(max(0.05, interval), rem))

    def wait_frame_change(
        self,
        *,
        timeout: float = 10.0,
        interval: float = 0.25,
        roi: str | tuple[int, int, int, int] | None = None,
        baseline_hash: str | None = None,
    ) -> dict[str, Any]:
        """Poll kernel `fb hash` until the 64-bit framebuffer hash changes."""
        start = time.monotonic()
        deadline = start + max(0.0, timeout)
        base = baseline_hash.lower() if baseline_hash else self.fb_hash(roi=roi)["hash"]
        polls = 0
        last = {"hash": base}

        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise PadUITimeoutError(
                    f"Timed out after {timeout:.1f}s ({polls} polls) waiting for frame change from {base}"
                )
            time.sleep(min(max(0.05, interval), rem))
            polls += 1
            last = self.fb_hash(roi=roi)
            if last["hash"] != base:
                return {
                    "changed": True,
                    "before_hash": base,
                    "after_hash": last["hash"],
                    "luma": last.get("luma"),
                    "flip": last.get("flip"),
                    "polls": polls,
                    "elapsed_s": round(time.monotonic() - start, 3),
                }

    # ── Evidence Bundle ─────────────────────────────────────────────────────

    def capture_evidence(
        self,
        out_dir: str | Path,
        *,
        name: str = "evidence",
        scale: int = 2,
        error: str | None = None,
    ) -> dict[str, Any]:
        """Best-effort capture of screen.png + frontmost.json + agent_snap.json + meta.json."""
        d = Path(out_dir)
        d.mkdir(parents=True, exist_ok=True)
        meta: dict[str, Any] = {
            "name": name,
            "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
            "error": error,
            "files": {},
            "errors": {},
        }

        # 1. Upright screenshot (read directly by multimodal LLM)
        png_path = d / "screen.png"
        try:
            snap = self.shot(png_path, scale=scale)
            meta["shot"] = snap
            meta["files"]["screen"] = str(png_path.resolve())
        except Exception as exc:
            meta["errors"]["shot"] = str(exc)

        # 2. Frontmost app
        try:
            fm = self.frontmost()
            fm_path = d / "frontmost.json"
            fm_path.write_text(json.dumps(fm, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
            meta["frontmost"] = fm
            meta["files"]["frontmost"] = str(fm_path.resolve())
        except Exception as exc:
            meta["errors"]["frontmost"] = str(exc)

        # 3. Daemon PIDs & .ips count
        try:
            ag = self.agent_snap()
            ag_path = d / "agent_snap.json"
            ag_path.write_text(json.dumps(ag, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
            meta["agent_snap"] = ag
            meta["files"]["agent_snap"] = str(ag_path.resolve())
        except Exception as exc:
            meta["errors"]["agent_snap"] = str(exc)

        # 4. Read-only touch mode & rotation
        try:
            meta["touch_mode"] = self.get_touch_mode()
        except Exception as exc:
            meta["errors"]["touch_mode"] = str(exc)

        meta_path = d / "meta.json"
        meta_path.write_text(json.dumps(meta, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        meta["files"]["meta"] = str(meta_path.resolve())
        return meta


# ── CLI ─────────────────────────────────────────────────────────────────────

def _add_common_flags(parser: argparse.ArgumentParser, *, suppress_defaults: bool = False) -> None:
    def _kw(default: Any, **extra: Any) -> dict[str, Any]:
        if suppress_defaults:
            extra["default"] = argparse.SUPPRESS
        else:
            extra["default"] = default
        return extra

    parser.add_argument("--host", **_kw(None), help="Override SSH target (e.g. macos@<pad-ip> or fe80::...%%en5)")
    parser.add_argument("--port", **_kw(None), help="Override serial port path (default auto-detect OPD2515)")
    parser.add_argument(
        "--lease-wait",
        type=float,
        **_kw(float(os.environ.get("OPD_LEASE_WAIT_SEC", "30"))),
        help="Max seconds to wait in device_lease FIFO queue (default 30)",
    )
    parser.add_argument("--lease-try", action="store_true", **_kw(False), help="Fail immediately (exit 75) if lease is busy")
    parser.add_argument("--no-lease", action="store_true", **_kw(False), help="Skip device_lease lock (emergency/debugging only)")
    parser.add_argument(
        "--lease-mode",
        choices=("shared-ro", "exclusive-ui", "exclusive-boot"),
        **_kw(None),
        help="Override device_lease mode (default: auto per subcommand)",
    )
    parser.add_argument("--rot", type=int, choices=VALID_ROTATIONS, **_kw(None), help="Override detected screen rotation (0/90/180/270)")
    parser.add_argument("--json", action="store_true", **_kw(False), help="Emit structured JSON to stdout")
    parser.add_argument("--verbose", "-v", action="store_true", **_kw(False), help="Log diagnostic details to stderr")


def build_parser() -> argparse.ArgumentParser:
    root = argparse.ArgumentParser(
        prog="pad_ui.py",
        description="Unified host-side macOS GUI automation CLI for OPPO Pad Mini (OPD2515).",
    )
    _add_common_flags(root, suppress_defaults=False)

    common_sub = argparse.ArgumentParser(add_help=False)
    _add_common_flags(common_sub, suppress_defaults=True)

    sub = root.add_subparsers(dest="command", required=True)

    sub.add_parser("status", parents=[common_sub], help="Show serial, en1 SSH, device_lease, rotation, and touch mode")

    p_shot = sub.add_parser("shot", parents=[common_sub], help="Capture screenshot via `fb snap` (auto-rotated upright PNG)")
    p_shot.add_argument("out", help="Output PNG path")
    p_shot.add_argument("--raw", action="store_true", help="Keep raw portrait framebuffer orientation (skip sips rotation)")
    p_shot.add_argument("--scale", type=int, default=2, help="Downscale factor 1..8 (default: 2 = 1260x840; use 4 for faster preview)")
    p_shot.add_argument("--roi", default=None, help="Raw portrait ROI x,y,w,h (disables auto-rotation)")

    p_key = sub.add_parser("key", parents=[common_sub], help="Send kernel HID key or combo (e.g. enter, cmd+t, cmd+space)")
    p_key.add_argument("combo", help="Key combo understood by `kbd key`")

    p_type = sub.add_parser("type", parents=[common_sub], help="Type printable ASCII text via `kbd type`")
    p_type.add_argument("text", help="Printable ASCII text (no newlines)")

    p_enter = sub.add_parser("enter", parents=[common_sub], help="Type optional printable ASCII text then press Return")
    p_enter.add_argument("text", nargs="?", default=None, help="Optional printable ASCII text")

    sub.add_parser("clear", parents=[common_sub], help="Release all held HID keys/modifiers (`kbd clear`)")
    sub.add_parser("wake", parents=[common_sub], help="Wake tablet display (`kbd wake`)")
    sub.add_parser("kbd-toggle", parents=[common_sub], help="Toggle virtual keyboard (`kbd toggle`)")
    sub.add_parser("kbd-status", parents=[common_sub], help="Show kernel HID keyboard & inject telemetry")

    p_rk = sub.add_parser("raw-key", parents=[common_sub], help="Send raw HID modifier + usage hex byte (`kbd raw`)")
    p_rk.add_argument("mods", help="Modifier byte in hex (e.g. 08 for Cmd, 02 for Shift)")
    p_rk.add_argument("usage", help="HID usage byte in hex (e.g. 2c for Space)")

    p_cons = sub.add_parser("cons", parents=[common_sub], help="Send HID Consumer key (vol+, vol-, mute, br+, br-, play_pause, pwr, or hex)")
    p_cons.add_argument("key", help="Alias or hex usage 0..3ff")

    p_paste = sub.add_parser("paste", parents=[common_sub], help="Paste UTF-8 text via SSH `pbcopy` + `Cmd+V` (use `-` for stdin)")
    p_paste.add_argument("text", help="Text to paste, or `-` to read from stdin")
    p_paste.add_argument("--wait", type=float, default=0.08, help="Delay between pbcopy and Cmd+V in seconds (default 0.08)")

    p_tap = sub.add_parser("tap", parents=[common_sub], help="Tap upright screen coordinate (auto-mapped to 1680x2520 sensor)")
    p_tap.add_argument("x", type=float)
    p_tap.add_argument("y", type=float)
    p_tap.add_argument("--norm", action="store_true", help="Interpret coordinates as normalized 0..1")

    p_drag = sub.add_parser("drag", parents=[common_sub], help="Drag between upright screen coordinates")
    p_drag.add_argument("x1", type=float)
    p_drag.add_argument("y1", type=float)
    p_drag.add_argument("x2", type=float)
    p_drag.add_argument("y2", type=float)
    p_drag.add_argument("--ms", type=int, default=240, help="Duration in ms (16..5000, default 240)")
    p_drag.add_argument("--norm", action="store_true", help="Interpret coordinates as normalized 0..1")

    p_scroll = sub.add_parser("scroll", parents=[common_sub], help="Scroll at upright screen coordinate")
    p_scroll.add_argument("x", type=float)
    p_scroll.add_argument("y", type=float)
    p_scroll.add_argument("dy", type=int, help="Scroll delta per step (negative = down, positive = up)")
    p_scroll.add_argument("--steps", type=int, default=8, help="Number of scroll steps (1..240, default 8)")
    p_scroll.add_argument("--ms", type=int, default=160, help="Total duration in ms (16..10000, default 160)")
    p_scroll.add_argument("--norm", action="store_true", help="Interpret coordinates as normalized 0..1")

    for name, desc in (
        ("move", "Move pointer to upright screen coordinate"),
        ("dblclick", "Double-click at upright screen coordinate"),
        ("rclick", "Right-click at upright screen coordinate"),
    ):
        pm = sub.add_parser(name, parents=[common_sub], help=desc)
        pm.add_argument("x", type=float)
        pm.add_argument("y", type=float)
        pm.add_argument("--norm", action="store_true", help="Interpret coordinates as normalized 0..1")

    p_hold = sub.add_parser("hold", parents=[common_sub], help="Long-press at upright screen coordinate")
    p_hold.add_argument("x", type=float)
    p_hold.add_argument("y", type=float)
    p_hold.add_argument("--ms", type=int, default=500, help="Hold duration in ms (32..5000, default 500)")
    p_hold.add_argument("--norm", action="store_true", help="Interpret coordinates as normalized 0..1")

    p_d2 = sub.add_parser("drag2", parents=[common_sub], help="Two-finger synchronous drag (direct digitizer HID)")
    p_d2.add_argument("x1", type=float)
    p_d2.add_argument("y1", type=float)
    p_d2.add_argument("x2", type=float)
    p_d2.add_argument("y2", type=float)
    p_d2.add_argument("--ms", type=int, default=280, help="Duration in ms (32..5000, default 280)")
    p_d2.add_argument("--norm", action="store_true", help="Interpret coordinates as normalized 0..1")

    p_pinch = sub.add_parser("pinch", parents=[common_sub], help="Two-finger pinch/zoom from radius r1 to r2")
    p_pinch.add_argument("cx", type=float)
    p_pinch.add_argument("cy", type=float)
    p_pinch.add_argument("r1", type=float, help="Start half-span radius (px, or fraction of 1679 with --norm)")
    p_pinch.add_argument("r2", type=float, help="End half-span radius (px, or fraction of 1679 with --norm)")
    p_pinch.add_argument("--ms", type=int, default=280, help="Duration in ms (32..5000, default 280)")
    p_pinch.add_argument("--norm", action="store_true", help="Interpret center and radii as normalized")

    p_sw = sub.add_parser("swipe", parents=[common_sub], help="1..5-finger directional swipe (upright normalized)")
    p_sw.add_argument("direction", choices=SWIPE_DIRECTIONS)
    p_sw.add_argument("--fingers", type=int, choices=(1, 2, 3, 4, 5), default=1, help="Number of fingers 1..5 (default 1)")
    p_sw.add_argument("--cx", type=float, default=0.5, help="Center X in 0..1 (default 0.5)")
    p_sw.add_argument("--cy", type=float, default=0.5, help="Center Y in 0..1 (default 0.5)")
    p_sw.add_argument("--distance", type=float, default=0.4, help="Swipe length in (0, 1] (default 0.4)")
    p_sw.add_argument("--spacing", type=float, default=0.07, help="Perpendicular finger spacing in 0..1 for >=3 fingers or explicit --route (default 0.07)")
    p_sw.add_argument("--ms", type=int, default=240, help="Duration in ms (default 240)")
    p_sw.add_argument("--route", choices=TOUCH_ROUTES, default=None, help="Force 'hid' (direct) or 'gest' (recognizer) via touch m0/mgo")

    p_fr = sub.add_parser("frame", parents=[common_sub], help="Emit raw 0..5-finger touch frame (empty = release all)")
    p_fr.add_argument("route", choices=TOUCH_ROUTES)
    p_fr.add_argument("contacts", nargs="*", help="Contacts as 'x,y' or 'id:x,y' (0..5 items)")
    p_fr.add_argument("--norm", action="store_true", help="Interpret coordinates as normalized 0..1")

    p_rel = sub.add_parser("release", parents=[common_sub], help="Lift all synthetic contacts on hid or gest route")
    p_rel.add_argument("--route", choices=TOUCH_ROUTES, default="hid")

    p_md = sub.add_parser("multi-drag", parents=[common_sub], help="1..5-finger simultaneous 120 Hz linear drag (touch m0/mgo)")
    p_md.add_argument("route", choices=TOUCH_ROUTES)
    p_md.add_argument("fingers", nargs="+", help="Fingers as 'x1,y1:x2,y2' or 'id:x1,y1:x2,y2' (1..5 items)")
    p_md.add_argument("--ms", type=int, default=280, help="Duration in ms (8..5000, default 280)")
    p_md.add_argument("--keep-down", action="store_true", help="Keep contacts held down at end for chaining")
    p_md.add_argument("--norm", action="store_true", help="Interpret coordinates as normalized 0..1")

    p_rot = sub.add_parser("rotate", parents=[common_sub], help="Two-finger circular rotation around (cx, cy)")
    p_rot.add_argument("cx", type=float)
    p_rot.add_argument("cy", type=float)
    p_rot.add_argument("radius", type=float, help="Radius (px, or fraction of short side with --norm)")
    p_rot.add_argument("start_deg", type=float)
    p_rot.add_argument("end_deg", type=float)
    p_rot.add_argument("--ms", type=int, default=360, help="Total duration in ms (default 360)")
    p_rot.add_argument("--segments", type=int, default=6, help="Chord segments 1..24 (default 6)")
    p_rot.add_argument("--route", choices=TOUCH_ROUTES, default="hid")
    p_rot.add_argument("--norm", action="store_true", help="Interpret center and radius as normalized")

    p_sim = sub.add_parser("sim", parents=[common_sub], help="Run built-in kernel gesture (routes through gesture recognizer)")
    p_sim.add_argument("gesture", choices=SIM_GESTURES)
    p_sim.add_argument("--allow-mode-change", action="store_true", help="Required for 4f_toggle (L-07 guard)")

    sub.add_parser("touch-perf", parents=[common_sub], help="Show kernel `touch perf` 120 Hz telemetry")

    p_run = sub.add_parser("run", parents=[common_sub], help="Execute JSON action script inside one PadUI session")
    p_run.add_argument("file", help="Path to JSON file containing a list of action dicts, or `-` for stdin")
    p_run.add_argument("--continue-on-error", action="store_true", help="Do not stop on the first failing step")

    p_clip = sub.add_parser("clip", parents=[common_sub], help="Read or write tablet clipboard via SSH")
    clip_sub = p_clip.add_subparsers(dest="clip_action", required=True)
    clip_sub.add_parser("get", parents=[common_sub], help="Print tablet clipboard (`pbpaste`)")
    p_clip_set = clip_sub.add_parser("set", parents=[common_sub], help="Set tablet clipboard (`pbcopy`); reads stdin if omitted or `-`")
    p_clip_set.add_argument("text", nargs="?", default=None)

    p_ca = sub.add_parser("copy-all", parents=[common_sub], help="Send Cmd+A, Cmd+C, and return clipboard text")
    p_ca.add_argument("--wait", type=float, default=0.3, help="Wait seconds after Cmd+C before pbpaste (default 0.3)")

    p_open = sub.add_parser("open", parents=[common_sub], help="Open URL, path, or app on tablet")
    p_open.add_argument("target", help="URL (https://...), path (/...), or app name (e.g. 'Google Chrome')")
    p_open.add_argument("--app", action="store_true", help="Force `open -a`")

    sub.add_parser("frontmost", parents=[common_sub], help="Show frontmost app, bundle ID, PID, and window title")

    p_ssh = sub.add_parser("ssh", help="Run a command on tablet via auto-discovered SSH target")
    p_ssh.add_argument("--timeout", type=float, default=30.0, help="SSH command timeout in seconds (default 30)")
    p_ssh.add_argument("cmd", nargs=argparse.REMAINDER, help="Command and arguments to execute on tablet")

    p_fh = sub.add_parser("fb-hash", parents=[common_sub], help="Read kernel framebuffer 64-bit hash")
    p_fh.add_argument("--roi", default=None, help="Raw portrait ROI x,y,w,h")

    p_wa = sub.add_parser("wait-app", parents=[common_sub], help="Poll frontmost app until it matches name")
    p_wa.add_argument("name", help="App name substring (or regex with --regex)")
    p_wa.add_argument("--timeout", type=float, default=10.0, help="Timeout seconds (default 10)")
    p_wa.add_argument("--interval", type=float, default=0.5, help="Poll interval seconds (default 0.5)")
    p_wa.add_argument("--regex", action="store_true", help="Treat name as a regex")

    p_wf = sub.add_parser("wait-frame-change", parents=[common_sub], help="Poll `fb hash` until the screen frame changes")
    p_wf.add_argument("--timeout", type=float, default=10.0, help="Timeout seconds (default 10)")
    p_wf.add_argument("--interval", type=float, default=0.25, help="Poll interval seconds (default 0.25)")
    p_wf.add_argument("--roi", default=None, help="Raw portrait ROI x,y,w,h")

    p_ev = sub.add_parser("evidence", parents=[common_sub], help="Capture lightweight evidence bundle (screen+frontmost+agent_snap)")
    p_ev.add_argument("out_dir", help="Directory to store evidence files")
    p_ev.add_argument("--name", default="evidence", help="Label recorded in meta.json")
    p_ev.add_argument("--scale", type=int, default=2, help="fb snap downscale 1..8 (default 2)")
    p_ev.add_argument("--error", default=None, help="Optional error message to record in meta.json")

    return root


def _default_lease_mode(args: argparse.Namespace) -> str:
    if args.lease_mode:
        return args.lease_mode
    if args.command in ("frontmost", "wait-app", "ssh"):
        return "shared-ro"
    if args.command == "clip" and args.clip_action == "get":
        return "shared-ro"
    return "exclusive-ui"


def _emit_json(payload: Any) -> None:
    print(json.dumps(payload, ensure_ascii=False, indent=2))


def _print_status_human(st: dict[str, Any]) -> None:
    ser = st["serial"]
    ssh = st["ssh"]
    leases = st["lease"].get("leases", [])
    queue = st["lease"].get("queue", [])
    ser_state = "ok" if ser.get("responsive") else (ser.get("skipped") or ("present-unresponsive" if ser.get("present") else "absent"))
    print(f"serial:     {ser.get('port') or '-'} ({ser_state})")
    print(f"ssh:        {ssh.get('target') or '-'} ({'ok' if ssh.get('reachable') else 'unreachable'})")
    bld = st.get("build") or {}
    cmp_res = st.get("image_match") or {}
    if bld:
        tag = f" [{str(cmp_res.get('status', '')).upper()}]" if cmp_res.get("status") else ""
        print(
            f"build:      {bld.get('build_id', 'unknown')} "
            f"boot={bld.get('boot', '?')}({bld.get('slot', '?')}) "
            f"built={bld.get('built', '?')}{tag}"
        )
        if cmp_res.get("status") == "mismatch":
            print(f"WARNING:    {'; '.join(str(r) for r in cmp_res.get('reasons', []))}")
    print(f"rotation:   {st['rotation_deg']} deg" if st["rotation_deg"] is not None else "rotation:   unknown")
    print(f"touch_mode: {st['touch_mode'] or 'unknown'}")
    if leases:
        holders = ", ".join(f"{l.get('owner')}({l.get('mode')}, pid={l.get('pid')})" for l in leases)
        print(f"lease:      busy [{holders}] queue={len(queue)}")
    else:
        print(f"lease:      free (queue={len(queue)})")


def _dispatch(pad: PadUI, args: argparse.Namespace, *, allow_serial_in_status: bool = True) -> int:
    cmd = args.command
    as_json = bool(args.json)

    if cmd == "status":
        st = pad.status(allow_serial=allow_serial_in_status)
        if as_json:
            _emit_json(st)
        else:
            _print_status_human(st)
        return EXIT_OK

    if cmd == "shot":
        res = pad.shot(args.out, raw=args.raw, scale=args.scale, roi=args.roi)
        if as_json:
            _emit_json(res)
        else:
            print(
                f"OK: {res['path']} ({res['width']}x{res['height']} scale={res['scale']} "
                f"rot={res['rotation_deg']}deg sips={res['sips_rotated_deg']}deg "
                f"crc32={res['crc32']} {res['capture_ms']}ms)"
            )
        return EXIT_OK

    if cmd == "key":
        res = pad.key(args.combo)
        _emit_json(res) if as_json else print(res["response"] or "OK")
        return EXIT_OK

    if cmd == "type":
        res = pad.type_text(args.text)
        _emit_json(res) if as_json else print(res["response"] or "OK")
        return EXIT_OK

    if cmd == "enter":
        res = pad.enter(args.text)
        _emit_json(res) if as_json else print(res["response"] or "OK")
        return EXIT_OK

    if cmd == "clear":
        res = pad.clear_keys()
        _emit_json(res) if as_json else print(res["response"] or "OK")
        return EXIT_OK

    if cmd == "wake":
        res = pad.wake()
        _emit_json(res) if as_json else print(res["response"] or "OK")
        return EXIT_OK

    if cmd == "paste":
        text = sys.stdin.read() if args.text == "-" else args.text
        res = pad.paste(text, wait=args.wait)
        _emit_json(res) if as_json else print(f"OK: pasted {res['bytes']} bytes")
        return EXIT_OK

    if cmd == "tap":
        res = pad.tap(args.x, args.y, norm=args.norm)
        _emit_json(res) if as_json else print(f"OK: tap logical={res['logical']} (rot={res['rotation_deg']}) -> sensor={res['sensor']}")
        return EXIT_OK

    if cmd == "drag":
        res = pad.drag(args.x1, args.y1, args.x2, args.y2, ms=args.ms, norm=args.norm)
        _emit_json(res) if as_json else print(
            f"OK: drag {res['logical_from']}->{res['logical_to']} (rot={res['rotation_deg']}, {res['ms']}ms) "
            f"-> sensor {res['sensor_from']}->{res['sensor_to']}"
        )
        return EXIT_OK

    if cmd == "scroll":
        res = pad.scroll(args.x, args.y, args.dy, steps=args.steps, ms=args.ms, norm=args.norm)
        _emit_json(res) if as_json else print(
            f"OK: scroll {res['logical']} dy={res['dy']} steps={res['steps']} (rot={res['rotation_deg']}) -> sensor={res['sensor']}"
        )
        return EXIT_OK

    if cmd in ("move", "dblclick", "rclick"):
        res = getattr(pad, cmd)(args.x, args.y, norm=args.norm)
        _emit_json(res) if as_json else print(f"OK: {cmd} logical={res['logical']} (rot={res['rotation_deg']}) -> sensor={res['sensor']}")
        return EXIT_OK

    if cmd == "hold":
        res = pad.hold(args.x, args.y, ms=args.ms, norm=args.norm)
        _emit_json(res) if as_json else print(f"OK: hold logical={res['logical']} ({res['ms']}ms, rot={res['rotation_deg']}) -> sensor={res['sensor']}")
        return EXIT_OK

    if cmd == "drag2":
        res = pad.drag2(args.x1, args.y1, args.x2, args.y2, ms=args.ms, norm=args.norm)
        _emit_json(res) if as_json else print(
            f"OK: drag2 {res['logical_from']}->{res['logical_to']} (rot={res['rotation_deg']}, {res['ms']}ms) "
            f"-> sensor {res['sensor_from']}->{res['sensor_to']}"
        )
        return EXIT_OK

    if cmd == "pinch":
        res = pad.pinch(args.cx, args.cy, args.r1, args.r2, ms=args.ms, norm=args.norm)
        _emit_json(res) if as_json else print(
            f"OK: pinch center={res['logical_center']} r={res['radii']} (rot={res['rotation_deg']}, {res['ms']}ms) "
            f"-> sensor={res['sensor_center']} r={res['sensor_radii']}"
        )
        return EXIT_OK

    if cmd == "swipe":
        res = pad.swipe(
            args.direction,
            fingers=args.fingers,
            cx=args.cx,
            cy=args.cy,
            distance=args.distance,
            spacing=args.spacing,
            ms=args.ms,
            route=args.route,
        )
        _emit_json(res) if as_json else print(
            f"OK: swipe {res['direction']} fingers={res['fingers']} ({res['ms']}ms, rot={res['rotation_deg']})"
        )
        return EXIT_OK

    if cmd == "frame":
        res = pad.frame(args.contacts, route=args.route, norm=args.norm)
        _emit_json(res) if as_json else print(f"OK: frame route={res['route']} count={res['count']} contacts={res['sensor_contacts']}")
        return EXIT_OK

    if cmd == "release":
        res = pad.release(route=args.route)
        _emit_json(res) if as_json else print(f"OK: release route={res['route']}")
        return EXIT_OK

    if cmd == "multi-drag":
        res = pad.multi_drag(args.fingers, ms=args.ms, route=args.route, keep_down=args.keep_down, norm=args.norm)
        _emit_json(res) if as_json else print(
            f"OK: multi-drag route={res['route']} fingers={res['fingers']} ({res['ms']}ms, keep_down={res['keep_down']})"
        )
        return EXIT_OK

    if cmd == "rotate":
        res = pad.rotate(
            args.cx, args.cy, args.radius, args.start_deg, args.end_deg,
            ms=args.ms, segments=args.segments, route=args.route, norm=args.norm,
        )
        _emit_json(res) if as_json else print(
            f"OK: rotate route={res['route']} {res['start_deg']}->{res['end_deg']}deg ({res['ms']}ms, {res['segments']} segs)"
        )
        return EXIT_OK

    if cmd == "sim":
        res = pad.sim(args.gesture, allow_mode_change=args.allow_mode_change)
        _emit_json(res) if as_json else print(f"OK: sim {res['gesture']}")
        return EXIT_OK

    if cmd == "raw-key":
        res = pad.raw_key(args.mods, args.usage)
        _emit_json(res) if as_json else print(f"OK: raw-key mods={res['mods']} usage={res['usage']}")
        return EXIT_OK

    if cmd == "cons":
        res = pad.cons(args.key)
        _emit_json(res) if as_json else print(f"OK: cons {res['spec']} ({res['usage']})")
        return EXIT_OK

    if cmd == "kbd-toggle":
        res = pad.kbd_toggle()
        _emit_json(res) if as_json else print(res["response"] or "OK")
        return EXIT_OK

    if cmd == "kbd-status":
        res = pad.kbd_status()
        if as_json:
            _emit_json(res)
        else:
            print(res.get("raw", ""))
            if res.get("raw_inject"):
                print(res["raw_inject"])
        return EXIT_OK

    if cmd == "touch-perf":
        res = pad.touch_perf()
        _emit_json(res) if as_json else print(res.get("raw", ""))
        return EXIT_OK

    if cmd == "run":
        raw_json = sys.stdin.read() if args.file == "-" else Path(args.file).read_text(encoding="utf-8")
        try:
            payload = json.loads(raw_json)
        except json.JSONDecodeError as exc:
            raise PadUIUsageError(f"Invalid JSON in {args.file}: {exc}") from exc
        if not isinstance(payload, list):
            raise PadUIUsageError(f"Action script {args.file} must be a JSON array of action objects")
        res = pad.run_actions(payload, stop_on_error=not args.continue_on_error)
        if as_json:
            _emit_json(res)
        else:
            print(f"{'OK' if res['ok'] else 'FAIL'}: ran {res['steps_run']}/{res['steps_total']} steps in {res['elapsed_ms']}ms")
            for st in res["results"]:
                if not st["ok"]:
                    print(f"  step #{st['index']} ({st['op']}): {st.get('error')}", file=sys.stderr)
        return EXIT_OK if res["ok"] else EXIT_ERROR

    if cmd == "clip":
        if args.clip_action == "get":
            text = pad.clip_get()
            if as_json:
                _emit_json({"text": text, "bytes": len(text.encode("utf-8"))})
            else:
                sys.stdout.write(text)
                if text and not text.endswith("\n"):
                    sys.stdout.write("\n")
            return EXIT_OK
        text = sys.stdin.read() if (args.text is None or args.text == "-") else args.text
        res = pad.clip_set(text)
        _emit_json(res) if as_json else print(f"OK: clipboard set ({res['bytes']} bytes)")
        return EXIT_OK

    if cmd == "copy-all":
        text = pad.copy_all(wait=args.wait)
        if as_json:
            _emit_json({"text": text, "bytes": len(text.encode("utf-8"))})
        else:
            sys.stdout.write(text)
            if text and not text.endswith("\n"):
                sys.stdout.write("\n")
        return EXIT_OK

    if cmd == "open":
        res = pad.open_target(args.target, as_app=args.app)
        _emit_json(res) if as_json else print(f"OK: opened {res['target']} ({res['mode']})")
        return EXIT_OK

    if cmd == "frontmost":
        res = pad.frontmost()
        if as_json:
            _emit_json(res)
        else:
            win = f" — {res['window']}" if res.get("window") else ""
            bid = f" ({res['bundle_id']}, pid={res['pid']})" if res.get("bundle_id") else ""
            print(f"{res.get('app') or 'unknown'}{bid}{win}")
        return EXIT_OK

    if cmd == "ssh":
        parts = list(args.cmd)
        if parts and parts[0] == "--":
            parts = parts[1:]
        if not parts:
            raise PadUIUsageError("ssh requires a command")
        remote_cmd = parts[0] if len(parts) == 1 else " ".join(shlex.quote(p) for p in parts)
        rc, out, err = pad.ssh_exec(remote_cmd, timeout=args.timeout)
        if as_json:
            _emit_json({"returncode": rc, "stdout": out, "stderr": err})
        else:
            if out:
                sys.stdout.write(out)
            if err:
                sys.stderr.write(err)
        return EXIT_CONNECT if rc == 255 else rc

    if cmd == "fb-hash":
        res = pad.fb_hash(roi=args.roi)
        if as_json:
            _emit_json(res)
        else:
            print(f"{res['hash']} luma={res['luma']} flip={res['flip']} ms={res['ms']}")
        return EXIT_OK

    if cmd == "wait-app":
        res = pad.wait_app(args.name, timeout=args.timeout, interval=args.interval, regex=args.regex)
        if as_json:
            _emit_json(res)
        else:
            print(f"OK: frontmost={res['frontmost'].get('app')!r} in {res['elapsed_s']}s")
        return EXIT_OK

    if cmd == "wait-frame-change":
        res = pad.wait_frame_change(timeout=args.timeout, interval=args.interval, roi=args.roi)
        if as_json:
            _emit_json(res)
        else:
            print(f"OK: {res['before_hash']} -> {res['after_hash']} in {res['elapsed_s']}s ({res['polls']} polls)")
        return EXIT_OK

    if cmd == "evidence":
        res = pad.capture_evidence(args.out_dir, name=args.name, scale=args.scale, error=args.error)
        if as_json:
            _emit_json(res)
        else:
            print(f"OK: evidence saved to {Path(args.out_dir).resolve()} (files={len(res['files'])}, errors={len(res['errors'])})")
        return EXIT_OK

    raise PadUIUsageError(f"Unknown command: {cmd}")


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    try:
        args = parser.parse_args(argv)
    except SystemExit as exc:
        code = exc.code if isinstance(exc.code, int) else EXIT_USAGE
        return code

    lease_mode = _default_lease_mode(args)
    use_lease = not args.no_lease

    # Special case for `status`: if another thread holds the lease and we'd have to block,
    # still report lease + SSH + serial port presence without stalling or touching serial.
    if args.command == "status" and use_lease and not args.lease_mode:
        pad = PadUI(
            host=args.host,
            port=args.port,
            lease_mode="exclusive-ui",
            lease_owner=f"pad_ui:status",
            lease_wait=args.lease_wait,
            lease_try=True,
            use_lease=True,
            rotation_override=args.rot,
            verbose=args.verbose,
        )
        try:
            with pad:
                return _dispatch(pad, args, allow_serial_in_status=True)
        except LeaseBusyError:
            pad_ro = PadUI(
                host=args.host,
                port=args.port,
                use_lease=False,
                rotation_override=args.rot,
                verbose=args.verbose,
            )
            try:
                return _dispatch(pad_ro, args, allow_serial_in_status=False)
            finally:
                pad_ro.close()
        except LeaseStrengthError:
            # Inherited shared-ro lease: skip serial, still report SSH + lease status.
            pad_ro = PadUI(
                host=args.host,
                port=args.port,
                use_lease=False,
                rotation_override=args.rot,
                verbose=args.verbose,
            )
            try:
                return _dispatch(pad_ro, args, allow_serial_in_status=False)
            finally:
                pad_ro.close()

    pad = PadUI(
        host=args.host,
        port=args.port,
        lease_mode=lease_mode,
        lease_owner=f"pad_ui:{args.command}",
        lease_wait=args.lease_wait,
        lease_try=args.lease_try,
        use_lease=use_lease,
        rotation_override=args.rot,
        verbose=args.verbose,
    )
    try:
        with pad:
            return _dispatch(pad, args)
    except LeaseBusyError as exc:
        if args.json:
            _emit_json({"error": str(exc), "code": "lease_busy"})
        else:
            print(str(exc), file=sys.stderr)
        return EXIT_LEASE_BUSY
    except LeaseStrengthError as exc:
        if args.json:
            _emit_json({"error": str(exc), "code": "lease_strength"})
        else:
            print(f"ERROR: {exc}", file=sys.stderr)
        return EXIT_USAGE
    except PadUIError as exc:
        if args.json:
            _emit_json({"error": str(exc), "exit_code": exc.exit_code})
        else:
            print(f"ERROR: {exc}", file=sys.stderr)
        return exc.exit_code


if __name__ == "__main__":
    raise SystemExit(main())
