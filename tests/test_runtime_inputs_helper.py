#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/prepare_runtime_inputs.py (zero external deps, zero device I/O)."""
from __future__ import annotations

import importlib.util
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts/prepare_runtime_inputs.py"


def load_mod():
    spec = importlib.util.spec_from_file_location("prepare_runtime_inputs", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def make_synthetic_addon(path: Path, entries: list[tuple[str, int, bytes]]) -> None:
    def pad(b: bytes) -> bytes:
        return b + bytes(-len(b) % 8)

    body = b""
    for name, mode, data in entries:
        raw = name.encode("utf-8") + b"\0"
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(raw), mode, len(data), len(packed)) + pad(raw) + pad(packed)
    path.write_bytes(b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + body)


def make_synthetic_trust_bundle(path: Path, modules_hashes: list[list[bytes]]) -> None:
    mods: list[bytes] = []
    for idx, hashes in enumerate(modules_hashes):
        ident = uuid.uuid5(uuid.NAMESPACE_URL, f"opd2515-test-{idx}").bytes
        mod = struct.pack("<I16sI", 2, ident, len(hashes))
        for h in sorted(hashes):
            mod += h + bytes([2, 0, 0, 0])
        mods.append(mod)
    cursor = 4 + 4 * len(mods)
    offsets: list[int] = []
    for m in mods:
        offsets.append(cursor)
        cursor += len(m)
    path.write_bytes(struct.pack(f"<{1 + len(mods)}I", len(mods), *offsets) + b"".join(mods))


def make_synthetic_dbr(path: Path, logical_gib: int, vol_uuid: str) -> None:
    page = bytearray(4096)
    page[32:36] = b"APSB"
    page[240:256] = uuid.UUID(vol_uuid).bytes
    logical = logical_gib * (1024**3)
    hdr = struct.pack("<8sIIQQ", b"DBRDISK1", 1, 4096, logical, 1)
    ext = struct.pack("<QQ", 0, 4096)
    path.write_bytes(hdr + ext + bytes(page))


class TestPrepareRuntimeInputs(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_mod()

    def test_validate_gpu_addon_and_reject_corrupt(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "gpu.bin"
            make_synthetic_addon(
                p,
                [
                    ("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0o755, b"METAL"),
                    ("sbin/BlueTool", 0o755, b"BT"),
                ],
            )
            meta = self.mod.validate_gpu_addon(p)
            self.assertEqual(meta["entry_count"], 2)
            self.assertTrue(meta["has_native_adreno_metal"])
            self.assertTrue(meta["has_bluetool"])

            bad = Path(td) / "bad.bin"
            bad.write_bytes(b"NOTADDON1234567890123456")
            with self.assertRaises(ValueError):
                self.mod.validate_gpu_addon(bad)

    def test_validate_trust_bundle_and_reject_unsorted(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "trust.bundle"
            h1 = bytes([0x01] * 20)
            h2 = bytes([0x02] * 20)
            h3 = bytes([0xAA] * 20)
            make_synthetic_trust_bundle(p, [[h1, h2], [h3]])
            meta = self.mod.validate_trust_bundle(p)
            self.assertEqual(meta["module_count"], 2)
            self.assertEqual(meta["total_entries"], 3)

            # Corrupt order: swap h2 before h1
            raw = bytearray(p.read_bytes())
            off0 = struct.unpack_from("<I", raw, 4)[0]
            e0 = bytes(raw[off0 + 24 : off0 + 48])
            e1 = bytes(raw[off0 + 48 : off0 + 72])
            raw[off0 + 24 : off0 + 48] = e1
            raw[off0 + 48 : off0 + 72] = e0
            bad = Path(td) / "unsorted.bundle"
            bad.write_bytes(raw)
            with self.assertRaises(ValueError):
                self.mod.validate_trust_bundle(bad)

    def test_validate_dbr_seed_and_uuid_guard(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "data-128g.dbr"
            make_synthetic_dbr(p, 128, self.mod.DEFAULT_VOLUME_UUID)
            meta = self.mod.validate_dbr_seed(p)
            self.assertEqual(meta["logical_gib"], 128)
            self.assertIn(self.mod.DEFAULT_VOLUME_UUID, meta["volume_uuids"])

            wrong = Path(td) / "wrong.dbr"
            make_synthetic_dbr(wrong, 128, "11111111-2222-3333-4444-555555555555")
            with self.assertRaises(ValueError):
                self.mod.validate_dbr_seed(wrong)

    def test_import_from_esp_dir_updates_toml_for_256gb_seed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            fake_unixnu = td_p / "UniXNU"
            fake_unixnu.mkdir()
            local_toml = fake_unixnu / "unixnu.local.toml"
            local_toml.write_text(
                '[build]\n'
                'device = "../../board/opd2515"\n'
                'owner_trust_cache = "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/opd2515-owner-trust-gpu.bundle"\n'
                'gpu_addon = "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/opd2515-gpu-addon.bin"\n'
                'data_ramdisk = "out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/data-306g.dbr"\n',
                encoding="utf-8",
            )

            esp_payloads = td_p / "esp/EFI/UniXNU/Payloads"
            esp_payloads.mkdir(parents=True)
            make_synthetic_addon(
                esp_payloads / "kernel-stable.macho.gpuaddon",
                [
                    ("GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal", 0o755, b"METAL"),
                    ("sbin/BlueTool", 0o755, b"BT"),
                ],
            )
            make_synthetic_trust_bundle(
                esp_payloads / "kernel-stable.macho.trustcache",
                [[bytes([0x10] * 20)], [bytes([0x20] * 20)]],
            )
            make_synthetic_dbr(
                esp_payloads / "scratch-data.img",
                128,
                self.mod.DEFAULT_VOLUME_UUID,
            )

            r = subprocess.run(
                [
                    sys.executable, str(SCRIPT),
                    "--unixnu", str(fake_unixnu),
                    "import-from-esp", "--esp-dir", str(td_p / "esp"),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(r.returncode, 0, msg=r.stdout + r.stderr)
            rt_dir = fake_unixnu / self.mod.RUNTIME_REL
            self.assertTrue((rt_dir / "opd2515-gpu-addon.bin").is_file())
            self.assertTrue((rt_dir / "opd2515-owner-trust-gpu.bundle").is_file())
            self.assertTrue((rt_dir / "data-128g.dbr").is_file())
            updated = local_toml.read_text(encoding="utf-8")
            self.assertIn("data-128g.dbr", updated)
            self.assertNotIn("data-306g.dbr", updated)


if __name__ == "__main__":
    unittest.main()
