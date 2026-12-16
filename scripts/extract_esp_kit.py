#!/usr/bin/env python3
"""Extract UniXNU.efi + FAT32 payload.img (and optional ESP staging tree) from
opd2515-macos-27.3-boot.img (Android Boot Image Header v0).

Zero third-party Python dependencies. Strictly host-side read-only extraction;
never writes to any physical block device.
"""
import argparse
import hashlib
import shutil
import struct
import subprocess
import sys
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def align_up(val: int, page: int) -> int:
    return ((val + page - 1) // page) * page


def main() -> int:
    ap = argparse.ArgumentParser(description="Extract UniXNU.efi and FAT32 payload from OPD2515 boot.img")
    ap.add_argument("boot_img", type=Path, help="Path to uncompressed opd2515-macos-27.3-boot.img")
    ap.add_argument("--out", type=Path, default=Path("esp-stage"), help="Output directory (default: ./esp-stage)")
    args = ap.parse_args()

    data = args.boot_img.read_bytes()
    if len(data) < 4096 or data[:8] != b"ANDROID!":
        print(f"ERROR: {args.boot_img} is not a valid Android boot image (missing ANDROID! magic)", file=sys.stderr)
        return 1

    kernel_size, _, ramdisk_size, _, _, _, _, page_size, hdr_ver = struct.unpack_from("<9I", data, 8)
    if hdr_ver != 0 or page_size not in (2048, 4096):
        print(f"ERROR: Unsupported header version={hdr_ver} page_size={page_size}", file=sys.stderr)
        return 1

    k_off = page_size
    r_off = k_off + align_up(kernel_size, page_size)
    if r_off + ramdisk_size > len(data):
        print("ERROR: Boot image truncated", file=sys.stderr)
        return 1

    args.out.mkdir(parents=True, exist_ok=True)
    efi_out = args.out / "UniXNU.efi"
    payload_out = args.out / "payload-ramdisk.fat32.img"

    efi_out.write_bytes(data[k_off:k_off + kernel_size])
    payload_out.write_bytes(data[r_off:r_off + ramdisk_size])

    print(f"Extracted UniXNU.efi           : {efi_out} ({kernel_size:,} B, sha256={sha256_file(efi_out)[:16]}...)")
    print(f"Extracted FAT32 payload ramdisk: {payload_out} ({ramdisk_size:,} B, sha256={sha256_file(payload_out)[:16]}...)")

    if shutil.which("mcopy"):
        tree = args.out / "EFI_TREE"
        tree.mkdir(parents=True, exist_ok=True)
        rc = subprocess.run(["mcopy", "-s", "-o", "-i", str(payload_out), "::/EFI", str(tree)], capture_output=True, text=True)
        if rc.returncode == 0:
            print(f"Unpacked FAT32 ::/EFI tree     : {tree / 'EFI'}")
            print("Ready to copy onto your LUN0 p17 unixnu_esp (0700 FAT32) partition per docs/DUALBOOT_GUIDE.md.")
        else:
            print(f"NOTE: mcopy returned {rc.returncode}; you can mount {payload_out} directly via hdiutil attach on macOS.")
    else:
        print(f"TIP: On macOS, mount {payload_out} with `hdiutil attach {payload_out}` (or install `mtools`) to inspect/copy /EFI/UniXNU/.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
