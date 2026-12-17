#!/usr/bin/env python3
"""Safely patch kernel boot-args and/or scratch-data.img inside a copy of
opd2515-macos-27.3-boot.img (Android Boot Image Header v0).

Used by:
  - `scripts/boot_macos.sh --init-data` to append `data-reset=1` for first-time
    initialization of the SHNGDATA persistent Data volume.
  - `scripts/boot_macos.sh --seed <file.dbr>` (or standalone) to swap the built-in
    306 GiB `EFI/UniXNU/Payloads/scratch-data.img` with a smaller/custom DBRDISK1
    seed (e.g. 96 GiB / 128 GiB for 256 GB OPD2515 models) without rebuilding the
    kernel or modifying the original release image.

Zero third-party Python dependencies. Supports `mtools` (`mcopy`/`mdel`) on
Linux/macOS with an automatic macOS `hdiutil` fallback.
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
import uuid
from pathlib import Path

PAGE = 4096
MAX_DBR_INPUT = 256 * 1024**2
MAX_DBR_LOGICAL = 1024**4
DEFAULT_DATA_VOLUME_UUID = "5D3CFD95-EC1B-400C-9CB9-58D9ADC72197"


def align_up(v: int, a: int = PAGE) -> int:
    return ((v + a - 1) // a) * a


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def min_unixnu_bytes(logical_bytes: int) -> int:
    pages = logical_bytes // PAGE
    bitmap_blocks = (pages + 8 * PAGE - 1) // (8 * PAGE)
    window_bytes = (1 + bitmap_blocks + pages) * PAGE
    return (20 << 30) + window_bytes + (1 << 30)


def inspect_dbr(path: Path, expected_uuid: str | None = DEFAULT_DATA_VOLUME_UUID) -> dict:
    """Validate a DBRDISK1 sparse seed and verify its APFS Data volume UUID."""
    blob = path.read_bytes()
    size = len(blob)
    if size < 32 or size > MAX_DBR_INPUT:
        raise RuntimeError(f"Seed {path} size out of bounds ({size} B)")
    magic, version, page, logical, count = struct.unpack_from("<8sIIQQ", blob, 0)
    if (
        magic != b"DBRDISK1"
        or version != 1
        or page != PAGE
        or not (0 < logical <= MAX_DBR_LOGICAL)
        or (logical % PAGE) != 0
        or count > 65536
        or count > (size - 32) // 16
    ):
        raise RuntimeError(f"Seed {path} is not a valid DBRDISK1 packed RAM disk")

    cursor = 32 + 16 * count
    end = 0
    found_uuids: set[str] = set()
    for i in range(count):
        offset, length = struct.unpack_from("<QQ", blob, 32 + 16 * i)
        if (
            length == 0
            or ((offset | length) % PAGE) != 0
            or offset < end
            or offset > logical
            or length > logical - offset
            or length > size - cursor
        ):
            raise RuntimeError(f"Seed {path} has invalid extent #{i}")
        for at in range(0, length, PAGE):
            blk = blob[cursor + at : cursor + at + PAGE]
            if blk[32:36] == b"APSB":
                found_uuids.add(str(uuid.UUID(bytes=blk[240:256])).upper())
        end = offset + length
        cursor += length
    if cursor != size:
        raise RuntimeError(f"Seed {path} has trailing bytes after extents")

    if expected_uuid:
        want = expected_uuid.strip().upper()
        if want not in found_uuids:
            raise RuntimeError(
                f"Seed {path} APFS volume UUID mismatch: expected {want}, found {sorted(found_uuids) or 'none'}. "
                "The seed must match CONFIG_XNU_OWNER_DATA_VOLUME_UUID in kernel.macho."
            )

    return {
        "logical_bytes": logical,
        "logical_gib": logical / (1024**3),
        "encoded_bytes": size,
        "encoded_sha256": hashlib.sha256(blob).hexdigest(),
        "uuids": sorted(found_uuids),
        "min_unixnu_bytes": min_unixnu_bytes(logical),
    }


def materialize_seed(seed_path: Path, td: Path) -> Path:
    """Return a plain .dbr path, transparently decompressing .dbr.zst if needed."""
    if not seed_path.is_file():
        raise RuntimeError(f"Seed file not found: {seed_path}")
    if seed_path.suffix == ".zst" or seed_path.read_bytes()[:4] == b"\x28\xb5\x2f\xfd":
        if not shutil.which("zstd"):
            raise RuntimeError("`zstd` is required to decompress .dbr.zst seed files")
        out = td / "seed.dbr"
        subprocess.run(["zstd", "-d", "-f", "-q", str(seed_path), "-o", str(out)], check=True)
        return out
    return seed_path


def patch_toml_args(toml_text: str, add_args: list[str], remove_args: list[str]) -> str:
    m = re.search(r'(^args\s*=\s*")([^"]*)(")', toml_text, flags=re.MULTILINE)
    if not m:
        raise RuntimeError('Could not locate `args = "..."` line inside EFI/UniXNU/unixnu.toml')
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
    return toml_text[: m.start()] + new_line + toml_text[m.end() :]


def edit_ramdisk(
    ramdisk_path: Path,
    add_args: list[str],
    remove_args: list[str],
    seed_path: Path | None,
    seed_sha256: str | None,
) -> str | None:
    updated_toml: str | None = None
    want_toml = bool(add_args or remove_args)
    want_seed = seed_path is not None

    if shutil.which("mcopy"):
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            if want_toml:
                toml_f = td_p / "unixnu.toml"
                subprocess.run(["mcopy", "-i", str(ramdisk_path), "::/EFI/UniXNU/unixnu.toml", str(toml_f)], check=True)
                orig = toml_f.read_text(encoding="utf-8")
                updated_toml = patch_toml_args(orig, add_args, remove_args)
                toml_f.write_text(updated_toml, encoding="utf-8")
                subprocess.run(["mcopy", "-o", "-i", str(ramdisk_path), str(toml_f), "::/EFI/UniXNU/unixnu.toml"], check=True)
                rb_f = td_p / "rb.toml"
                subprocess.run(["mcopy", "-i", str(ramdisk_path), "::/EFI/UniXNU/unixnu.toml", str(rb_f)], check=True)
                if rb_f.read_text(encoding="utf-8") != updated_toml:
                    raise RuntimeError("Readback mismatch after mcopy update of unixnu.toml")
            if want_seed:
                # Delete the old scratch-data.img first so FAT32 free space (~19 MiB) does not need 2x headroom.
                if shutil.which("mdel"):
                    subprocess.run(
                        ["mdel", "-i", str(ramdisk_path), "::/EFI/UniXNU/Payloads/scratch-data.img"],
                        capture_output=True,
                    )
                subprocess.run(
                    ["mcopy", "-o", "-i", str(ramdisk_path), str(seed_path), "::/EFI/UniXNU/Payloads/scratch-data.img"],
                    check=True,
                )
                rb_seed = td_p / "rb-seed.dbr"
                subprocess.run(
                    ["mcopy", "-i", str(ramdisk_path), "::/EFI/UniXNU/Payloads/scratch-data.img", str(rb_seed)],
                    check=True,
                )
                if sha256_file(rb_seed) != seed_sha256:
                    raise RuntimeError("Readback SHA-256 mismatch after mcopy update of scratch-data.img")
        return updated_toml

    if platform.system() == "Darwin" and shutil.which("hdiutil"):
        with tempfile.TemporaryDirectory() as td:
            mnt = Path(td) / "mnt"
            mnt.mkdir()
            res = subprocess.run(
                ["hdiutil", "attach", "-nobrowse", "-mountpoint", str(mnt), str(ramdisk_path)],
                capture_output=True,
                text=True,
                check=True,
            )
            dev = None
            for ln in res.stdout.splitlines():
                m = re.match(r"(/dev/disk\d+)\s", ln)
                if m:
                    dev = m.group(1)
                    break
            try:
                if want_toml:
                    toml_f = mnt / "EFI/UniXNU/unixnu.toml"
                    if not toml_f.is_file():
                        raise RuntimeError(f"Missing {toml_f} in mounted FAT32 ramdisk")
                    orig = toml_f.read_text(encoding="utf-8")
                    updated_toml = patch_toml_args(orig, add_args, remove_args)
                    toml_f.write_text(updated_toml, encoding="utf-8")
                    os.sync()
                    if toml_f.read_text(encoding="utf-8") != updated_toml:
                        raise RuntimeError("Readback mismatch after hdiutil update of unixnu.toml")
                if want_seed:
                    dst_seed = mnt / "EFI/UniXNU/Payloads/scratch-data.img"
                    if dst_seed.exists():
                        dst_seed.unlink()
                    dst_seed.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(seed_path, dst_seed)
                    os.sync()
                    if sha256_file(dst_seed) != seed_sha256:
                        raise RuntimeError("Readback SHA-256 mismatch after hdiutil update of scratch-data.img")
                return updated_toml
            finally:
                if dev:
                    subprocess.run(["hdiutil", "detach", dev], capture_output=True)

    raise RuntimeError("Requires either `mtools` (mcopy) or macOS `hdiutil` to edit FAT32 ramdisk")


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Patch unixnu.toml kernel args and/or scratch-data.img inside an Android Boot Image v0 copy"
    )
    ap.add_argument("src_img", type=Path, help="Input uncompressed boot.img")
    ap.add_argument("dst_img", type=Path, help="Output patched boot.img (must differ from src_img)")
    ap.add_argument("--add-arg", action="append", default=[], help="Kernel boot-arg to add/override (e.g. data-reset=1)")
    ap.add_argument("--remove-arg", action="append", default=[], help="Kernel boot-arg key or token to remove")
    ap.add_argument(
        "--replace-seed",
        type=Path,
        default=None,
        help="Replace EFI/UniXNU/Payloads/scratch-data.img with this DBRDISK1 .dbr (or .dbr.zst) seed",
    )
    ap.add_argument(
        "--expected-uuid",
        default=DEFAULT_DATA_VOLUME_UUID,
        help=f"Required APFS Data volume UUID in --replace-seed (default: {DEFAULT_DATA_VOLUME_UUID}; empty to skip)",
    )
    args = ap.parse_args()

    if not args.add_arg and not args.remove_arg and args.replace_seed is None:
        print("ERROR: Nothing to patch (specify --add-arg, --remove-arg, and/or --replace-seed)", file=sys.stderr)
        return 2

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

    kernel = bytes(raw[k_off : k_off + ksize])
    seed_meta: dict | None = None
    with tempfile.TemporaryDirectory() as td:
        td_p = Path(td)
        plain_seed: Path | None = None
        if args.replace_seed is not None:
            plain_seed = materialize_seed(args.replace_seed, td_p)
            seed_meta = inspect_dbr(plain_seed, args.expected_uuid or None)
        ram_f = td_p / "ramdisk.fat32.img"
        ram_f.write_bytes(raw[r_off : r_off + rsize])
        updated_toml = edit_ramdisk(
            ram_f,
            args.add_arg,
            args.remove_arg,
            plain_seed,
            seed_meta["encoded_sha256"] if seed_meta else None,
        )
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
    raw[r_off : r_off + rsize] = new_ram

    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(raw)

    print(f"OK: wrote patched boot image -> {dst} ({len(raw):,} B)")
    if seed_meta is not None:
        min_gib = seed_meta["min_unixnu_bytes"] / (1024**3)
        print(
            f"  replaced scratch-data.img: logical={seed_meta['logical_gib']:.0f} GiB "
            f"packed={seed_meta['encoded_bytes']:,} B sha256={seed_meta['encoded_sha256'][:16]}... "
            f"uuid={','.join(seed_meta['uuids'])} (min unixnu={min_gib:.3f} GiB)"
        )
    if updated_toml is not None:
        m = re.search(r'^args\s*=\s*"([^"]*)"', updated_toml, flags=re.MULTILINE)
        if m:
            print(f"  patched args ({len(m.group(1))} B): ... {' '.join(m.group(1).split()[-6:])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
