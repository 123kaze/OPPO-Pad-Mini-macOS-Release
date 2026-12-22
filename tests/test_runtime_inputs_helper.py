#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/prepare_runtime_inputs.py (zero external deps, zero device I/O)."""
from __future__ import annotations

import importlib.util
import io
import plistlib
import shutil
import struct
import subprocess
import sys
import tarfile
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
            self.assertTrue((fake_unixnu / self.mod.ROOT_POLICY_REL / "OS/manifest.header.bin").is_file())
            updated = local_toml.read_text(encoding="utf-8")
            self.assertIn("data-128g.dbr", updated)
            self.assertNotIn("data-306g.dbr", updated)

    def test_find_opd_camera_binary_matches_kit_layout(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            cam_dir = Path(td)
            self.assertIsNone(self.mod._find_opd_camera_binary(cam_dir))

            # Loose file outside a bundle / Contents/MacOS must be ignored
            (cam_dir / "OPDCamera").write_bytes(b"not-a-bundle")
            self.assertIsNone(self.mod._find_opd_camera_binary(cam_dir))
            (cam_dir / "OPDCamera").unlink()

            # Standard OPDCamera-kit layout matching build_and_install.sh
            sysex = cam_dir / "OPDCamera.systemextension"
            macos_dir = sysex / "Contents/MacOS"
            macos_dir.mkdir(parents=True)
            info = {"CFBundleExecutable": "OPDCamera", "CFBundleIdentifier": "org.unixnu.opd-camera"}
            (sysex / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
            exe = macos_dir / "OPDCamera"
            exe.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 60)
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), exe)

            # Custom CFBundleExecutable in Info.plist is honored
            custom_exe = macos_dir / "OPDCameraCustom"
            custom_exe.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 60)
            info["CFBundleExecutable"] = "OPDCameraCustom"
            (sysex / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), custom_exe)

            # Path-traversal CFBundleExecutable is rejected and falls back safely
            info["CFBundleExecutable"] = "../Info.plist"
            (sysex / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), exe)

            # Corrupt Info.plist falls back safely to Contents/MacOS/OPDCamera
            (sysex / "Contents/Info.plist").write_bytes(b"<<<not-a-plist>>>")
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), exe)

            # Legacy executable name fallback still works
            exe.unlink()
            custom_exe.unlink()
            legacy_exe = macos_dir / "OPDCameraExtension"
            legacy_exe.write_bytes(b"\xcf\xfa\xed\xfe" + b"\x00" * 60)
            self.assertEqual(self.mod._find_opd_camera_binary(cam_dir), legacy_exe)

    def test_find_opd_camera_binary_on_shipped_kit(self) -> None:
        cam_tar = REPO_ROOT / "releases/companion/OPDCamera-kit.tar.zst"
        self.assertTrue(cam_tar.is_file(), f"missing companion kit: {cam_tar}")

        with tempfile.TemporaryDirectory() as td:
            cam_dir = Path(td)
            extracted = False
            if shutil.which("zstd"):
                with subprocess.Popen(["zstd", "-dc", str(cam_tar)], stdout=subprocess.PIPE) as p1:
                    try:
                        subprocess.run(["tar", "-xf", "-", "-C", str(cam_dir)], stdin=p1.stdout, check=True)
                    finally:
                        if p1.stdout:
                            p1.stdout.close()
                    self.assertEqual(p1.wait(), 0)
                extracted = True
            else:
                try:
                    from compression import zstd as stdlib_zstd  # type: ignore[import-not-found]
                except ImportError:
                    stdlib_zstd = None
                if stdlib_zstd is not None:
                    raw = stdlib_zstd.decompress(cam_tar.read_bytes())
                    with tarfile.open(fileobj=io.BytesIO(raw)) as tf:
                        if sys.version_info >= (3, 12):
                            tf.extractall(cam_dir, filter="data")
                        else:
                            tf.extractall(cam_dir)
                    extracted = True

            if not extracted:
                self.skipTest("neither `zstd` CLI nor Python 3.14 compression.zstd is available")

            found = self.mod._find_opd_camera_binary(cam_dir)
            self.assertIsNotNone(found, "failed to locate OPDCamera executable in OPDCamera-kit.tar.zst")
            assert found is not None
            self.assertEqual(
                found.relative_to(cam_dir).as_posix(),
                "OPDCamera.systemextension/Contents/MacOS/OPDCamera",
            )
            self.assertIn(found.read_bytes()[:4], (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe"))

    def test_ensure_root_policies_generates_valid_vroot01_headers_and_rejects_tamper(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fake_unixnu = Path(td) / "UniXNU"
            fake_unixnu.mkdir()
            meta = self.mod.ensure_root_policies(fake_unixnu)
            self.assertEqual(set(meta["windows"].keys()), {"OS", "SystemOS", "App"})
            policy_dir = fake_unixnu / self.mod.ROOT_POLICY_REL
            meta2 = self.mod.ensure_root_policies(fake_unixnu)
            self.assertEqual(meta["trusted_key_sha256"], meta2["trusted_key_sha256"])

            # Cross-check against UniXNU's own root_policies.validate() when available
            rp_py = REPO_ROOT / "work/UniXNU/scripts/unixnu/root_policies.py"
            if rp_py.is_file():
                sys.path.insert(0, str(REPO_ROOT / "work/UniXNU/scripts"))
                from unixnu import root_policies as upstream_rp
                for w in self.mod.PINNED_ROOT_WINDOWS:
                    out = upstream_rp.validate(policy_dir / w["name"], w["image_sha256"], w["volume_uuid"], full=False)
                    self.assertEqual(len(out["manifest.header.bin"]), 544)
                    self.assertEqual(len(out["trusted-key.bin"]), 395)

            # Corrupt 1 byte in OS/manifest.header.bin and verify rejection
            hdr_p = policy_dir / "OS/manifest.header.bin"
            bad = bytearray(hdr_p.read_bytes())
            bad[60] ^= 0xFF
            hdr_p.write_bytes(bad)
            with self.assertRaises(ValueError):
                self.mod.validate_root_policies(policy_dir)

    def test_vroot_content_digest_is_key_and_order_independent_and_mutation_sensitive(self) -> None:
        import hashlib

        expected_hex = "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1"
        self.assertEqual(self.mod.PINNED_ROOT_CONTENT_SHA256, expected_hex)

        def pack_bundle(headers: list[bytes]) -> bytes:
            cursor = 32 + 16 * len(headers)
            table = bytearray()
            for h in headers:
                table += struct.pack("<QQ", cursor, len(h))
                cursor += len(h)
            return struct.pack("<8sQQQ", b"VROOTB01", 1, len(headers), cursor) + bytes(table) + b"".join(headers)

        with tempfile.TemporaryDirectory() as td:
            u1 = Path(td) / "u1"
            u2 = Path(td) / "u2"
            u1.mkdir()
            u2.mkdir()
            m1 = self.mod.ensure_root_policies(u1)
            m2 = self.mod.ensure_root_policies(u2)
            # Two independent installations MUST have different RSA-3072 keys but identical VROOTC01 digest
            self.assertNotEqual(m1["trusted_key_sha256"], m2["trusted_key_sha256"])
            self.assertEqual(m1["root_content_sha256"], expected_hex)
            self.assertEqual(m2["root_content_sha256"], expected_hex)

            p1 = u1 / self.mod.ROOT_POLICY_REL
            p2 = u2 / self.mod.ROOT_POLICY_REL
            hdrs1 = [(p1 / name / "manifest.header.bin").read_bytes() for name in ("OS", "SystemOS", "App")]
            hdrs2 = [(p2 / name / "manifest.header.bin").read_bytes() for name in ("App", "OS", "SystemOS")]
            b1 = pack_bundle(hdrs1)
            b2 = pack_bundle(hdrs2)
            self.assertNotEqual(hashlib.sha256(b1).hexdigest(), hashlib.sha256(b2).hexdigest())
            self.assertEqual(self.mod.compute_root_content_sha256_from_bundle(b1), expected_hex)
            self.assertEqual(self.mod.compute_root_content_sha256_from_bundle(b2), expected_hex)

            # Flip 1 bit in volume_uuid / image_sha256 / table_sha256 -> digest MUST change
            for off in (40, 56, 88):
                mut = [bytearray(h) for h in hdrs1]
                mut[0][off] ^= 0x01
                mb = pack_bundle([bytes(h) for h in mut])
                self.assertNotEqual(self.mod.compute_root_content_sha256_from_bundle(mb), expected_hex)


if __name__ == "__main__":
    unittest.main()
