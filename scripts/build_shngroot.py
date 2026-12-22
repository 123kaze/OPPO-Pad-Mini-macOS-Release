#!/usr/bin/env python3
"""Deterministic SHNGROOT v2 Root Image Builder & Verifier for OPPO Pad Mini (OPD2515).

Builds the 16.395 GiB read-only macOS 27.3 (26C5035r / Mac17,11) SHNGROOT v2 image
directly from Apple's official Restore IPSW (local file or remote HTTPS URL via
HTTP Range requests, never downloading unrelated IPSW members) and verifies EVERY
image SHA-256 and per-4KiB `.vroot` hash table SHA-256 against the exact policy
manifests embedded in `opd2515-macos-27.3-boot.img`.

Zero third-party Python dependencies. Strictly host-side: NEVER flashes or writes
to any connected tablet or physical block device.

Layout produced (1 MiB aligned, matching Opd2515RootWindows.cpp):
  0x000000  SHNGROOT v2 manifest (4096 B, manifest SHA-256 at 4064..4096), zero-padded to 1 MiB
  0x100000  window "OS"             (block_size=512,  flags=1)  13.498 GiB
  ...       window "SystemOS"       (block_size=512,  flags=1)   2.717 GiB
  ...       window "App"            (block_size=512,  flags=1)   0.051 GiB
  ...       object "OS.vroot"       (block_size=4096, flags=3) 108.0 MiB (32 B / 4 KiB block)
  ...       object "SystemOS.vroot" (block_size=4096, flags=3)  21.7 MiB
  ...       object "App.vroot"      (block_size=4096, flags=3)   0.4 MiB
"""
from __future__ import annotations

import argparse
import bz2
import concurrent.futures
import contextlib
import hashlib
import http.client
import io
import json
import os
import platform
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zipfile
import zlib
from pathlib import Path

MIB = 1 << 20
BLOCK_4K = 4096
CHUNK = 8 * MIB

DEFAULT_IPSW_URL = (
    "https://updates.cdn-apple.com/2026FallSeed/"
    "53df7654-4865-4259-8dae-30177b76f104/"
    "UniversalMac_27.3_26C5035r_Restore.ipsw"
)

TARGET_PROFILE = {
    "product": "Mac17,11",
    "version": "27.3",
    "build": "26C5035r",
    "device_class": "k114cap",
    "chip_id": 0x6050,
    "board_id": 4,
}

# Exact verified-root pins extracted from releases/opd2515-macos-27.3-boot.img
# (::/EFI/UniXNU/Payloads/kernel.macho.vroot). Every built SHNGROOT v2 image
# MUST match these pins bit-for-bit or Opd2515RootWindows.cpp will refuse it.
PINNED_WINDOWS = [
    {
        "name": "OS",
        "component": "OS",
        "volume_uuid": "84581E99-85BE-4957-AC53-2947E887B3E4",
        "image_bytes": 14493417472,
        "blocks": 3538432,
        "image_sha256": "40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70",
        "table_sha256": "f10b77a0b2f0475c296a66c69ec3c1d26598dbca3e6b09751a0b1cc31af533b0",
    },
    {
        "name": "SystemOS",
        "component": "Cryptex1,SystemOS",
        "volume_uuid": "6678E466-2F88-4C56-9408-DC7361BAA0BA",
        "image_bytes": 2917138432,
        "blocks": 712192,
        "image_sha256": "14330ed990fe7022114b10718f4defe3049d49b6e5d52fd3ac71a487541cd1f3",
        "table_sha256": "48402d8eccea26cd5e226830f97a08fe3c1d8d2265bdd38977c39b761a79d608",
    },
    {
        "name": "App",
        "component": "Cryptex1,AppOS",
        "volume_uuid": "F2AEA010-C8EB-4AF8-92A9-4B90781CD668",
        "image_bytes": 54525952,
        "blocks": 13312,
        "image_sha256": "797bb1e07e354e80e75d3be2658d8f586b343dbdc05cb93cb880e772ab0d23d1",
        "table_sha256": "8e0bfe4d34f4bda99b8f04fb2dc7af157ebf587631ed093b344023c4a092ec62",
    },
]


class BuildError(RuntimeError):
    pass


