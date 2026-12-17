#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pack stock OPD2515 sensor registry files into a deterministic flat RO archive
(`inputs/sensors-registry/sensors_registry.bin`, gitignored) and write its SHA-256
pin manifest (`board/opd2515/configs/sensors-registry.pins`, tracked in Git).

Format (`OPDSNSR1`, little-endian):
  Header (16 bytes):
    char     magic[8]   = "OPDSNSR1"
    uint32_t count      = number of entries (sorted lexicographically by path)
    uint32_t totalBytes = total archive byte size
  Entry[count] (104 bytes each):
    char     path[96]   = NUL-terminated virtual relative path
    uint32_t offset     = byte offset from start of archive
    uint32_t size       = byte length of file payload
  Payload bytes (each entry starts at 4-byte aligned offset).
"""
from __future__ import annotations

import argparse
import hashlib
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MAGIC = b"OPDSNSR1"
ENTRY_FMT = "<96sII"
ENTRY_SIZE = struct.calcsize(ENTRY_FMT)  # 104 bytes
HEADER_FMT = "<8sII"
HEADER_SIZE = struct.calcsize(HEADER_FMT)  # 16 bytes

# SM8845P (alor / OPD2515) synthetic /sys/devices/soc0/* read-only values
SYNTHETIC_SOCINFO = {
    "socinfo/soc_id": b"727\n",
    "socinfo/hw_platform": b"MTP\n",
    "socinfo/platform_subtype": b"Unknown\n",
    "socinfo/platform_subtype_id": b"0\n",
    "socinfo/platform_version": b"65536\n",
    "socinfo/revision": b"1.0\n",
}


def collect_files(capture_root: Path) -> list[tuple[str, bytes]]:
    entries: dict[str, bytes] = {}

    # 1. /sys/devices/soc0/* (prefer live-pulled ground truth, fallback to verified OPD2515 values)
    soc0_dir = capture_root / "soc0"
    for k, default_v in SYNTHETIC_SOCINFO.items():
        fname = k.split("/", 1)[1]
        p = soc0_dir / fname
        if p.is_file() and p.stat().st_size > 0:
            raw = p.read_bytes().replace(b"\r\n", b"\n")
            if not raw.endswith(b"\n"):
                raw += b"\n"
            entries[k] = raw
        else:
            entries[k] = default_v

    # 2. /vendor/etc/sensors/sns_reg_config & ALL config/* (json.lst + 97 *.json files)
    vendor_sns = capture_root / "vendor/etc/sensors"
    reg_cfg = vendor_sns / "sns_reg_config"
    if not reg_cfg.is_file():
        raise FileNotFoundError(f"Missing {reg_cfg}")
    entries["sensors/sns_reg.conf"] = reg_cfg.read_bytes()

    cfg_dir = vendor_sns / "config"
    if cfg_dir.is_dir():
        for p in sorted(cfg_dir.iterdir()):
            if not p.is_file():
                continue
            vpath = f"sensors/config/{p.name}"
            if len(vpath.encode("utf-8")) >= 96:
                raise ValueError(f"Virtual path too long (>=96B): {vpath}")
            entries[vpath] = p.read_bytes()

    # 2b. /odm/etc/sensor/* & /odm/etc/sensor/config/* (OPD2515 board-specific icm456xx/tcs3720/ak09919/bu52053nvx)
    odm_sns = capture_root / "odm/etc/sensor"
    if not (odm_sns / "config/json_list").is_file():
        raise FileNotFoundError(f"Missing OPD2515 ODM sensor configs at {odm_sns / 'config/json_list'}")
    for p in sorted(odm_sns.iterdir()):
        if not p.is_file():
            continue
        vpath = f"odm/sensor/{p.name}"
        if len(vpath.encode("utf-8")) >= 96:
            raise ValueError(f"Virtual path too long (>=96B): {vpath}")
        entries[vpath] = p.read_bytes()
    for p in sorted((odm_sns / "config").iterdir()):
        if not p.is_file():
            continue
        vpath = f"odm/config/{p.name}"
        if len(vpath.encode("utf-8")) >= 96:
            raise ValueError(f"Virtual path too long (>=96B): {vpath}")
        entries[vpath] = p.read_bytes()

    # 3. /mnt/vendor/persist/sensors/registry/{sns_reg_version, parsed_file_list.csv}
    persist_root = capture_root / "mnt/vendor/persist/sensors/registry"
    for fname in ("sns_reg_version", "parsed_file_list.csv"):
        p = persist_root / fname
        if not p.is_file():
            raise FileNotFoundError(f"Missing {p}")
        entries[f"sensors/regroot/{fname}"] = p.read_bytes()

    # 4. All pre-parsed files in /mnt/vendor/persist/sensors/registry/registry/*
    reg_dir = persist_root / "registry"
    if not reg_dir.is_dir():
        raise FileNotFoundError(f"Missing {reg_dir}")
    for p in sorted(reg_dir.iterdir()):
        if not p.is_file():
            continue
        vpath = f"sensors/registry/{p.name}"
        if len(vpath.encode("utf-8")) >= 96:
            raise ValueError(f"Virtual path too long (>=96B): {vpath}")
        entries[vpath] = p.read_bytes()

    return sorted(entries.items(), key=lambda kv: kv[0].encode("utf-8"))


def build_archive(items: list[tuple[str, bytes]]) -> bytes:
    count = len(items)
    data_start = HEADER_SIZE + count * ENTRY_SIZE
    cursor = (data_start + 3) & ~3

    table = bytearray()
    payload = bytearray()
    if cursor > data_start:
        payload.extend(b"\x00" * (cursor - data_start))

    for vpath, blob in items:
        path_b = vpath.encode("utf-8")
        assert len(path_b) < 96
        table.extend(struct.pack(ENTRY_FMT, path_b, cursor, len(blob)))
        payload.extend(blob)
        cursor += len(blob)
        pad = (4 - (cursor & 3)) & 3
        if pad:
            payload.extend(b"\x00" * pad)
            cursor += pad

    total_bytes = HEADER_SIZE + len(table) + len(payload)
    assert total_bytes == cursor
    header = struct.pack(HEADER_FMT, MAGIC, count, total_bytes)
    return bytes(header) + bytes(table) + bytes(payload)


def main() -> int:
    ap = argparse.ArgumentParser(description="Pack OPD2515 sensor registry archive + .pins")
    ap.add_argument(
        "--capture-root",
        type=Path,
        default=ROOT / "capture/groundtruth/vendor_configs",
    )
    ap.add_argument(
        "--out",
        type=Path,
        default=ROOT / "inputs/sensors-registry/sensors_registry.bin",
    )
    ap.add_argument(
        "--pins",
        type=Path,
        default=ROOT / "board/opd2515/configs/sensors-registry.pins",
    )
    ap.add_argument("--write-pins", action="store_true", help="Write/update .pins manifest")
    args = ap.parse_args()

    items = collect_files(args.capture_root)
    blob = build_archive(items)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(blob)
    sha = hashlib.sha256(blob).hexdigest()
    print(f"Packed {len(items)} sensor registry files -> {args.out} ({len(blob)} bytes, sha256={sha})")

    if args.write_pins:
        pins_txt = (
            "# OPPO Pad Mini (OPD2515 / SM8845P alor) ADSP SSC Sensor Registry Archive SHA-256 pin.\n"
            "#\n"
            "# Proprietary sensor calibration & registry blobs are NEVER committed to Git;\n"
            "# local builds pack them read-only from capture/groundtruth/vendor_configs/ into\n"
            "# gitignored inputs/sensors-registry/sensors_registry.bin via:\n"
            "#   python3 scripts/pack_sensors_registry.py\n"
            "#\n"
            f"# Contains {len(items)} files: sns_reg_config, json.lst, sns_reg_version,\n"
            "# parsed_file_list.csv, all 339 pre-parsed persist/sensors/registry/registry/*\n"
            "# (icm456xx, sns_device_orient, tcs3720, bu52053nvx, ak0991x), and synthetic soc0/*.\n"
            "#\n"
            "# <sha256>                                                          <bytes>  <filename>\n"
            f"{sha}  {len(blob)}  sensors_registry.bin\n"
        )
        args.pins.write_text(pins_txt)
        print(f"Wrote pin manifest -> {args.pins}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
