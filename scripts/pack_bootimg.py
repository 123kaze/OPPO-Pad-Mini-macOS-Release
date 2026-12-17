#!/usr/bin/env python3
"""Host-only packer & verifier for OPPO Pad Mini (OPD2515) GBL/BDS fastboot boot.img.

Builds an Android boot image (header v0, 4096-byte pages) containing:
  - kernel  = UniXNU.efi (AArch64 PE32+ EFI application)
  - ramdisk = FAT32 payload image (with EFI/UniXNU/Drivers/DarwinBoot.efi injected)

Strictly host-side: never touches any connected device or partition.
"""
import argparse
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

PAGE = 4096


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def pad(data: bytes, align: int = PAGE) -> bytes:
    rem = len(data) % align
    return data if rem == 0 else data + b"\0" * (align - rem)


def verify_aarch64_pe(data: bytes, label: str) -> None:
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise SystemExit(f"ERROR: {label} does not start with MZ")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 6 > len(data) or data[pe_off:pe_off + 4] != b"PE\0\0":
        raise SystemExit(f"ERROR: {label} missing PE signature")
    machine = struct.unpack_from("<H", data, pe_off + 4)[0]
    if machine != 0xAA64:
        raise SystemExit(f"ERROR: {label} machine is 0x{machine:04x}, expected 0xAA64")


def run_mtools(cmd: list[str]) -> str:
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"ERROR: {' '.join(cmd)} failed:\n{res.stdout}\n{res.stderr}")
    return res.stdout


def clone_or_copy(src: Path, dst: Path) -> None:
    """Use APFS copy-on-write clonefile (`cp -c`) when available, else shutil.copyfile."""
    if dst.exists():
        dst.unlink()
    res = subprocess.run(["cp", "-c", str(src), str(dst)], capture_output=True)
    if res.returncode != 0:
        shutil.copyfile(src, dst)


def inject_darwinboot(payload_src: Path, payload_out: Path, darwinboot_efi: Path) -> None:
    clone_or_copy(payload_src, payload_out)
    # Create ::/EFI/UniXNU/Drivers if absent (ignore already-exists error)
    subprocess.run(["mmd", "-i", str(payload_out), "::/EFI/UniXNU/Drivers"], capture_output=True)
    run_mtools(["mcopy", "-o", "-i", str(payload_out), str(darwinboot_efi), "::/EFI/UniXNU/Drivers/DarwinBoot.efi"])

    # Read current unixnu.toml and ensure [[driver]] entry exists exactly once
    with tempfile.TemporaryDirectory() as tmp:
        tmp_toml = Path(tmp) / "unixnu.toml"
        run_mtools(["mcopy", "-i", str(payload_out), "::/EFI/UniXNU/unixnu.toml", str(tmp_toml)])
        text = tmp_toml.read_text(encoding="utf-8")
        if 'Drivers/DarwinBoot.efi' not in text:
            driver_block = '\n[[driver]]\npath = "Drivers/DarwinBoot.efi"\nconnect = false\n'
            # Insert before the first [[entry]] so it stays at root config scope
            marker = "\n[[entry]]"
            if marker in text:
                text = text.replace(marker, driver_block + marker, 1)
            else:
                text = text.rstrip() + "\n" + driver_block
            tmp_toml.write_text(text, encoding="utf-8")
            run_mtools(["mcopy", "-o", "-i", str(payload_out), str(tmp_toml), "::/EFI/UniXNU/unixnu.toml"])

        # Round-trip readback verification
        rb_efi = Path(tmp) / "rb_DarwinBoot.efi"
        rb_toml = Path(tmp) / "rb_unixnu.toml"
        run_mtools(["mcopy", "-i", str(payload_out), "::/EFI/UniXNU/Drivers/DarwinBoot.efi", str(rb_efi)])
        run_mtools(["mcopy", "-i", str(payload_out), "::/EFI/UniXNU/unixnu.toml", str(rb_toml)])
        if rb_efi.read_bytes() != darwinboot_efi.read_bytes():
            raise SystemExit("ERROR: DarwinBoot.efi readback mismatch inside payload FAT volume")
        rb_text = rb_toml.read_text(encoding="utf-8")
        if rb_text.count("Drivers/DarwinBoot.efi") != 1:
            raise SystemExit("ERROR: unixnu.toml does not contain exactly one Drivers/DarwinBoot.efi entry")


