#!/usr/bin/env python3
"""OPD2515 Zero-Dependency Framebuffer Snapshot Decoder & Visual Diff (Python 3 stdlib only).

Decodes `[fb-snap] BEGIN ... / D <seq> <b64> / END ...` streams produced by
`LegacyDisplayProbe.cpp` + `Opd2515FbSnapProto.h` into standard RGB888 PNG images
using only Python stdlib (`zlib`, `struct`, `base64`).

Modes:
  1. Decode from a captured serial log:
       python3 scripts/fb_snap_decode.py --from-log out/boot98.log --out out/snap.png
  2. Live capture directly over USB-C serial:
       python3 scripts/fb_snap_decode.py --live --scale 4 --out out/snap.png
       python3 scripts/fb_snap_decode.py --live --scale 1 --roi 950,0,730,900 --out out/cc.png
  3. Pixel diff between two decoded PNGs:
       python3 scripts/fb_snap_decode.py --diff out/a.png out/b.png
"""
from __future__ import annotations

import argparse
import base64
import glob
import os
import re
import select
import struct
import sys
import termios
import time
import zlib
from pathlib import Path


BEGIN_RE = re.compile(
    r"\[fb-snap\] BEGIN ver=(\d+) fmt=(\S+) w=(\d+) h=(\d+) scale=(\d+) roi=(\d+),(\d+),(\d+),(\d+) flip=(\d+)"
)
DATA_RE = re.compile(r"\[fb-snap\] D (\d+) ([A-Za-z0-9+/=]+)")
END_RE = re.compile(r"\[fb-snap\] END seqs=(\d+) bytes=(\d+) crc32=([0-9a-fA-F]+) ms=(\d+)")


def decode_rle16_to_rgb888(rle: bytes, expected_pixels: int) -> bytes:
    out = bytearray(expected_pixels * 3)
    pos = 0
    n = len(rle)
    px_out = 0
    while pos < n:
        ctrl = rle[pos]
        pos += 1
        if ctrl & 0x80:
            count = (ctrl & 0x7F) + 2
            if pos + 2 > n or px_out + count > expected_pixels:
                raise ValueError(f"RLE16 repeat overflow at pos={pos}, px_out={px_out}/{expected_pixels}")
            px = rle[pos] | (rle[pos + 1] << 8)
            pos += 2
            r5 = (px >> 11) & 0x1F
            g6 = (px >> 5) & 0x3F
            b5 = px & 0x1F
            rgb = bytes(((r5 << 3) | (r5 >> 2), (g6 << 2) | (g6 >> 4), (b5 << 3) | (b5 >> 2)))
            start = px_out * 3
            out[start : start + count * 3] = rgb * count
            px_out += count
        else:
            count = ctrl + 1
            if pos + count * 2 > n or px_out + count > expected_pixels:
                raise ValueError(f"RLE16 literal overflow at pos={pos}, px_out={px_out}/{expected_pixels}")
            o = px_out * 3
            for _ in range(count):
                px = rle[pos] | (rle[pos + 1] << 8)
                pos += 2
                r5 = (px >> 11) & 0x1F
                g6 = (px >> 5) & 0x3F
                b5 = px & 0x1F
                out[o] = (r5 << 3) | (r5 >> 2)
                out[o + 1] = (g6 << 2) | (g6 >> 4)
                out[o + 2] = (b5 << 3) | (b5 >> 2)
                o += 3
            px_out += count
    if px_out != expected_pixels:
        raise ValueError(f"RLE16 pixel count mismatch: got {px_out}, expected {expected_pixels}")
    return bytes(out)


def _png_chunk(tag: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)


def write_rgb888_png(path: Path, width: int, height: int, rgb: bytes) -> None:
    if len(rgb) != width * height * 3:
        raise ValueError(f"RGB buffer size mismatch: {len(rgb)} != {width * height * 3}")
    stride = width * 3
    raw = bytearray((stride + 1) * height)
    for y in range(height):
        raw[y * (stride + 1)] = 0  # Filter type 0 (None)
        raw[y * (stride + 1) + 1 : (y + 1) * (stride + 1)] = rgb[y * stride : (y + 1) * stride]
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    png = b"\x89PNG\r\n\x1a\n" + _png_chunk(b"IHDR", ihdr) + _png_chunk(b"IDAT", idat) + _png_chunk(b"IEND", b"")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png)


