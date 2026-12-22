#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for cross-platform scripts/build_shngroot.py (zero network, zero device I/O)."""
from __future__ import annotations

import bz2
import hashlib
import importlib.util
import json
import plistlib
import shutil
import struct
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts/build_shngroot.py"


def load_mod():
    spec = importlib.util.spec_from_file_location("build_shngroot_mod", SCRIPT)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def make_synthetic_udif(path: Path, chunks_spec: list[tuple[int, bytes]]) -> bytes:
    """Build a minimal valid UDIF (.dmg) with RAW/ZERO_FILL/ZLIB/BZIP2 chunks."""
    data_fork = bytearray()
    entries = []
    expected = bytearray()
    sec_cursor = 0
    for kind, raw in chunks_spec:
        assert len(raw) % 512 == 0
        sec_len = len(raw) // 512
        off = len(data_fork)
        if kind == 0x00000000:  # ZERO_FILL
            stored = 0
            expected.extend(bytes(len(raw)))
        elif kind == 0x00000001:  # RAW
            data_fork.extend(raw)
            stored = len(raw)
            expected.extend(raw)
        elif kind == 0x80000005:  # ZLIB
            packed = zlib.compress(raw)
            data_fork.extend(packed)
            stored = len(packed)
            expected.extend(raw)
        elif kind == 0x80000006:  # BZIP2
            packed = bz2.compress(raw)
            data_fork.extend(packed)
            stored = len(packed)
            expected.extend(raw)
        else:
            raise AssertionError(f"Unsupported test chunk kind {kind:#x}")
        entries.append((kind, 0, sec_cursor, sec_len, off, stored))
        sec_cursor += sec_len
    entries.append((0xFFFFFFFF, 0, sec_cursor, 0, 0, 0))

    mish = bytearray(0xCC + 40 * len(entries))
    mish[0:4] = b"mish"
    struct.pack_into(">Q", mish, 8, 0)
    struct.pack_into(">Q", mish, 0x18, 0)
    struct.pack_into(">I", mish, 0xC8, len(entries))
    for i, row in enumerate(entries):
        struct.pack_into(">IIQQQQ", mish, 0xCC + 40 * i, *row)

    plist_bytes = plistlib.dumps({"resource-fork": {"blkx": [{"Data": bytes(mish)}]}})
    plist_off = len(data_fork)
    koly = bytearray(512)
    koly[0:4] = b"koly"
    struct.pack_into(">Q", koly, 0x18, 0)
    struct.pack_into(">QQ", koly, 0xD8, plist_off, len(plist_bytes))
    struct.pack_into(">Q", koly, 0x1EC, sec_cursor)

    path.write_bytes(bytes(data_fork) + plist_bytes + bytes(koly))
    return bytes(expected)