def pack_and_verify(kernel_path: Path, ramdisk_path: Path, output_path: Path,
                    base: int, kernel_offset: int, ramdisk_offset: int, tags_offset: int, cmdline: str) -> None:
    kernel = kernel_path.read_bytes()
    verify_aarch64_pe(kernel, str(kernel_path))
    ramdisk_size = ramdisk_path.stat().st_size

    # Single streaming pass over ramdisk to compute Android boot header SHA1 + ramdisk SHA256
    digest = hashlib.sha1()
    digest.update(struct.pack("<I", len(kernel)))
    digest.update(kernel)
    digest.update(struct.pack("<I", ramdisk_size))
    r_sha256 = hashlib.sha256()
    with ramdisk_path.open("rb") as rf:
        for chunk in iter(lambda: rf.read(4 << 20), b""):
            digest.update(chunk)
            r_sha256.update(chunk)
    image_id = digest.digest() + b"\0" * 12
    ramdisk_hex = r_sha256.hexdigest()

    cmdline_bytes = cmdline.encode("ascii")[:511]
    header = struct.pack(
        "<8s10I16s512s32s1024s",
        b"ANDROID!",
        len(kernel),
        base + kernel_offset,
        ramdisk_size,
        base + ramdisk_offset,
        0,
        0,
        base + tags_offset,
        PAGE,
        0,
        0,
        b"",
        cmdline_bytes,
        image_id,
        b"",
    )

    hdr_pad = pad(header)
    kern_pad = pad(kernel)
    rem = ramdisk_size % PAGE
    ram_tail = b"\0" * (PAGE - rem) if rem else b""

    output_path.parent.mkdir(parents=True, exist_ok=True)
    with output_path.open("wb") as out_f:
        out_f.write(hdr_pad)
        out_f.write(kern_pad)
        with ramdisk_path.open("rb") as rf:
            shutil.copyfileobj(rf, out_f, 4 << 20)
        if ram_tail:
            out_f.write(ram_tail)

    # Streaming readback verification matching BootRamDisk.c BootImageLayout()
    total_len = output_path.stat().st_size
    out_sha256 = hashlib.sha256()
    rb_ram_sha256 = hashlib.sha256()
    with output_path.open("rb") as f:
        rb_hdr = f.read(PAGE)
        out_sha256.update(rb_hdr)
        assert rb_hdr[:8] == b"ANDROID!", "bad magic"
        ksize, kaddr, rsize, raddr, ssize, _, taddr, psize, hver = struct.unpack_from("<9I", rb_hdr, 8)
        assert (ksize, rsize, ssize, psize, hver) == (len(kernel), ramdisk_size, 0, PAGE, 0), "header field mismatch"
        assert (kaddr, raddr, taddr) == (base + kernel_offset, base + ramdisk_offset, base + tags_offset), "addr mismatch"
        rb_kpad = f.read(len(kern_pad))
        out_sha256.update(rb_kpad)
        assert rb_kpad[:ksize] == kernel, "kernel readback mismatch"
        left = rsize
        while left > 0:
            chunk = f.read(min(4 << 20, left))
            assert chunk, "unexpected EOF reading ramdisk"
            out_sha256.update(chunk)
            rb_ram_sha256.update(chunk)
            left -= len(chunk)
        tail = f.read()
        out_sha256.update(tail)
        assert tail == ram_tail, "ramdisk padding mismatch"
        assert rb_ram_sha256.hexdigest() == ramdisk_hex, "ramdisk readback SHA256 mismatch"

    print(f"OK: {output_path} ({total_len} bytes, SHA256={out_sha256.hexdigest()})")
    print(f"  kernel  (UniXNU.efi): {len(kernel)} bytes, SHA256={sha256_bytes(kernel)}")
    print(f"  ramdisk (payload)   : {ramdisk_size} bytes, SHA256={ramdisk_hex}")
    print(f"  next (memory-only)  : fastboot boot {output_path}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--unixnu-efi", type=Path, required=True)
    ap.add_argument("--payload", type=Path, required=True)
    ap.add_argument("--darwinboot-efi", type=Path, required=True)
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--patched-payload", type=Path, default=None,
                    help="Keep patched payload at this path (default: use temporary clone on same volume)")
    ap.add_argument("--base", type=lambda s: int(s, 0), default=0x10000000)
    ap.add_argument("--kernel-offset", type=lambda s: int(s, 0), default=0x8000)
    ap.add_argument("--ramdisk-offset", type=lambda s: int(s, 0), default=0x01000000)
    ap.add_argument("--tags-offset", type=lambda s: int(s, 0), default=0x100)
    ap.add_argument("--cmdline", default="")
    args = ap.parse_args()

    verify_aarch64_pe(args.darwinboot_efi.read_bytes(), str(args.darwinboot_efi))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    if args.patched_payload is not None:
        args.patched_payload.parent.mkdir(parents=True, exist_ok=True)
        inject_darwinboot(args.payload, args.patched_payload, args.darwinboot_efi)
        pack_and_verify(args.unixnu_efi, args.patched_payload, args.output,
                        args.base, args.kernel_offset, args.ramdisk_offset, args.tags_offset, args.cmdline)
    else:
        with tempfile.TemporaryDirectory(dir=args.output.parent, prefix=".pack-") as td:
            patched = Path(td) / "payload.img"
            inject_darwinboot(args.payload, patched, args.darwinboot_efi)
            pack_and_verify(args.unixnu_efi, patched, args.output,
                            args.base, args.kernel_offset, args.ramdisk_offset, args.tags_offset, args.cmdline)


if __name__ == "__main__":
    main()
