#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Create a 2 GiB volatile sparse macOS APFS Data seed (data.dbr) for OPD2515 Stage 3 bring-up.

Why 2 GiB (0x80000000):
  NativeRamBlock.cpp switches to store-backed-only `isBig` mode whenever logical > 2 GiB,
  refusing writes unless a read-write UFS persistence overlay is open. During Stage 3 first-boot
  verification UFS remains strictly read-only (wr=0), so a 2 GiB sparse packed seed exercises
  full writable macOS Data in RAM while occupying only ~20 MiB in payload.img.

Reuses all ownership/template/account/auto-login/UUID logic from UniXNU's make-macos-data-seed.py.
Host-only: never touches any connected device or partition.
"""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import uuid


DEFAULT_COMPUTER_NAME = 'OPPO Pad Mini'
DEFAULT_LOCAL_HOST_NAME = 'OPPO-Pad-Mini'
SYSCONFIG_PREFS = 'Library/Preferences/SystemConfiguration/preferences.plist'
CF_STRING_ENCODING_UTF8 = 0x08000100


def add_device_names(upstream, mount: Path, computer_name: str | None,
                     local_host_name: str | None, host_name: str | None = None):
    """Pre-seed macOS SystemConfiguration device names for fresh community Data seeds."""
    if not (computer_name or local_host_name or host_name):
        return
    path = mount / SYSCONFIG_PREFS
    prefs = upstream.plistlib.loads(path.read_bytes()) if path.is_file() else {}
    system = prefs.setdefault('System', {})
    if computer_name or host_name:
        sys_info = system.setdefault('System', {})
        if computer_name:
            sys_info['ComputerName'] = computer_name
            sys_info['ComputerNameEncoding'] = CF_STRING_ENCODING_UTF8
        if host_name:
            sys_info['HostName'] = host_name
    if local_host_name:
        hostnames = system.setdefault('Network', {}).setdefault('HostNames', {})
        hostnames['LocalHostName'] = local_host_name
    upstream.write_root(path, upstream.plistlib.dumps(prefs, fmt=upstream.plistlib.FMT_XML), 0o644)


def load_upstream(unixnu_root: Path):
    scripts_dir = unixnu_root / 'scripts'
    sys.path.insert(0, str(scripts_dir))
    sys.path.insert(0, str(unixnu_root / 'drivers/DarwinBoot/Test'))
    spec = importlib.util.spec_from_file_location(
        'make_macos_data_seed', scripts_dir / 'make-macos-data-seed.py'
    )
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    import packed_ramdisk  # noqa: E402
    return mod, packed_ramdisk


def main():
    repo_root = Path(__file__).resolve().parents[3]
    default_unixnu = repo_root / 'work/UniXNU'
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('os_image', type=Path, help='Read-only OS.raw.dmg or mounted system volume')
    ap.add_argument('output', type=Path, help='Output sparse packed .dbr path')
    ap.add_argument('--gib', type=int, default=2, choices=[2], help='Logical APFS size in GiB (must be 2 for RAM-only)')
    ap.add_argument('--skip-setup', action='store_true', help='Skip Setup Assistant (.AppleSetupDone + managed plist)')
    ap.add_argument('--user', default=None, help='Local admin account NAME:PASSWORD')
    ap.add_argument('--real-name', default=None, help='Display name for --user')
    ap.add_argument('--auto-login', action='store_true', help='Configure loginwindow autoLoginUser + kcpassword')
    ap.add_argument('--computer-name', default=DEFAULT_COMPUTER_NAME,
                    help=f'Pre-seeded SystemConfiguration ComputerName (default: {DEFAULT_COMPUTER_NAME!r}; empty to omit)')
    ap.add_argument('--local-host-name', default=DEFAULT_LOCAL_HOST_NAME,
                    help=f'Pre-seeded SystemConfiguration LocalHostName (default: {DEFAULT_LOCAL_HOST_NAME!r}; empty to omit)')
    ap.add_argument('--host-name', default=None,
                    help='Optional SystemConfiguration HostName (default: unset so macOS derives <LocalHostName>.local)')
    ap.add_argument('--volume-uuid', type=uuid.UUID, required=True, help='Fixed Data volume UUID matching defconfig')
    ap.add_argument('--unixnu', type=Path, default=default_unixnu, help='Path to work/UniXNU checkout')
    args = ap.parse_args()

    if os.geteuid() != 0:
        ap.error('run as root (sudo): macOS Data template must preserve system owners (root, _windowserver, etc.)')
    if args.auto_login and not args.user:
        ap.error('--auto-login requires --user NAME:PASSWORD')
    if args.output.exists():
        ap.error(f'refuse to overwrite existing {args.output}; remove it explicitly if regenerating')

    upstream, packed_ramdisk = load_upstream(args.unixnu.resolve())
    owner = os.environ.get('SUDO_UID'), os.environ.get('SUDO_GID')
    upstream.prepare_output_directory(args.output.parent, owner)

    def run_build(os_mount: Path):
        template = os_mount / upstream.TEMPLATE
        if not (os_mount / 'sbin/launchd').is_file() or not (os_mount / 'usr/share/firmlinks').is_file():
            ap.error(f'{os_mount}: not a macOS IPSW system volume')
        if not template.is_dir():
            ap.error(f'{os_mount}: missing {upstream.TEMPLATE}')

        with tempfile.TemporaryDirectory(prefix='opd2515-ram-data-', dir=args.output.parent) as td:
            work = Path(td)
            raw = work / 'seed-2g.cdr'
            # Copy template into scratch, link read-only files/dirs back to OS template, then copy into fresh 2 GiB APFS.
            with upstream.new_volume(work / 'scratch.cdr', '2g') as scratch:
                upstream.copy_template(template, scratch)
                if args.skip_setup:
                    done = scratch / 'private/var/db/.AppleSetupDone'
                    done.touch()
                    os.chown(done, 0, 0)
                    done.chmod(0o644)
                if args.user:
                    upstream.add_user(scratch / upstream.DSLOCAL, *args.user.split(':', 1), real_name=args.real_name)
                upstream.link_template_directories(scratch)
                kept, linked = upstream.link_template_files(scratch)
                if args.skip_setup:
                    upstream.write_root(
                        scratch / upstream.SETUP_SKIP,
                        upstream.plistlib.dumps({'SkipSetupItems': upstream.SETUP_SKIP_ITEMS}, fmt=upstream.plistlib.FMT_XML),
                        0o644,
                    )
                if args.user:
                    upstream.add_home(template, scratch, args.user.split(':', 1)[0])
                if args.auto_login:
                    upstream.add_auto_login(scratch, *args.user.split(':', 1))
                add_device_names(upstream, scratch, args.computer_name, args.local_host_name, args.host_name)
                upstream.remove_volume_logs(scratch)
                # Fresh 2 GiB APFS volume holds only the kept files + symlinks; zero blocks are omitted by packed_ramdisk.
                with upstream.new_volume(raw, f'{args.gib}g') as mount:
                    subprocess.run(['ditto', scratch, mount], check=True)
                    upstream.remove_volume_logs(mount)
            (work / 'scratch.cdr').unlink()
            print(f'{kept} template files copied, {linked} linked to /{upstream.TEMPLATE}, '
                  f'{len(upstream.READONLY)} directories linked', file=sys.stderr)

            upstream.set_volume_uuid(raw, args.volume_uuid)
            candidate = work / 'data.dbr'
            meta = packed_ramdisk.pack(raw, candidate)

            # Readback verify logical size == 2 GiB and single volume UUID == args.volume_uuid.
            blob = candidate.read_bytes()
            logical, extents = packed_ramdisk.regions(blob)
            if logical != args.gib * (1024 ** 3):
                raise SystemExit(f'unexpected logical size {logical}, expected {args.gib * (1024 ** 3)}')
            found_uuids = set()
            for _, data in extents:
                for at in range(0, len(data), 4096):
                    blk = data[at:at + 4096]
                    if blk[32:36] == b'APSB':
                        found_uuids.add(str(uuid.UUID(bytes=bytes(blk[240:256]))).upper())
            expected_uuid = str(args.volume_uuid).upper()
            if found_uuids != {expected_uuid}:
                raise SystemExit(f'UUID verification failed: expected {{{expected_uuid}}}, found {found_uuids}')

            if owner[0] and owner[1]:
                os.chown(candidate, int(owner[0]), int(owner[1]))
            candidate.replace(args.output)
            sha256 = hashlib.sha256(blob).hexdigest()
            print(json.dumps({
                'output': str(args.output),
                'packed_bytes': len(blob),
                'logical_bytes': logical,
                'volume_uuid': expected_uuid,
                'sha256': sha256,
                **meta,
            }, indent=2))

    if args.os_image.is_file():
        with upstream.os_mount(args.os_image) as mount_point:
            run_build(mount_point)
    else:
        run_build(args.os_image)


if __name__ == '__main__':
    main()
