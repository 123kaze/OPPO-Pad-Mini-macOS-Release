#!/usr/bin/env python3
"""Safely patch kernel boot-args inside a copy of opd2515-macos-27.3-boot.img.

Used by `scripts/boot_macos.sh --init-data` to append `data-reset=1` to a
temporary copy of the boot image for first-time initialization of the 306 GiB
SHNGDATA persistent Data volume, without ever modifying the release image.

Zero third-party Python dependencies. Supports `mtools` (Linux/macOS) with an
automatic macOS `hdiutil` fallback.
"""
from __future__ import annotations

import argparse
import hashlib
import os
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

PAGE = 4096


def align_up(v: int, a: int = PAGE) -> int:
    return ((v + a - 1) // a) * a


def patch_toml_args(toml_text: str, add_args: list[str], remove_args: list[str]) -> str:
    m = re.search(r'(^args\s*=\s*")([^"]*)(")', toml_text, flags=re.MULTILINE)
    if not m:
        raise RuntimeError("Could not locate `args = \"...\"` line inside EFI/UniXNU/unixnu.toml")
    tokens = m.group(2).split()
    remove_set = set(remove_args)
    remove_keys = {r.split("=", 1)[0] for r in remove_args if "=" not in r}
    filtered = []
    for tok in tokens:
        key = tok.split("=", 1)[0]
        if tok in remove_set or key in remove_keys:
            continue
        filtered.append(tok)
    for arg in add_args:
        key = arg.split("=", 1)[0]
        filtered = [t for t in filtered if t.split("=", 1)[0] != key]
        filtered.append(arg)
    new_line = f'{m.group(1)}{" ".join(filtered)}{m.group(3)}'
    return toml_text[:m.start()] + new_line + toml_text[m.end():]


def edit_ramdisk_toml(ramdisk_path: Path, add_args: list[str], remove_args: list[str]) -> str:
    if shutil.which("mcopy"):
        with tempfile.TemporaryDirectory() as td:
            toml_f = Path(td) / "unixnu.toml"
            subprocess.run(["mcopy", "-i", str(ramdisk_path), "::/EFI/UniXNU/unixnu.toml", str(toml_f)], check=True)
            orig = toml_f.read_text(encoding="utf-8")
            updated = patch_toml_args(orig, add_args, remove_args)
            toml_f.write_text(updated, encoding="utf-8")
            subprocess.run(["mcopy", "-o", "-i", str(ramdisk_path), str(toml_f), "::/EFI/UniXNU/unixnu.toml"], check=True)
            rb_f = Path(td) / "rb.toml"
            subprocess.run(["mcopy", "-i", str(ramdisk_path), "::/EFI/UniXNU/unixnu.toml", str(rb_f)], check=True)
            if rb_f.read_text(encoding="utf-8") != updated:
                raise RuntimeError("Readback mismatch after mcopy update of unixnu.toml")
            return updated

    if platform.system() == "Darwin" and shutil.which("hdiutil"):
        with tempfile.TemporaryDirectory() as td:
            mnt = Path(td) / "mnt"
            mnt.mkdir()
            res = subprocess.run(
                ["hdiutil", "attach", "-nobrowse", "-mountpoint", str(mnt), str(ramdisk_path)],
                capture_output=True, text=True, check=True,
            )
            dev = None
            for ln in res.stdout.splitlines():
                m = re.match(r"(/dev/disk\d+)\s", ln)
                if m:
                    dev = m.group(1)
                    break
            try:
                toml_f = mnt / "EFI/UniXNU/unixnu.toml"
                if not toml_f.is_file():
                    raise RuntimeError(f"Missing {toml_f} in mounted FAT32 ramdisk")
                orig = toml_f.read_text(encoding="utf-8")
                updated = patch_toml_args(orig, add_args, remove_args)
                toml_f.write_text(updated, encoding="utf-8")
                os.sync()
                if toml_f.read_text(encoding="utf-8") != updated:
                    raise RuntimeError("Readback mismatch after hdiutil update of unixnu.toml")
                return updated
            finally:
                if dev:
                    subprocess.run(["hdiutil", "detach", dev], capture_output=True)

    raise RuntimeError("Requires either `mtools` (mcopy) or macOS `hdiutil` to edit unixnu.toml inside FAT32 ramdisk")


def main() -> int:
    ap = argparse.ArgumentParser(description="Patch unixnu.toml kernel args inside an Android Boot Image v0 copy")
    ap.add_argument("src_img", type=Path, help="Input uncompressed boot.img")
    ap.add_argument("dst_img", type=Path, help="Output patched boot.img (must differ from src_img)")
    ap.add_argument("--add-arg", action="append", default=[], help="Kernel boot-arg to add/override (e.g. data-reset=1)")
    ap.add_argument("--remove-arg", action="append", default=[], help="Kernel boot-arg key or token to remove")
    args = ap.parse_args()

    src = args.src_img.resolve()
    dst = args.dst_img.resolve()
    if src == dst:
        print("ERROR: dst_img must be a different file from src_img (never overwrite release image in place)", file=sys.stderr)
        return 1

    raw = bytearray(src.read_bytes())
    if len(raw) < PAGE or raw[:8] != b"ANDROID!":
        print("ERROR: Input is not a valid Android boot image", file=sys.stderr)
        return 1

    ksize, kaddr, rsize, raddr, ssize, saddr, taddr, psize, hver = struct.unpack_from("<9I", raw, 8)
    if hver != 0 or psize != PAGE:
        print(f"ERROR: Unsupported boot header version={hver} pagesize={psize}", file=sys.stderr)
        return 1

    k_off = PAGE
    r_off = k_off + align_up(ksize, PAGE)
    if r_off + rsize > len(raw):
        print("ERROR: Truncated boot image", file=sys.stderr)
        return 1

    kernel = bytes(raw[k_off:k_off + ksize])
    with tempfile.TemporaryDirectory() as td:
        ram_f = Path(td) / "ramdisk.fat32.img"
        ram_f.write_bytes(raw[r_off:r_off + rsize])
        updated_toml = edit_ramdisk_toml(ram_f, args.add_arg, args.remove_arg)
        new_ram = ram_f.read_bytes()

    if len(new_ram) != rsize:
        raise RuntimeError(f"Unexpected ramdisk size change ({len(new_ram)} != {rsize})")

    # Recompute Android boot image v0 SHA-1 image_id (matching pack_bootimg.py)
    sha1 = hashlib.sha1()
    sha1.update(struct.pack("<I", len(kernel)))
    sha1.update(kernel)
    sha1.update(struct.pack("<I", len(new_ram)))
    sha1.update(new_ram)
    new_id = sha1.digest() + b"\x00" * 12

    # image_id sits at offset 576 in struct boot_img_hdr_v0 (<8s10I16s512s32s...)
    raw[576:608] = new_id
    raw[r_off:r_off + rsize] = new_ram

    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(raw)

    m = re.search(r'^args\s*=\s*"([^"]*)"', updated_toml, flags=re.MULTILINE)
    print(f"OK: wrote patched boot image -> {dst} ({len(raw):,} B)")
    if m:
        print(f"  patched args ({len(m.group(1))} B): ... {' '.join(m.group(1).split()[-6:])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