class TestBuildShngroot(unittest.TestCase):
    def setUp(self) -> None:
        self.mod = load_mod()

    def test_shngroot_roundtrip_and_tamper_detection(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_img = Path(td) / "test-shngroot.img"
            os_bytes = bytes([(i * 131) & 0xFF for i in range(4 * self.mod.BLOCK_4K)])
            sys_bytes = bytes([(i * 57 + 7) & 0xFF for i in range(2 * self.mod.BLOCK_4K)])
            specs = [
                {"name": "OS", "actual_bytes": len(os_bytes), "data": os_bytes},
                {"name": "SystemOS", "actual_bytes": len(sys_bytes), "data": sys_bytes},
            ]
            rep = self.mod.build_shngroot_from_streams(
                specs, lambda w: [w["data"][:5000], w["data"][5000:]], out_img, check_pins=False
            )
            ver = self.mod.verify_shngroot(out_img, check_pins=False)
            self.assertEqual(ver["version"], 2)
            self.assertEqual(ver["count"], 4)
            self.assertEqual(rep["image_bytes"], ver["image_bytes"])

            # Flip 1 byte inside OS window and confirm verify_shngroot rejects it
            raw = bytearray(out_img.read_bytes())
            os_off = ver["entries"]["OS"]["offset"]
            raw[os_off + 17] ^= 0x01
            tampered = Path(td) / "tampered.img"
            tampered.write_bytes(raw)
            with self.assertRaises(self.mod.BuildError):
                self.mod.verify_shngroot(tampered, check_pins=False)

    def test_verify_rejects_invalid_manifest_layout_with_valid_hashes(self) -> None:
        # Both windows contain the same bytes, so aliasing their offsets does not
        # cause a payload digest mismatch. The verifier must validate the layout.
        data = bytes(self.mod.BLOCK_4K)
        specs = [{"name": name, "actual_bytes": len(data), "data": data}
                 for name in ("OS", "SystemOS")]
        with tempfile.TemporaryDirectory() as td:
            img = Path(td) / "valid.img"
            self.mod.build_shngroot_from_streams(specs, lambda w: [w["data"]], img,
                                                check_pins=False)
            original = img.read_bytes()
            self.mod.verify_shngroot(img, check_pins=False)
            row0, row1, table0 = 24, 24 + 128, 24 + 256

            def invalid(label, mutate):
                with self.subTest(label=label):
                    broken = bytearray(original)
                    mutate(broken)
                    broken[4064:4096] = hashlib.sha256(broken[:4064]).digest()
                    path = Path(td) / "invalid.img"
                    path.write_bytes(broken)
                    with self.assertRaises(self.mod.BuildError):
                        self.mod.verify_shngroot(path, check_pins=False)

            invalid("declared size", lambda b: struct.pack_into("<Q", b, 16, len(b) + 4096))
            invalid("truncated padding", lambda b: b.__delitem__(slice(-4096, None)))
            invalid("wrong window flags", lambda b: struct.pack_into("<I", b, row0 + 52, 3))
            invalid("wrong window block size", lambda b: struct.pack_into("<I", b, row0 + 48, 4096))
            invalid("wrong table flags", lambda b: struct.pack_into("<I", b, table0 + 52, 1))
            invalid("duplicate entry name", lambda b: b.__setitem__(slice(row1, row1 + 32), b[row0:row0 + 32]))
            invalid("overlapping windows", lambda b: b.__setitem__(slice(row1 + 32, row1 + 40), b[row0 + 32:row0 + 40]))
            invalid("unaligned window", lambda b: struct.pack_into("<Q", b, row0 + 32, self.mod.MIB + 1))

            def empty_table(b):
                struct.pack_into("<Q", b, table0 + 40, 0)
                b[table0 + 56:table0 + 88] = hashlib.sha256(b"").digest()

            invalid("zero-length vroot table", empty_table)

            def oversized_table(b):
                offset = struct.unpack_from("<Q", b, table0 + 32)[0]
                struct.pack_into("<Q", b, table0 + 40, 64)
                b[table0 + 56:table0 + 88] = hashlib.sha256(b[offset:offset + 64]).digest()

            invalid("wrong hash table length", oversized_table)
            invalid("unpaired vroot table", lambda b: b.__setitem__(
                slice(table0, table0 + 32), b"Orphan.vroot".ljust(32, b"\x00")))

    def test_udif_reader_raw_and_compressed_chunks(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            raw_path = td_p / "plain.dmg"
            raw_data = b"RAWDISK!" * 1024
            raw_path.write_bytes(raw_data)
            img = self.mod.UdifImage(raw_path)
            self.assertEqual(img.size, len(raw_data))
            self.assertEqual(b"".join(img.blocks()), raw_data)

            udif_path = td_p / "compressed.dmg"
            expected = make_synthetic_udif(
                udif_path,
                [
                    (self.mod.UdifImage.RAW, b"A" * 1024),
                    (self.mod.UdifImage.ZERO_FILL, b"\x00" * 1536),
                    (self.mod.UdifImage.ZLIB, b"ZLIB_BLOCK_DATA!" * 128),
                    (self.mod.UdifImage.BZIP2, b"BZIP_BLOCK_DATA!" * 128),
                ],
            )
            udif = self.mod.UdifImage(udif_path)
            self.assertEqual(udif.size, len(expected))
            self.assertEqual(b"".join(udif.blocks()), expected)

    def test_resolve_aea_backend_cross_platform(self) -> None:
        with mock.patch.object(self.mod.platform, "system", return_value="Windows"):
            self.assertEqual(self.mod.resolve_aea_backend("auto"), "ipsw")
            self.assertEqual(self.mod.resolve_aea_backend("ipsw"), "ipsw")
            with self.assertRaises(self.mod.BuildError):
                self.mod.resolve_aea_backend("aea")

        with mock.patch.object(self.mod.platform, "system", return_value="Linux"):
            self.assertEqual(self.mod.resolve_aea_backend("auto"), "ipsw")
            with self.assertRaises(self.mod.BuildError):
                self.mod.resolve_aea_backend("aea")

    def test_decrypt_aea_ipsw_backend_on_windows_and_linux_with_delete(self) -> None:
        for host_os in ("Windows", "Linux"):
            with tempfile.TemporaryDirectory() as td:
                aea_path = Path(td) / "141-22233-021.dmg.aea"
                aea_path.write_bytes(b"FAKE_AEA_BYTES")
                expected_plain = b"DECRYPTED_RAW_OS_IMAGE" * 256
                calls: list[list[str]] = []

                def fake_run(cmd, capture_output=True, text=True):
                    calls.append(cmd)
                    if "--key" in cmd:
                        return subprocess.CompletedProcess(
                            cmd, 0, stdout="base64:QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVowMTIzNDU=\n", stderr=""
                        )
                    if "--key-val" in cmd and "--output" in cmd:
                        kv_idx = cmd.index("--key-val") + 1
                        self.assertFalse(cmd[kv_idx].startswith("base64:"))
                        out_idx = cmd.index("--output") + 1
                        out_dir = Path(cmd[out_idx])
                        (out_dir / "141-22233-021.dmg").write_bytes(expected_plain)
                        return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="Extracted AEA")
                    raise AssertionError(f"Unexpected command: {cmd}")

                with (
                    mock.patch.object(self.mod.platform, "system", return_value=host_os),
                    mock.patch.object(self.mod.shutil, "which", return_value="/usr/local/bin/ipsw"),
                    mock.patch.object(self.mod.subprocess, "run", side_effect=fake_run),
                ):
                    plain = self.mod.decrypt_aea_if_needed(aea_path, backend="auto", delete_aea=True)
                    self.assertEqual(plain.name, "141-22233-021.dmg")
                    self.assertEqual(plain.read_bytes(), expected_plain)
                    self.assertFalse(aea_path.exists(), "delete_aea=True should remove .aea after success")
                    meta = json.loads(plain.with_suffix(".dmg.json").read_text(encoding="utf-8"))
                    self.assertEqual(meta["backend"], "ipsw")
                    self.assertEqual(meta["size"], len(expected_plain))
                    self.assertEqual(len(calls), 2)

                    # Second call reuses decrypted cache without invoking ipsw again
                    plain2 = self.mod.decrypt_aea_if_needed(aea_path, backend="auto", delete_aea=True)
                    self.assertEqual(plain2, plain)
                    self.assertEqual(len(calls), 2)

    def test_live_ipsw_aea_decryption_when_tools_installed(self) -> None:
        """If both macOS /usr/bin/aea and blacktop/ipsw are present, verify real AEA1 round-trip."""
        if not (Path("/usr/bin/aea").is_file() and shutil.which("ipsw")):
            self.skipTest("Live AEA round-trip requires both /usr/bin/aea and ipsw")

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            src = td_p / "sample.dmg"
            payload = hashlib.sha256(b"opd2515-aea-test").digest() * 512  # 16 KiB
            src.write_bytes(payload)
            enc = td_p / "sample.dmg.aea"
            key_b64 = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="
            subprocess.run(
                ["/usr/bin/aea", "encrypt", "-i", str(src), "-o", str(enc), "-key-value", f"base64:{key_b64}"],
                check=True, capture_output=True,
            )
            src.unlink()

            real_run = subprocess.run

            def intercept_key_only(cmd, *args, **kwargs):
                if "--key" in cmd and "--key-val" not in cmd:
                    return subprocess.CompletedProcess(cmd, 0, stdout=f"base64:{key_b64}\n", stderr="")
                return real_run(cmd, *args, **kwargs)

            with mock.patch.object(self.mod.subprocess, "run", side_effect=intercept_key_only):
                plain = self.mod.decrypt_aea_if_needed(enc, backend="ipsw", delete_aea=False)
                self.assertEqual(plain.read_bytes(), payload)


if __name__ == "__main__":
    unittest.main()