def log(msg: str) -> None:
    print(f"[shngroot] {msg}", flush=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(CHUNK):
            h.update(chunk)
    return h.hexdigest()


def align_up(val: int, align: int) -> int:
    return ((val + align - 1) // align) * align


def require_tool(name: str, hint: str) -> str:
    found = shutil.which(name)
    if not found:
        raise BuildError(f"Missing required tool '{name}': {hint}")
    return found


IPSW_INSTALL_HINT = (
    "Install `ipsw` (https://github.com/blacktop/ipsw/releases): "
    "macOS: `brew install blacktop/tap/ipsw`; "
    "Windows: `scoop install ipsw` or download Windows zip from GitHub Releases; "
    "Linux: download tarball from GitHub Releases or `go install github.com/blacktop/ipsw/cmd/ipsw@latest`"
)


class RangeFile(io.RawIOBase):
    """Read-only seekable view of a remote IPSW using HTTP Range requests."""

    def __init__(self, url: str, block: int = CHUNK, retries: int = 5):
        self.url = url
        self.block = block
        self.retries = retries
        self.position = 0
        self.cache: dict[int, bytes] = {}
        self._prefetch = None
        self.size = self._request()
        self._request(0, 0)

    def _request(self, start: int | None = None, end: int | None = None, stop: threading.Event | None = None):
        headers = {"Accept-Encoding": "identity", "User-Agent": "OPD2515-SHNGROOT-Builder/1.0"}
        if start is not None and end is not None:
            headers["Range"] = f"bytes={start}-{end}"
        label = "HEAD" if start is None else f"bytes={start}-{end}"
        for attempt in range(self.retries):
            if stop is not None and stop.is_set():
                raise concurrent.futures.CancelledError()
            try:
                req = urllib.request.Request(self.url, headers=headers, method="HEAD" if start is None else "GET")
                with urllib.request.urlopen(req, timeout=120) as resp:
                    if start is None:
                        cl = int(resp.headers["Content-Length"])
                        if resp.status != 200 or cl <= 0:
                            raise OSError(f"Unexpected HEAD status={resp.status} Content-Length={cl}")
                        return cl
                    assert end is not None
                    expected = end - start + 1
                    if resp.status != 206:
                        raise OSError(f"Expected HTTP 206, got {resp.status}")
                    buf = bytearray()
                    deadline = time.monotonic() + 180
                    while len(buf) < expected:
                        if stop is not None and stop.is_set():
                            raise concurrent.futures.CancelledError()
                        if time.monotonic() >= deadline:
                            raise TimeoutError("Range read timed out (>180s)")
                        part = resp.read(min(131072, expected - len(buf)))
                        if not part:
                            break
                        buf.extend(part)
                    if len(buf) != expected:
                        raise OSError(f"Short range read: got {len(buf)} of {expected}")
                    return bytes(buf)
            except (OSError, http.client.HTTPException) as err:
                if isinstance(err, urllib.error.HTTPError):
                    code = err.code
                    err.close()
                    if code not in (408, 425, 429, 500, 502, 503, 504):
                        raise BuildError(f"IPSW {label} failed: HTTP {code}") from err
                if attempt + 1 == self.retries:
                    raise BuildError(f"IPSW {label} failed after {self.retries} attempts: {err}") from err
                delay = min(16, 2 ** attempt)
                log(f"range retry {attempt + 2}/{self.retries} ({label}): {err} (sleep {delay}s)")
                if stop is None:
                    time.sleep(delay)
                elif stop.wait(delay):
                    raise concurrent.futures.CancelledError()
        raise BuildError(f"IPSW {label} exhausted retries")

    @contextlib.contextmanager
    def prefetch(self, start: int, length: int, workers: int = 16):
        first = start // self.block
        end = (start + length + self.block - 1) // self.block
        workers = max(1, min(workers, end - first if length else 1))
        if workers <= 1:
            yield 1
            return
        pool = concurrent.futures.ThreadPoolExecutor(max_workers=workers, thread_name_prefix="ipsw")
        stop = threading.Event()
        pending: dict[int, concurrent.futures.Future] = {}
        next_idx = first

        def submit_up_to() -> None:
            nonlocal next_idx
            while next_idx < end and len(pending) < workers * 2:
                idx = next_idx
                next_idx += 1
                s = idx * self.block
                e = min(self.size, s + self.block) - 1
                pending[idx] = pool.submit(self._request, s, e, stop)

        submit_up_to()
        self._prefetch = (pending, submit_up_to)
        try:
            yield workers
        finally:
            stop.set()
            self._prefetch = None
            for fut in pending.values():
                fut.cancel()
            pool.shutdown(wait=True, cancel_futures=True)

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def tell(self) -> int:
        return self.position

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        if whence == io.SEEK_SET:
            target = offset
        elif whence == io.SEEK_CUR:
            target = self.position + offset
        elif whence == io.SEEK_END:
            target = self.size + offset
        else:
            raise ValueError(f"invalid whence: {whence}")
        if target < 0:
            raise ValueError("negative seek")
        self.position = target
        return self.position

    def _get_block(self, idx: int) -> bytes:
        if idx in self.cache:
            return self.cache[idx]
        if self._prefetch is not None:
            pending, submit_up_to = self._prefetch
            if idx in pending:
                data = pending.pop(idx).result()
                submit_up_to()
                return data
        s = idx * self.block
        e = min(self.size, s + self.block) - 1
        data = self._request(s, e)
        if len(self.cache) >= 8:
            self.cache.pop(next(iter(self.cache)))
        self.cache[idx] = data
        return data

    def readinto(self, b) -> int:
        if self.position >= self.size:
            return 0
        view = memoryview(b).cast("B")
        want = min(len(view), self.size - self.position)
        done = 0
        while done < want:
            idx = self.position // self.block
            off = self.position % self.block
            blk = self._get_block(idx)
            take = min(want - done, len(blk) - off)
            view[done:done + take] = blk[off:off + take]
            self.position += take
            done += take
        return done


class UdifImage:
    """Pure-Python Apple UDIF (.dmg) / raw disk image reader (cross-platform fallback)."""

    SECTOR = 512
    TRAILER = 512
    ZERO_FILL, RAW, IGNORE = 0x00000000, 0x00000001, 0x00000002
    COMMENT, TERMINATOR = 0x7FFFFFFE, 0xFFFFFFFF
    ZLIB, BZIP2, LZFSE = 0x80000005, 0x80000006, 0x80000007

    def __init__(self, path: Path):
        self.path = path
        self.chunks = None
        with path.open("rb") as f:
            f.seek(0, 2)
            length = f.tell()
            koly = b""
            if length >= self.TRAILER:
                f.seek(length - self.TRAILER)
                koly = f.read(self.TRAILER)
            if koly[:4] != b"koly":
                self.size = length
                return
            data_fork, = struct.unpack_from(">Q", koly, 0x18)
            plist_off, plist_len = struct.unpack_from(">QQ", koly, 0xD8)
            sectors, = struct.unpack_from(">Q", koly, 0x1EC)
            f.seek(plist_off)
            plist = plistlib.loads(f.read(plist_len))
        self.size = sectors * self.SECTOR
        chunks = []
        for table in plist.get("resource-fork", {}).get("blkx", []):
            mish = table["Data"]
            if mish[:4] != b"mish":
                raise BuildError(f"{path}: invalid mish block table")
            first, = struct.unpack_from(">Q", mish, 8)
            base, = struct.unpack_from(">Q", mish, 0x18)
            count, = struct.unpack_from(">I", mish, 0xC8)
            for i in range(count):
                kind, _, sec, sec_len, off, stored = struct.unpack_from(">IIQQQQ", mish, 0xCC + 40 * i)
                if kind not in (self.COMMENT, self.TERMINATOR):
                    chunks.append(((first + sec) * self.SECTOR, sec_len * self.SECTOR, kind, data_fork + base + off, stored))
        chunks.sort()
        pos = 0
        for start, length, kind, _, _ in chunks:
            if start != pos:
                raise BuildError(f"{path}: gap in UDIF chunks at {pos}..{start}")
            if kind not in (self.ZERO_FILL, self.RAW, self.IGNORE, self.ZLIB, self.BZIP2, self.LZFSE):
                raise BuildError(f"{path}: unsupported UDIF chunk type {kind:#x}")
            pos += length
        if pos != self.size:
            raise BuildError(f"{path}: UDIF chunk coverage {pos} != trailer {self.size}")
        self.chunks = chunks

    def blocks(self):
        lzfse_bin = None
        with self.path.open("rb") as f:
            if self.chunks is None:
                while chunk := f.read(CHUNK):
                    yield chunk
                return
            for start, length, kind, off, stored in self.chunks:
                if kind in (self.ZERO_FILL, self.IGNORE):
                    rem = length
                    zero = bytes(min(CHUNK, length))
                    while rem > 0:
                        take = min(len(zero), rem)
                        yield zero[:take] if take != len(zero) else zero
                        rem -= take
                else:
                    f.seek(off)
                    raw = f.read(stored)
                    if kind == self.ZLIB:
                        data = zlib.decompress(raw)
                    elif kind == self.BZIP2:
                        data = bz2.decompress(raw)
                    elif kind == self.LZFSE:
                        if lzfse_bin is None:
                            lzfse_bin = shutil.which("lzfse") or shutil.which("compression_tool")
                            if not lzfse_bin:
                                raise BuildError("LZFSE chunk requires 'lzfse' (Linux) or macOS hdiutil")
                        cmd = [lzfse_bin, "-decode", "-a", "lzfse"] if Path(lzfse_bin).name == "compression_tool" else [lzfse_bin, "-decode"]
                        data = subprocess.run(cmd, input=raw, capture_output=True, check=True).stdout
                    else:
                        data = raw
                    if len(data) != length:
                        raise BuildError(f"{self.path}: chunk at {start} decoded to {len(data)} B, expected {length}")
                    yield data


def dmg_raw_size(dmg: Path) -> int:
    if platform.system() == "Darwin":
        out = subprocess.run(["hdiutil", "imageinfo", "-plist", str(dmg)], capture_output=True, check=True).stdout
        return int(plistlib.loads(out)["Size Information"]["Total Bytes"])
    return UdifImage(dmg).size


def iter_dmg_raw_blocks(dmg: Path, expected_size: int):
    if platform.system() != "Darwin":
        yield from UdifImage(dmg).blocks()
        return
    out = subprocess.run(
        ["hdiutil", "attach", "-nomount", "-readonly", "-noverify", "-noautofsck", str(dmg)],
        capture_output=True, text=True, check=True,
    ).stdout
    dev = None
    for line in out.splitlines():
        m = re.match(r"(/dev/disk\d+)\s", line)
        if m:
            dev = m.group(1)
            break
    if not dev:
        raise BuildError(f"Could not find attached device for {dmg}")
    try:
        raw_dev = dev.replace("/dev/disk", "/dev/rdisk")
        done = 0
        with open(raw_dev, "rb", buffering=0) as handle:
            while done < expected_size:
                want = min(CHUNK, expected_size - done)
                data = handle.read(want)
                if len(data) != want:
                    raise BuildError(f"Short read from {raw_dev} at offset {done}")
                yield data
                done += want
    finally:
        subprocess.run(["hdiutil", "detach", dev], capture_output=True)


def resolve_aea_backend(requested: str = "auto") -> str:
    if requested not in ("auto", "aea", "ipsw"):
        raise BuildError(f"Unsupported AEA backend: {requested}")
    if requested == "aea":
        if platform.system() != "Darwin" or not Path("/usr/bin/aea").is_file():
            raise BuildError("AEA backend 'aea' requires macOS /usr/bin/aea (use --aea-backend ipsw on Windows/Linux)")
        return "aea"
    if requested == "ipsw":
        return "ipsw"
    if platform.system() == "Darwin" and Path("/usr/bin/aea").is_file():
        return "aea"
    return "ipsw"


def decrypt_aea_if_needed(path: Path, backend: str = "auto", delete_aea: bool = False) -> Path:
    if path.suffix != ".aea":
        return path
    plain = path.with_suffix("")
    rec = plain.with_suffix(plain.suffix + ".json")
    if plain.is_file() and rec.is_file():
        meta = json.loads(rec.read_text(encoding="utf-8"))
        if meta.get("size") == plain.stat().st_size:
            log(f"reusing decrypted {plain.name}")
            if delete_aea and path.is_file():
                path.unlink()
            return plain

    chosen = resolve_aea_backend(backend)
    ipsw_cli = require_tool("ipsw", IPSW_INSTALL_HINT)
    log(f"fetching AEA decryption key for {path.name}...")
    res = subprocess.run([ipsw_cli, "fw", "aea", "--key", str(path)], capture_output=True, text=True)
    keys = [ln.strip() for ln in res.stdout.splitlines() if ln.strip().startswith("base64:")]
    if res.returncode != 0 or len(keys) != 1:
        raise BuildError(f"Failed to fetch AEA key for {path.name}: {res.stderr.strip()[-300:]}")
    key_prefixed = keys[0]
    key_b64 = key_prefixed[len("base64:"):] if key_prefixed.startswith("base64:") else key_prefixed

    if chosen == "aea":
        require_tool("aea", "macOS /usr/bin/aea is required when --aea-backend=aea")
        partial = plain.with_suffix(plain.suffix + ".partial")
        log(f"decrypting {path.name} -> {plain.name} (macOS /usr/bin/aea)...")
        res = subprocess.run(
            ["/usr/bin/aea", "decrypt", "-i", str(path), "-o", str(partial), "-key-value", key_prefixed],
            capture_output=True, text=True,
        )
        if res.returncode != 0:
            partial.unlink(missing_ok=True)
            raise BuildError(f"aea decrypt failed for {path.name}: {res.stderr.strip()[-300:]}")
        os.replace(partial, plain)
    else:
        log(f"decrypting {path.name} -> {plain.name} (cross-platform ipsw fw aea)...")
        tmp_dir = Path(tempfile.mkdtemp(prefix=f".{plain.name}.", dir=str(plain.parent)))
        try:
            res = subprocess.run(
                [ipsw_cli, "fw", "aea", "--key-val", key_b64, "--output", str(tmp_dir), str(path)],
                capture_output=True, text=True,
            )
            if res.returncode != 0:
                detail = (res.stderr or res.stdout).strip()[-300:]
                raise BuildError(f"ipsw fw aea decrypt failed for {path.name}: {detail}")
            candidate = tmp_dir / plain.name
            if not candidate.is_file():
                extracted_files = [p for p in tmp_dir.rglob("*") if p.is_file()]
                if len(extracted_files) == 1:
                    candidate = extracted_files[0]
                else:
                    raise BuildError(
                        f"ipsw fw aea did not produce expected {plain.name} in {tmp_dir} "
                        f"(found: {[p.name for p in extracted_files]})"
                    )
            os.replace(candidate, plain)
        finally:
            shutil.rmtree(tmp_dir, ignore_errors=True)

    rec.write_text(
        json.dumps({"source": path.name, "size": plain.stat().st_size, "backend": chosen}, indent=2) + "\n",
        encoding="utf-8",
    )
    if delete_aea and path.is_file():
        log(f"removing decrypted AEA archive {path.name} (--delete-aea)")
        path.unlink()
    return plain


def open_ipsw(spec: str):
    if spec.startswith(("http://", "https://")):
        log(f"opening remote Apple IPSW via HTTP Range requests: {spec}")
        stream = RangeFile(spec)
        return stream, zipfile.ZipFile(stream), True
    p = Path(spec).expanduser().resolve()
    if not p.is_file():
        raise BuildError(f"Local IPSW file not found: {p}")
    log(f"opening local IPSW: {p}")
    stream = p.open("rb")
    return stream, zipfile.ZipFile(stream), False


def find_build_identity(zf: zipfile.ZipFile) -> dict:
    manifest = plistlib.loads(zf.read("BuildManifest.plist"))
    ver = manifest.get("ProductVersion")
    bld = manifest.get("ProductBuildVersion")
    supported = manifest.get("SupportedProductTypes", [])
    if (ver, bld) != (TARGET_PROFILE["version"], TARGET_PROFILE["build"]) or TARGET_PROFILE["product"] not in supported:
        raise BuildError(
            f"IPSW mismatch: got macOS {ver} ({bld}), expected {TARGET_PROFILE['version']} "
            f"({TARGET_PROFILE['build']}) supporting {TARGET_PROFILE['product']}"
        )
    for item in manifest.get("BuildIdentities", []):
        info = item.get("Info", {})
        if (
            info.get("DeviceClass") == TARGET_PROFILE["device_class"]
            and info.get("RestoreBehavior") == "Erase"
            and int(item.get("ApChipID", "0"), 16) == TARGET_PROFILE["chip_id"]
            and int(item.get("ApBoardID", "0"), 16) == TARGET_PROFILE["board_id"]
        ):
            return item
    raise BuildError(f"No Erase BuildIdentity found for {TARGET_PROFILE['device_class']}")


def extract_ipsw_member(zf: zipfile.ZipFile, stream, is_remote: bool, member_path: str, cache_dir: Path, jobs: int) -> Path:
    info = zf.getinfo(member_path)
    dst = cache_dir / Path(member_path).name
    if dst.is_file() and dst.stat().st_size == info.file_size:
        log(f"cache hit: {dst.name} ({info.file_size / MIB:.1f} MiB)")
        return dst
    cache_dir.mkdir(parents=True, exist_ok=True)
    partial = dst.with_suffix(dst.suffix + ".partial")
    log(f"extracting {member_path} ({info.file_size / MIB:.1f} MiB)...")
    t0 = t_rep = time.monotonic()
    done = 0
    with zf.open(member_path) as src, partial.open("wb") as out:
        ctx = stream.prefetch(stream.tell(), info.compress_size, workers=jobs) if is_remote else contextlib.nullcontext(1)
        with ctx:
            while chunk := src.read(CHUNK):
                out.write(chunk)
                done += len(chunk)
                now = time.monotonic()
                if now - t_rep >= 10 or done == info.file_size:
                    elapsed = max(now - t0, 0.001)
                    speed = done / elapsed
                    eta = int((info.file_size - done) / speed) if speed > 0 else 0
                    log(f"  {dst.name}: {100.0 * done / info.file_size:.1f}% "
                        f"({done / MIB:.1f}/{info.file_size / MIB:.1f} MiB, {speed / MIB:.1f} MiB/s, ETA {eta}s)")
                    t_rep = now
    if partial.stat().st_size != info.file_size:
        partial.unlink(missing_ok=True)
        raise BuildError(f"Incomplete extraction of {member_path}")
    os.replace(partial, dst)
    return dst


def build_shngroot_from_streams(window_specs: list[dict], stream_fn, out_img: Path, check_pins: bool = True) -> dict:
    """Core deterministic SHNGROOT v2 writer: streams raw disk images, builds 4 KiB
    SHA-256 `.vroot` hash tables simultaneously, verifies all pins, and writes the
    4096-byte SHNGROOT v2 manifest header.
    """
    out_img.parent.mkdir(parents=True, exist_ok=True)
    partial = out_img.with_suffix(out_img.suffix + ".partial")

    cursor = MIB
    win_layout = []
    for w in window_specs:
        size = w["actual_bytes"]
        if size <= 0 or (size % BLOCK_4K) != 0:
            raise BuildError(f"Window {w['name']}: size {size} is not a positive multiple of 4096")
        if check_pins and size != w["image_bytes"]:
            raise BuildError(f"Window {w['name']}: size {size} != pinned {w['image_bytes']}")
        win_layout.append((w, cursor, size))
        cursor += align_up(size, MIB)

    vroot_layout = []
    for w, _, size in win_layout:
        blocks = size // BLOCK_4K
        if check_pins and blocks != w["blocks"]:
            raise BuildError(f"Window {w['name']}: blocks {blocks} != pinned {w['blocks']}")
        t_size = blocks * 32
        vroot_layout.append((w, f"{w['name']}.vroot", cursor, t_size))
        cursor += align_up(t_size, MIB)

    total_bytes = cursor
    log(f"writing SHNGROOT v2 container ({total_bytes / (1 << 30):.3f} GiB) -> {out_img}")

    win_entries = []
    vroot_tables: list[tuple[dict, str, int, bytes]] = []

    with partial.open("wb") as target:
        target.truncate(total_bytes)

        for w, offset, size in win_layout:
            name = w["name"]
            log(f"streaming window {name} ({size / (1 << 30):.3f} GiB @ 0x{offset:x}) + computing 4 KiB SHA-256 table...")
            target.seek(offset)
            whole_hash = hashlib.sha256()
            table_buf = bytearray((size // BLOCK_4K) * 32)
            table_pos = 0
            pending = bytearray()
            done = 0
            t0 = t_rep = time.monotonic()

            for chunk in stream_fn(w):
                target.write(chunk)
                whole_hash.update(chunk)
                done += len(chunk)

                if pending:
                    need = BLOCK_4K - len(pending)
                    take = min(need, len(chunk))
                    pending.extend(chunk[:take])
                    mv = memoryview(chunk)[take:]
                    if len(pending) == BLOCK_4K:
                        table_buf[table_pos:table_pos + 32] = hashlib.sha256(pending).digest()
                        table_pos += 32
                        pending.clear()
                else:
                    mv = memoryview(chunk)

                full_end = (len(mv) // BLOCK_4K) * BLOCK_4K
                for off in range(0, full_end, BLOCK_4K):
                    table_buf[table_pos:table_pos + 32] = hashlib.sha256(mv[off:off + BLOCK_4K]).digest()
                    table_pos += 32
                if full_end < len(mv):
                    pending.extend(mv[full_end:])

                now = time.monotonic()
                if now - t_rep >= 15 or done == size:
                    elapsed = max(now - t0, 0.001)
                    log(f"  {name}: {100.0 * done / size:.1f}% ({done / MIB:.1f}/{size / MIB:.1f} MiB, "
                        f"{done / elapsed / MIB:.1f} MiB/s)")
                    t_rep = now

            if done != size or pending or table_pos != len(table_buf):
                raise BuildError(f"Window {name}: byte count mismatch (done={done}, expected={size})")

            img_digest = whole_hash.digest()
            img_hex = img_digest.hex()
            if check_pins and img_hex != w["image_sha256"]:
                raise BuildError(
                    f"Window {name} image SHA-256 MISMATCH!\n"
                    f"  expected: {w['image_sha256']}\n"
                    f"  actual:   {img_hex}"
                )

            table_bytes = bytes(table_buf)
            table_digest = hashlib.sha256(table_bytes).digest()
            table_hex = table_digest.hex()
            if check_pins and table_hex != w["table_sha256"]:
                raise BuildError(
                    f"Window {name}.vroot hash-table SHA-256 MISMATCH!\n"
                    f"  expected: {w['table_sha256']}\n"
                    f"  actual:   {table_hex}"
                )

            log(f"  OK {name}: image_sha256={img_hex[:16]}... vroot_sha256={table_hex[:16]}...")
            win_entries.append((name, offset, size, img_digest))
            vroot_tables.append((w, f"{name}.vroot", table_digest, table_bytes))

        obj_entries = []
        for (w, vname, offset, expected_t_size), (_, _, t_digest, t_bytes) in zip(vroot_layout, vroot_tables):
            assert len(t_bytes) == expected_t_size
            target.seek(offset)
            target.write(t_bytes)
            obj_entries.append((vname, offset, len(t_bytes), t_digest))
            log(f"wrote object {vname} ({len(t_bytes):,} B @ 0x{offset:x})")

        # Build 4096-byte SHNGROOT v2 manifest block
        header = bytearray(BLOCK_4K)
        header[0:8] = b"SHNGROOT"
        rows = [(e, 512, 1) for e in win_entries] + [(e, 4096, 3) for e in obj_entries]
        struct.pack_into("<IIQ", header, 8, 2, len(rows), total_bytes)
        for idx, ((name, off, sz, dig), blk_sz, flags) in enumerate(rows):
            struct.pack_into("<32sQQII32s40s", header, 24 + 128 * idx, name.encode("ascii"), off, sz, blk_sz, flags, dig, bytes(40))
        header[4064:4096] = hashlib.sha256(bytes(header[:4064])).digest()
        target.seek(0)
        target.write(header)

    os.replace(partial, out_img)
    manifest_sha = hashlib.sha256(bytes(header)).hexdigest()
    report = {
        "format": "SHNGROOT",
        "version": 2,
        "target": TARGET_PROFILE,
        "image_bytes": total_bytes,
        "manifest_sha256": manifest_sha,
        "windows": [{"name": n, "offset": o, "size": s, "sha256": d.hex()} for n, o, s, d in win_entries],
        "objects": [{"name": n, "offset": o, "size": s, "sha256": d.hex()} for n, o, s, d in obj_entries],
    }
    return report


def verify_shngroot(img_path: Path, check_pins: bool = True) -> dict:
    """Verify a SHNGROOT v2 image: layout, header and payload hashes, and pins."""
    if not img_path.is_file():
        raise BuildError(f"File not found: {img_path}")
    with img_path.open("rb") as f:
        hdr = f.read(BLOCK_4K)
        if len(hdr) != BLOCK_4K or hdr[:8] != b"SHNGROOT":
            raise BuildError(f"{img_path}: missing SHNGROOT magic")
        ver, count, total_bytes = struct.unpack_from("<IIQ", hdr, 8)
        if ver != 2 or not (1 <= count <= 8):
            raise BuildError(f"{img_path}: unsupported SHNGROOT ver={ver} count={count}")
        expect_hdr_sha = hashlib.sha256(hdr[:4064]).digest()
        if hdr[4064:4096] != expect_hdr_sha:
            raise BuildError(f"{img_path}: SHNGROOT manifest header SHA-256 mismatch")

        actual_bytes = os.fstat(f.fileno()).st_size
        if total_bytes != actual_bytes or total_bytes % BLOCK_4K:
            raise BuildError(f"{img_path}: invalid SHNGROOT size {total_bytes} (file size {actual_bytes})")

        entries = {}
        for i in range(count):
            raw_name, off, sz, blk, flags, sha_b, _ = struct.unpack_from("<32sQQII32s40s", hdr, 24 + 128 * i)
            try:
                name = raw_name.split(b"\x00", 1)[0].decode("ascii")
            except UnicodeDecodeError as err:
                raise BuildError(f"{img_path}: invalid entry name at row {i}") from err
            if not name or name in entries:
                raise BuildError(f"{img_path}: empty or duplicate entry name {name!r}")
            if off < BLOCK_4K or off % BLOCK_4K or sz == 0 or off + sz > total_bytes:
                raise BuildError(f"{img_path}: invalid bounds for {name} (offset={off}, size={sz})")
            # Opd2515RootWindows.cpp publishes windows only with flags=1/block=512,
            # and locates the associated .vroot object using flags=3/block=4096.
            if name.endswith(".vroot"):
                if (flags, blk) != (3, BLOCK_4K) or sz % 32:
                    raise BuildError(f"{img_path}: invalid vroot object metadata for {name}")
            elif (flags, blk) != (1, 512) or sz % BLOCK_4K:
                raise BuildError(f"{img_path}: invalid root window metadata for {name}")
            entries[name] = {"offset": off, "size": sz, "block": blk, "flags": flags, "sha256": sha_b.hex()}

        prev_end = BLOCK_4K
        for name, ent in sorted(entries.items(), key=lambda row: row[1]["offset"]):
            if ent["offset"] < prev_end:
                raise BuildError(f"{img_path}: overlapping SHNGROOT entry {name}")
            prev_end = ent["offset"] + ent["size"]

        windows = {name for name in entries if not name.endswith(".vroot")}
        tables = {name for name in entries if name.endswith(".vroot")}
        if not windows or tables != {f"{name}.vroot" for name in windows}:
            raise BuildError(f"{img_path}: root windows and vroot objects do not match")
        for name in windows:
            expected_table_size = entries[name]["size"] // BLOCK_4K * 32
            if entries[f"{name}.vroot"]["size"] != expected_table_size:
                raise BuildError(f"{img_path}: invalid hash table size for {name}.vroot")

        if check_pins and windows != {w["name"] for w in PINNED_WINDOWS}:
            raise BuildError(f"{img_path}: unexpected set of OPD2515 root windows")

        for name, ent in entries.items():
            f.seek(ent["offset"])
            h = hashlib.sha256()
            left = ent["size"]
            while left > 0:
                chunk = f.read(min(CHUNK, left))
                if not chunk:
                    raise BuildError(f"{img_path}: truncated entry {name}")
                h.update(chunk)
                left -= len(chunk)
            actual = h.hexdigest()
            if actual != ent["sha256"]:
                raise BuildError(f"{img_path}: entry {name} SHA-256 mismatch ({actual} != {ent['sha256']})")
            log(f"  VERIFIED {name:16s} ({ent['size']:>12,} B @ 0x{ent['offset']:09x}) sha256={actual[:16]}...")

        if check_pins:
            for w in PINNED_WINDOWS:
                wname = w["name"]
                vname = f"{wname}.vroot"
                if wname not in entries or vname not in entries:
                    raise BuildError(f"{img_path}: missing pinned entry {wname} or {vname}")
                if entries[wname]["size"] != w["image_bytes"] or entries[wname]["sha256"] != w["image_sha256"]:
                    raise BuildError(f"{img_path}: {wname} does not match OPD2515 26C5035r pin!")
                if entries[vname]["size"] != w["blocks"] * 32 or entries[vname]["sha256"] != w["table_sha256"]:
                    raise BuildError(f"{img_path}: {vname} does not match OPD2515 26C5035r pin!")
            log("ALL 6 ENTRIES MATCH OPD2515 kernel.macho.vroot PINS 100%!")

    return {"version": ver, "count": count, "image_bytes": total_bytes, "entries": entries}


def run_self_test() -> int:
    log("running synthetic SHNGROOT v2 + 4 KiB .vroot self-test...")
    with tempfile.TemporaryDirectory() as td:
        out_img = Path(td) / "synthetic-shngroot.img"
        os_bytes = bytes([(i * 131) & 0xFF for i in range(4 * BLOCK_4K)])
        sys_bytes = bytes([(i * 57 + 7) & 0xFF for i in range(2 * BLOCK_4K)])
        specs = [
            {"name": "OS", "actual_bytes": len(os_bytes), "data": os_bytes},
            {"name": "SystemOS", "actual_bytes": len(sys_bytes), "data": sys_bytes},
        ]
        rep = build_shngroot_from_streams(specs, lambda w: [w["data"][:5000], w["data"][5000:]], out_img, check_pins=False)
        ver = verify_shngroot(out_img, check_pins=False)
        assert ver["version"] == 2 and ver["count"] == 4
        # Manually verify first 4 KiB hash in OS.vroot
        with out_img.open("rb") as f:
            f.seek(ver["entries"]["OS.vroot"]["offset"])
            vroot_raw = f.read(ver["entries"]["OS.vroot"]["size"])
        assert len(vroot_raw) == 4 * 32
        assert vroot_raw[:32] == hashlib.sha256(os_bytes[:BLOCK_4K]).digest()
        assert vroot_raw[96:128] == hashlib.sha256(os_bytes[3 * BLOCK_4K:]).digest()
        log(f"SELF-TEST PASSED ({rep['image_bytes']:,} B, manifest_sha256={rep['manifest_sha256'][:16]}...)")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Build & verify the 16.395 GiB SHNGROOT v2 macOS 27.3 (26C5035r) root image for OPD2515"
    )
    ap.add_argument("--ipsw", default=DEFAULT_IPSW_URL,
                    help="Local path or HTTPS URL to UniversalMac_27.3_26C5035r_Restore.ipsw (default: Apple CDN)")
    ap.add_argument("--out", type=Path, default=Path("shngroot-opd2515-26C5035r.img"),
                    help="Output SHNGROOT v2 image path (default: ./shngroot-opd2515-26C5035r.img)")
    ap.add_argument("--cache-dir", type=Path, default=Path(".shngroot-cache/26C5035r"),
                    help="Cache directory for extracted DMG members")
    ap.add_argument("--jobs", type=int, default=16, help="Parallel HTTP range workers for remote IPSW (1..32, default: 16)")
    ap.add_argument("--check-only", action="store_true", help="Verify host tools & IPSW manifest without downloading/building")
    ap.add_argument("--extract-os-dmg-only", action="store_true",
                    help="Extract & decrypt ONLY the OS DMG into --cache-dir (for Data seed creation without writing 16.4 GiB SHNGROOT)")
    ap.add_argument("--aea-backend", choices=("auto", "aea", "ipsw"), default="auto",
                    help="AEA decryption backend: auto (macOS /usr/bin/aea on Darwin, ipsw fw aea on Windows/Linux), aea, or ipsw")
    ap.add_argument("--delete-aea", action="store_true",
                    help="Delete each .aea archive immediately after successful decryption to save disk space")
    ap.add_argument("--verify", type=Path, default=None, help="Verify an existing SHNGROOT v2 image against OPD2515 pins")
    ap.add_argument("--self-test", action="store_true", help="Run offline unit test on synthetic data")
    args = ap.parse_args()

    try:
        if args.self_test:
            return run_self_test()
        if args.verify is not None:
            verify_shngroot(args.verify, check_pins=True)
            return 0

        aea_backend = resolve_aea_backend(args.aea_backend)
        if platform.system() == "Darwin":
            require_tool("hdiutil", "macOS built-in hdiutil is required")
            log(f"macOS host detected: using hdiutil + AEA backend '{aea_backend}'")
        else:
            log(f"{platform.system()} host detected: using built-in raw/UDIF reader + AEA backend '{aea_backend}'")

        stream, zf, is_remote = open_ipsw(args.ipsw)
        try:
            identity = find_build_identity(zf)
            manifest = identity["Manifest"]
            log(f"IPSW BuildManifest verified: macOS {TARGET_PROFILE['version']} ({TARGET_PROFILE['build']}) "
                f"for {TARGET_PROFILE['product']} ({TARGET_PROFILE['device_class']})")

            selected_windows = [w for w in PINNED_WINDOWS if w["name"] == "OS"] if args.extract_os_dmg_only else PINNED_WINDOWS
            members = []
            needs_aea = False
            for w in selected_windows:
                comp = w["component"]
                if comp not in manifest:
                    raise BuildError(f"IPSW missing component: {comp}")
                mpath = manifest[comp]["Info"]["Path"]
                if mpath.endswith(".aea"):
                    needs_aea = True
                zinfo = zf.getinfo(mpath)
                log(f"  component {w['name']:8s} -> {mpath} ({zinfo.file_size / MIB:.1f} MiB)")
                members.append((w, mpath))

            if needs_aea:
                require_tool("ipsw", IPSW_INSTALL_HINT)
                if aea_backend == "aea":
                    require_tool("aea", "macOS /usr/bin/aea is required when --aea-backend=aea")

            if args.check_only:
                log(f"Check-only passed! Ready to build 16.395 GiB SHNGROOT v2 image (AEA backend: {aea_backend}).")
                return 0

            dmgs: list[dict] = []
            for w, mpath in members:
                extracted = extract_ipsw_member(zf, stream, is_remote, mpath, args.cache_dir, max(1, min(32, args.jobs)))
                plain = decrypt_aea_if_needed(extracted, backend=aea_backend, delete_aea=args.delete_aea)
                raw_size = dmg_raw_size(plain)
                if raw_size != w["image_bytes"]:
                    raise BuildError(
                        f"Component {w['name']} raw size {raw_size} != expected {w['image_bytes']} "
                        "(check IPSW version/build)"
                    )
                entry = dict(w)
                entry["dmg_path"] = plain
                entry["actual_bytes"] = raw_size
                dmgs.append(entry)
        finally:
            zf.close()
            stream.close()

        if args.extract_os_dmg_only:
            os_dmg = dmgs[0]["dmg_path"]
            log("=" * 72)
            log(f"SUCCESS: OS DMG ready at {os_dmg} ({dmgs[0]['actual_bytes']:,} B)")
            log("Next step: python3 scripts/prepare_runtime_inputs.py build-data-seed --os-dmg " + str(os_dmg))
            return 0

        report = build_shngroot_from_streams(
            dmgs,
            lambda w: iter_dmg_raw_blocks(w["dmg_path"], w["actual_bytes"]),
            args.out,
            check_pins=True,
        )
        rep_path = args.out.with_suffix(".json")
        rep_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        log("=" * 72)
        log(f"SUCCESS: {args.out} ({report['image_bytes']:,} B, {report['image_bytes'] / (1 << 30):.3f} GiB)")
        log(f"Report : {rep_path}")
        log(f"Manifest SHA-256: {report['manifest_sha256']}")
        log("All 3 macOS windows + 3 .vroot hash tables verified 100% against OPD2515 boot.img pins!")
        log("Next step: follow docs/FIRST_TIME_INSTALL.md Step 4 to write this image to /dev/block/by-name/unixnu.")
        return 0
    except BuildError as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
