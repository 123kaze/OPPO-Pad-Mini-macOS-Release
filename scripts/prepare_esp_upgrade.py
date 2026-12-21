#!/usr/bin/env python3
"""Host-side dual-slot ESP upgrade staging helper for OPPO Pad Mini (OPD2515).

Strictly read-only with respect to any physical device: NEVER runs adb, fastboot,
or dd, and NEVER touches block devices or GPT.

What it does:
  1. Extracts the 5 kernel payload files (`kernel.macho`, `.adt`, `.vroot`,
     `.trustcache`, `.gpuaddon`) from an uncompressed `opd2515-macos-27.3-boot.img`
     (Android Boot Image Header v0), renaming them to `kernel-<slot>.macho*`.
  2. Extracts the exact `args = "..."` kernel command line embedded in the new
     boot image's `unixnu.toml` and writes `kernel-args.txt`.
  3. Generates `Payloads/SHA256SUMS.txt` so you can verify integrity on the tablet
     immediately after copying to `/EFI/UniXNU/Payloads/`.
  4. If `--existing-toml` is provided, writes an updated `unixnu.toml` that modifies
     ONLY the targeted slot entry (`macos-next` by default; `macos-stable` requires
     `--promote-stable`), leaving the other slot and all other entries untouched,
     and prints a token-level diff of kernel boot-args.

Examples:
  # Stage v0.3.2 into the `next` canary slot (leaves `stable` untouched):
  python3 scripts/prepare_esp_upgrade.py releases/opd2515-macos-27.3-boot.img \\
      --slot next --existing-toml esp-backup/unixnu.toml.orig \\
      --set-ui-scale 4 --enable-boot-guard --out esp-stage/next

  # After verifying `next` boots cleanly, promote to `stable`:
  python3 scripts/prepare_esp_upgrade.py releases/opd2515-macos-27.3-boot.img \\
      --slot stable --promote-stable --existing-toml esp-backup/unixnu.toml.next \\
      --out esp-stage/stable
"""
from __future__ import annotations

import argparse
import hashlib
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