def read_rgb888_png(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path}: not a PNG")
    pos = 8
    width = height = 0
    idat_parts = []
    while pos + 8 <= len(data):
        length, tag = struct.unpack(">I4s", data[pos : pos + 8])
        pos += 8
        payload = data[pos : pos + length]
        pos += length + 4
        if tag == b"IHDR":
            width, height, bit_depth, color_type, _, _, _ = struct.unpack(">IIBBBBB", payload)
            if bit_depth != 8 or color_type != 2:
                raise ValueError(f"{path}: only 8-bit RGB PNG supported (got depth={bit_depth} type={color_type})")
        elif tag == b"IDAT":
            idat_parts.append(payload)
        elif tag == b"IEND":
            break
    raw = zlib.decompress(b"".join(idat_parts))
    stride = width * 3
    rgb = bytearray(width * height * 3)
    for y in range(height):
        filt = raw[y * (stride + 1)]
        if filt != 0:
            raise ValueError(f"{path}: unsupported PNG filter {filt}")
        rgb[y * stride : (y + 1) * stride] = raw[y * (stride + 1) + 1 : (y + 1) * (stride + 1)]
    return width, height, bytes(rgb)


def parse_snapshots_from_text(text: str) -> list[dict]:
    snaps = []
    cur = None
    for line in text.splitlines():
        m = BEGIN_RE.search(line)
        if m:
            cur = {
                "ver": int(m.group(1)),
                "fmt": m.group(2),
                "w": int(m.group(3)),
                "h": int(m.group(4)),
                "scale": int(m.group(5)),
                "roi": tuple(int(m.group(i)) for i in range(6, 10)),
                "flip": int(m.group(10)),
                "chunks": {},
            }
            continue
        if cur is None:
            continue
        m = DATA_RE.search(line)
        if m:
            seq = int(m.group(1))
            cur["chunks"][seq] = base64.b64decode(m.group(2))
            continue
        m = END_RE.search(line)
        if m:
            cur["seqs"] = int(m.group(1))
            cur["bytes"] = int(m.group(2))
            cur["crc32"] = int(m.group(3), 16)
            cur["ms"] = int(m.group(4))
            snaps.append(cur)
            cur = None
    return snaps


def assemble_and_verify(snap: dict) -> tuple[bytes, dict]:
    if snap["ver"] != 1 or snap["fmt"] != "rgb565_rle16":
        raise ValueError(f"Unsupported snapshot header: ver={snap['ver']} fmt={snap['fmt']}")
    missing = [s for s in range(snap["seqs"]) if s not in snap["chunks"]]
    if missing:
        raise ValueError(f"Missing {len(missing)} snapshot chunks (first few: {missing[:8]})")
    rle = b"".join(snap["chunks"][s] for s in range(snap["seqs"]))
    if len(rle) != snap["bytes"]:
        raise ValueError(f"RLE byte count mismatch: got {len(rle)}, header={snap['bytes']}")
    got_crc = zlib.crc32(rle) & 0xFFFFFFFF
    if got_crc != snap["crc32"]:
        raise ValueError(f"CRC32 mismatch: got 0x{got_crc:08x}, expected 0x{snap['crc32']:08x}")
    rgb = decode_rle16_to_rgb888(rle, snap["w"] * snap["h"])
    n_px = snap["w"] * snap["h"]
    non_black = 0
    luma_sum = 0
    for i in range(0, len(rgb), 3):
        r, g, b = rgb[i], rgb[i + 1], rgb[i + 2]
        if r > 8 or g > 8 or b > 8:
            non_black += 1
        luma_sum += (r * 77 + g * 150 + b * 29) >> 8
    stats = {
        "w": snap["w"],
        "h": snap["h"],
        "scale": snap["scale"],
        "roi": snap["roi"],
        "flip": snap["flip"],
        "rle_bytes": len(rle),
        "raw_bytes": n_px * 2,
        "ratio": (n_px * 2) / max(1, len(rle)),
        "ms": snap["ms"],
        "crc32": got_crc,
        "non_black_pct": 100.0 * non_black / max(1, n_px),
        "mean_luma": luma_sum / max(1, n_px),
    }
    return rgb, stats


def find_serial_port() -> str:
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    for p in ports:
        if "OPD2515" in p:
            return p
    if ports:
        return ports[0]
    raise RuntimeError("No /dev/cu.usbmodem* serial port found")