PAYLOAD_FILES = (
    "kernel.macho",
    "kernel.macho.adt",
    "kernel.macho.vroot",
    "kernel.macho.trustcache",
    "kernel.macho.gpuaddon",
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def align_up(val: int, page: int) -> int:
    return ((val + page - 1) // page) * page


def extract_ramdisk_bytes(boot_img: Path) -> bytes:
    with boot_img.open("rb") as f:
        hdr = f.read(4096)
    if len(hdr) < 4096 or hdr[:8] != b"ANDROID!":
        raise ValueError(f"{boot_img} is not a valid Android boot image (missing ANDROID! magic)")
    kernel_size, _, ramdisk_size, _, _, _, _, page_size, hdr_ver = struct.unpack_from("<9I", hdr, 8)
    if hdr_ver != 0 or page_size not in (2048, 4096):
        raise ValueError(f"Unsupported Android boot header version={hdr_ver}, page_size={page_size}")
    r_off = page_size + align_up(kernel_size, page_size)
    total = boot_img.stat().st_size
    if r_off + ramdisk_size > total:
        raise ValueError(f"Boot image truncated: need {r_off + ramdisk_size} bytes, got {total}")
    with boot_img.open("rb") as f:
        f.seek(r_off)
        return f.read(ramdisk_size)


def extract_from_fat32(
    ramdisk_path: Path,
    dst_dir: Path,
    optional_files: dict[str, str] | None = None,
) -> str:
    """Copy PAYLOAD_FILES (and any existing optional_files) into dst_dir and return unixnu.toml text."""
    if shutil.which("mcopy") and shutil.which("mtype"):
        for name in PAYLOAD_FILES:
            subprocess.run(
                ["mcopy", "-o", "-i", str(ramdisk_path), f"::/EFI/UniXNU/Payloads/{name}", str(dst_dir / name)],
                check=True,
            )
        for fat_rel, dst_name in (optional_files or {}).items():
            subprocess.run(
                ["mcopy", "-o", "-i", str(ramdisk_path), f"::/{fat_rel.lstrip('/')}", str(dst_dir / dst_name)],
                capture_output=True,
                check=False,
            )
        toml_text = subprocess.check_output(
            ["mtype", "-i", str(ramdisk_path), "::/EFI/UniXNU/unixnu.toml"],
            text=True,
        )
        return toml_text

    if shutil.which("hdiutil"):
        with tempfile.TemporaryDirectory(prefix="opd-fat32-mnt-") as mnt:
            raw = subprocess.check_output(
                [
                    "hdiutil",
                    "attach",
                    "-readonly",
                    "-nobrowse",
                    "-noverify",
                    "-mountpoint",
                    mnt,
                    "-imagekey",
                    "diskimage-class=CRawDiskImage",
                    "-plist",
                    str(ramdisk_path),
                ]
            )
            info = plistlib.loads(raw)
            dev_entry = None
            for ent in info.get("system-entities", []):
                dev = ent.get("dev-entry", "")
                if dev.startswith("/dev/disk"):
                    dev_entry = dev
                    break
            mount_point = Path(mnt)
            try:
                for name in PAYLOAD_FILES:
                    shutil.copy2(mount_point / "EFI" / "UniXNU" / "Payloads" / name, dst_dir / name)
                for fat_rel, dst_name in (optional_files or {}).items():
                    src = mount_point / fat_rel.lstrip("/")
                    if src.is_file():
                        shutil.copy2(src, dst_dir / dst_name)
                return (mount_point / "EFI" / "UniXNU" / "unixnu.toml").read_text(encoding="utf-8")
            finally:
                target = dev_entry or str(mount_point)
                r = subprocess.run(["hdiutil", "detach", "-quiet", target], check=False)
                if r.returncode != 0:
                    subprocess.run(["hdiutil", "detach", "-force", "-quiet", target], check=False)

    raise RuntimeError(
        "Neither `mtools` (mcopy/mtype) nor macOS `hdiutil` was found. "
        "Install mtools (`brew install mtools` or `apt install mtools`) and retry."
    )


def parse_xnu_args(toml_text: str) -> str:
    in_entry = False
    is_xnu = False
    for line in toml_text.splitlines():
        s = line.strip()
        if s == "[[entry]]":
            in_entry = True
            is_xnu = False
            continue
        if s.startswith("["):
            in_entry = False
            continue
        if in_entry and re.match(r'^type\s*=\s*"xnu"\s*$', s):
            is_xnu = True
        elif in_entry and is_xnu:
            m = re.match(r'^args\s*=\s*"(.*)"\s*$', s)
            if m:
                return m.group(1)
    raise ValueError("Could not find `args = \"...\"` for a `type = \"xnu\"` entry in unixnu.toml")


def patch_slot_toml(existing_text: str, entry_id: str, new_args: str) -> tuple[str, str | None]:
    """Replace only the `args = "..."` line inside `[[entry]]` with `id = "<entry_id>"`."""
    lines = existing_text.splitlines(keepends=True)
    in_entry = False
    matched_entry = False
    replaced = False
    old_args: str | None = None
    out: list[str] = []

    for line in lines:
        s = line.strip()
        if s == "[[entry]]":
            in_entry = True
            matched_entry = False
            out.append(line)
            continue
        if s.startswith("["):
            in_entry = False
            matched_entry = False
            out.append(line)
            continue
        if in_entry and re.match(rf'^id\s*=\s*"{re.escape(entry_id)}"\s*$', s):
            matched_entry = True
            out.append(line)
            continue
        if in_entry and matched_entry and not replaced:
            m = re.match(r'^(\s*args\s*=\s*)"(.*)"(\s*)$', line.rstrip("\r\n"))
            if m:
                old_args = m.group(2)
                eol = "\r\n" if line.endswith("\r\n") else "\n"
                out.append(f'{m.group(1)}"{new_args}"{m.group(3)}{eol}')
                replaced = True
                continue
        out.append(line)

    if not replaced:
        raise ValueError(
            f'Could not find `[[entry]]` with `id = "{entry_id}"` and an `args = "..."` line in the provided unixnu.toml'
        )
    return "".join(out), old_args


def ensure_ui_scale(toml_text: str, scale: int) -> tuple[str, bool]:
    """Ensure `[ui]` has `scale = <scale>` without disturbing other sections."""
    lines = toml_text.splitlines(keepends=True)
    out: list[str] = []
    in_ui = False
    found_ui = False
    replaced = False
    eol = "\r\n" if "\r\n" in toml_text else "\n"

    for line in lines:
        s = line.strip()
        if re.fullmatch(r"\[ui\](?:\s*#.*)?", s):
            in_ui = True
            found_ui = True
            out.append(line)
            continue
        if s.startswith("["):
            if in_ui and not replaced:
                out.append(f"scale = {scale}{eol}")
                replaced = True
            in_ui = False
            out.append(line)
            continue
        if in_ui and not replaced and re.match(r"^scale\s*=", s):
            comment = re.search(r"[ \t]*#.*$", line.rstrip("\r\n"))
            suffix = comment.group(0) if comment else ""
            out.append(f"scale = {scale}{suffix}{eol}")
            replaced = True
            continue
        out.append(line)

    if in_ui and not replaced:
        if out and not out[-1].endswith(("\n", "\r")):
            out.append(eol)
        out.append(f"scale = {scale}{eol}")
        replaced = True

    if not found_ui:
        # Insert `[ui]\nscale = <scale>` right before the first `[[driver]]` or `[[entry]]` or `[kits]`.
        block = f"[ui]{eol}scale = {scale}{eol}{eol}"
        inserted = False
        rebuilt: list[str] = []
        for line in out:
            s = line.strip()
            if not inserted and s in ("[kits]", "[[driver]]", "[[entry]]"):
                rebuilt.append(block)
                inserted = True
            rebuilt.append(line)
        if not inserted:
            if rebuilt and not rebuilt[-1].endswith(("\n", "\r")):
                rebuilt.append(eol)
            rebuilt.append(f"{eol}{block}")
        return "".join(rebuilt), True

    return "".join(out), "".join(out) != toml_text


def ensure_boot_guard(
    toml_text: str,
    fallback: str = "macos-stable",
    max_failures: int = 2,
    platform: str = "qcom-sm8845",
) -> tuple[str, bool]:
    """Ensure `[boot]` contains `fallback`, `max_failures`, and `boot_guard_platform`."""
    lines = toml_text.splitlines(keepends=True)
    out: list[str] = []
    in_boot = False
    found_boot = False
    seen_fb = False
    seen_mf = False
    seen_plat = False
    eol = "\r\n" if "\r\n" in toml_text else "\n"

    def flush_missing() -> None:
        nonlocal seen_fb, seen_mf, seen_plat
        missing_keys = not seen_fb or not seen_mf or (platform and not seen_plat)
        if missing_keys and out and not out[-1].endswith(("\n", "\r")):
            out.append(eol)
        if not seen_fb:
            out.append(f'fallback = "{fallback}"{eol}')
            seen_fb = True
        if not seen_mf:
            out.append(f"max_failures = {max_failures}{eol}")
            seen_mf = True
        if platform and not seen_plat:
            out.append(f'boot_guard_platform = "{platform}"{eol}')
            seen_plat = True

    for line in lines:
        s = line.strip()
        if re.fullmatch(r"\[boot\](?:\s*#.*)?", s):
            in_boot = True
            found_boot = True
            out.append(line)
            continue
        if s.startswith("["):
            if in_boot:
                flush_missing()
            in_boot = False
            out.append(line)
            continue
        if in_boot and re.match(r'^fallback\s*=', s):
            out.append(f'fallback = "{fallback}"{eol}')
            seen_fb = True
            continue
        if in_boot and re.match(r'^max_failures\s*=', s):
            out.append(f"max_failures = {max_failures}{eol}")
            seen_mf = True
            continue
        if in_boot and platform and re.match(r'^boot_guard_platform\s*=', s):
            out.append(f'boot_guard_platform = "{platform}"{eol}')
            seen_plat = True
            continue
        out.append(line)

    if in_boot:
        flush_missing()

    if not found_boot:
        plat_line = f'boot_guard_platform = "{platform}"{eol}' if platform else ""
        block = f'[boot]{eol}fallback = "{fallback}"{eol}max_failures = {max_failures}{eol}{plat_line}{eol}'
        # A table starts a new scope. Keep top-level keys (e.g. version) above it.
        insert_at = next((i for i, line in enumerate(out) if line.lstrip().startswith("[")), len(out))
        if insert_at > 0 and not out[insert_at - 1].endswith(("\n", "\r")):
            block = eol + block
        out.insert(insert_at, block)

    res = "".join(out)
    return res, res != toml_text


def format_args_diff(old_args: str, new_args: str) -> str:
    old_toks = old_args.split()
    new_toks = new_args.split()
    removed = [t for t in old_toks if t not in new_toks]
    added = [t for t in new_toks if t not in old_toks]
    if not removed and not added:
        return "  (identical — no boot-arg changes)"
    parts = []
    if removed:
        parts.append("  removed: " + " ".join(removed))
    if added:
        parts.append("  added:   " + " ".join(added))
    return "\n".join(parts)


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Stage dual-slot kernel payloads and patched unixnu.toml for OPD2515 ESP upgrade (host-side only)."
    )
    ap.add_argument("boot_img", type=Path, help="Path to uncompressed opd2515-macos-27.3-boot.img")
    ap.add_argument(
        "--slot",
        choices=("next", "stable"),
        default="next",
        help="Target slot prefix (default: next; stable requires --promote-stable)",
    )
    ap.add_argument(
        "--promote-stable",
        action="store_true",
        help="Explicitly allow staging files for the `stable` fallback slot",
    )
    ap.add_argument(
        "--existing-toml",
        type=Path,
        default=None,
        help="Path to current unixnu.toml pulled from p17 unixnu_esp; writes patched copy to <out>/unixnu.toml",
    )
    ap.add_argument(
        "--set-ui-scale",
        type=int,
        default=None,
        help="Optional: ensure `[ui] scale = N` (e.g. 4 for OPD2515 portrait) in patched --existing-toml",
    )
    ap.add_argument(
        "--enable-boot-guard",
        action="store_true",
        help="Optional: ensure `[boot]` has `fallback = \"macos-stable\"` and `max_failures = 2` in patched --existing-toml",
    )
    ap.add_argument("--out", type=Path, required=True, help="Local host output directory (never a block device)")
    args = ap.parse_args()

    if args.slot == "stable" and not args.promote_stable:
        print("ERROR: refusing to stage `stable` slot without --promote-stable.", file=sys.stderr)
        print("  Recommended: stage and verify `--slot next` first, then re-run with `--slot stable --promote-stable`.", file=sys.stderr)
        return 2

    if not args.boot_img.is_file():
        print(f"ERROR: boot image not found: {args.boot_img}", file=sys.stderr)
        print("  Tip: run `bash scripts/boot_macos.sh --decompress-only` first.", file=sys.stderr)
        return 1

    payloads_out = args.out / "Payloads"
    payloads_out.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="opd2515-esp-stage-") as td:
        td_path = Path(td)
        ramdisk_path = td_path / "payload-ramdisk.fat32.img"
        print(f"[1/3] Extracting FAT32 payload ramdisk from {args.boot_img}...")
        ramdisk_path.write_bytes(extract_ramdisk_bytes(args.boot_img))

        raw_dir = td_path / "raw"
        raw_dir.mkdir()
        print("[2/3] Reading kernel payload bundle and embedded unixnu.toml...")
        embedded_toml = extract_from_fat32(ramdisk_path, raw_dir)
        new_args = parse_xnu_args(embedded_toml)

        sum_lines = [f"# OPD2515 ESP slot `{args.slot}` payload SHA-256 (source: {args.boot_img.name})"]
        total_bytes = 0
        for name in PAYLOAD_FILES:
            suffix = name[len("kernel.macho"):]
            dst_name = f"kernel-{args.slot}.macho{suffix}"
            src = raw_dir / name
            dst = payloads_out / dst_name
            shutil.copy2(src, dst)
            sz = dst.stat().st_size
            digest = sha256_file(dst)
            total_bytes += sz
            sum_lines.append(f"{digest}  {dst_name}")
            print(f"  {dst_name:32s} {sz:11,d} B  sha256={digest[:16]}...")

        sums_path = payloads_out / f"SHA256SUMS-{args.slot}.txt"
        sums_path.write_text("\n".join(sum_lines) + "\n", encoding="utf-8")
        (args.out / "kernel-args.txt").write_text(new_args + "\n", encoding="utf-8")
        print(f"  Total staged ({args.slot}): {total_bytes / 1048576.0:.2f} MiB -> {payloads_out}")
        print(f"  Checksums written to: {sums_path}")

    print("[3/3] Preparing unixnu.toml...")
    repo_root = Path(__file__).resolve().parent.parent
    tmpl_path = repo_root / "releases" / "efi" / "unixnu.toml.template"
    if args.existing_toml is not None:
        if not args.existing_toml.is_file():
            print(f"ERROR: --existing-toml not found: {args.existing_toml}", file=sys.stderr)
            return 1
        existing_text = args.existing_toml.read_bytes().decode("utf-8")
        entry_id = f"macos-{args.slot}"
        patched_text, old_args = patch_slot_toml(existing_text, entry_id, new_args)
        if args.set_ui_scale is not None:
            if args.set_ui_scale < 1 or args.set_ui_scale > 12:
                print(f"ERROR: --set-ui-scale must be 1..12 (got {args.set_ui_scale})", file=sys.stderr)
                return 2
            patched_text, ui_changed = ensure_ui_scale(patched_text, args.set_ui_scale)
            print(f"  Applied `[ui] scale = {args.set_ui_scale}` ({'updated' if ui_changed else 'already set'})")
        elif "[ui]" not in patched_text:
            print("  Tip: your existing unixnu.toml has no `[ui]` section; pass `--set-ui-scale 4` so all menu entries fit on portrait 1680x2520.")
        if args.enable_boot_guard:
            patched_text, bg_changed = ensure_boot_guard(patched_text)
            print(f"  Applied `[boot]` Boot Guard (`fallback = \"macos-stable\"`, `max_failures = 2`, {'updated' if bg_changed else 'already set'})")
        out_toml = args.out / "unixnu.toml"
        out_toml.write_bytes(patched_text.encode("utf-8"))
        print(f"  Updated ONLY `id = \"{entry_id}\"` -> {out_toml}")
        if old_args is not None:
            print(f"  Boot-args diff for `{entry_id}`:")
            print(format_args_diff(old_args, new_args))
    elif tmpl_path.is_file():
        tmpl = tmpl_path.read_text(encoding="utf-8")
        out_toml = args.out / "unixnu.toml.template-filled"
        out_toml.write_text(tmpl.replace("@KERNEL_ARGS@", new_args), encoding="utf-8")
        print(f"  No --existing-toml supplied; wrote reference template (both slots set to new args) -> {out_toml}")
        print("  For safe dual-slot upgrades, prefer passing `--existing-toml` pulled from your tablet's unixnu_esp.")

    print("DONE. Follow docs/UPGRADE_GUIDE.md to copy these staged files into /EFI/UniXNU/ safely.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