def live_capture(port: str, scale: int, roi: tuple[int, int, int, int] | None, timeout: float) -> str:
    fd = os.open(port, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        attrs = termios.tcgetattr(fd)
        attrs[0] = 0
        attrs[1] = 0
        attrs[2] = (attrs[2] & ~(termios.CSIZE | termios.PARENB | termios.CSTOPB)) | termios.CS8 | termios.CLOCAL | termios.CREAD
        attrs[3] = 0
        attrs[4] = termios.B115200
        attrs[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, attrs)
        # Drain stale buffered output briefly
        drain_end = time.monotonic() + 0.15
        while time.monotonic() < drain_end:
            r, _, _ = select.select([fd], [], [], 0.05)
            if not r:
                break
            try:
                os.read(fd, 65536)
            except BlockingIOError:
                break
        if roi is not None:
            cmd = f"fb snap {scale} {roi[0]} {roi[1]} {roi[2]} {roi[3]}\r\n"
        else:
            cmd = f"fb snap {scale}\r\n"
        os.write(fd, cmd.encode("ascii"))
        buf = bytearray()
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            r, _, _ = select.select([fd], [], [], 0.1)
            if r:
                try:
                    chunk = os.read(fd, 65536)
                    if chunk:
                        buf.extend(chunk)
                        if b"[fb-snap] END " in buf:
                            # Drain trailing newline
                            tail = buf[buf.rfind(b"[fb-snap] END ") :]
                            if b"\n" in tail:
                                break
                except BlockingIOError:
                    pass
        return buf.decode("utf-8", errors="replace")
    finally:
        os.close(fd)


def run_diff(p1: Path, p2: Path) -> int:
    w1, h1, rgb1 = read_rgb888_png(p1)
    w2, h2, rgb2 = read_rgb888_png(p2)
    if (w1, h1) != (w2, h2):
        print(f"DIFF FAIL: dimension mismatch {w1}x{h1} vs {w2}x{h2}", file=sys.stderr)
        return 2
    n_px = w1 * h1
    changed = 0
    mad_sum = 0
    for i in range(0, len(rgb1), 3):
        dr = abs(rgb1[i] - rgb2[i])
        dg = abs(rgb1[i + 1] - rgb2[i + 1])
        db = abs(rgb1[i + 2] - rgb2[i + 2])
        d = dr + dg + db
        mad_sum += d
        if d > 12:
            changed += 1
    pct = 100.0 * changed / max(1, n_px)
    mad = mad_sum / max(1, n_px * 3)
    print(f"diff: {w1}x{h1} changed_px={changed}/{n_px} ({pct:.2f}%) mean_abs_diff={mad:.2f}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 zero-dependency fb snap PNG decoder & visual diff")
    ap.add_argument("--from-log", type=Path, help="Decode [fb-snap] frame from a serial log file")
    ap.add_argument("--index", type=int, default=-1, help="Snapshot index in log (default -1 = last)")
    ap.add_argument("--live", action="store_true", help="Send `fb snap` over USB-C serial and decode live")
    ap.add_argument("--port", type=str, default="", help="Serial port path (default auto-detect OPD2515)")
    ap.add_argument("--scale", type=int, default=4, help="Downscale factor 1..8 (default 4)")
    ap.add_argument("--roi", type=str, default="", help="Optional ROI x,y,w,h (e.g. 950,0,730,900)")
    ap.add_argument("--timeout", type=float, default=15.0, help="Live capture timeout in seconds")
    ap.add_argument("--out", type=Path, help="Output PNG path")
    ap.add_argument("--diff", nargs=2, type=Path, metavar=("PNG_A", "PNG_B"), help="Compare two PNG files")
    args = ap.parse_args()

    if args.diff:
        return run_diff(args.diff[0], args.diff[1])

    if not args.out:
        ap.error("--out <path.png> is required unless --diff is used")

    if args.live:
        roi = None
        if args.roi:
            parts = [int(p.strip()) for p in args.roi.split(",")]
            if len(parts) != 4:
                ap.error("--roi must be x,y,w,h")
            roi = tuple(parts)  # type: ignore[assignment]
        port = args.port or find_serial_port()
        text = live_capture(port, args.scale, roi, args.timeout)
    elif args.from_log:
        text = args.from_log.read_text(encoding="utf-8", errors="replace")
    else:
        text = sys.stdin.read()

    snaps = parse_snapshots_from_text(text)
    if not snaps:
        print("ERROR: no complete [fb-snap] BEGIN..END block found", file=sys.stderr)
        return 1
    snap = snaps[args.index]
    rgb, st = assemble_and_verify(snap)
    write_rgb888_png(args.out, st["w"], st["h"], rgb)
    print(
        f"OK: {args.out} ({st['w']}x{st['h']} scale={st['scale']} roi={st['roi']} flip={st['flip']} "
        f"rle={st['rle_bytes']}B/{st['raw_bytes']}B={st['ratio']:.1f}x crc32=0x{st['crc32']:08x} "
        f"ms={st['ms']} non_black={st['non_black_pct']:.1f}% luma={st['mean_luma']:.1f})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
