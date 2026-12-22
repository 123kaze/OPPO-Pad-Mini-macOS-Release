#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-side regression tests for on-device OTA defconfig reuse."""
from __future__ import annotations

import io
import os
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
import ota_local_build as olb


class OtaDefconfigCacheTests(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.workspace = self.root / "workspace"
        self.unixnu = self.workspace / "work/UniXNU"
        self.unixnu.mkdir(parents=True)
        (self.unixnu / ".git").mkdir()
        self.upstream_sha = "a" * 40
        self.upstream_dirty = False
        self.config = self.unixnu / olb.RUNTIME_REL.parent / ".config"
        self.stamp = self.config.parent / "tree/.ota_defconfig_sha"
        self.tar = self.root / "source.tar.gz"
        self.write_source(b"CONFIG_TEST=y\n")
        self.llvm_bin = self.root / "llvm/bin"
        self.defconfig_calls = 0
        self.fail_defconfig = False
        self.create_config = True

    def write_source(self, config: bytes) -> None:
        entries = {
            "README.md": b"synthetic source\n",
            "board/opd2515/board.toml": b"[board]\nname = \"opd2515\"\n",
            "board/opd2515/configs/opd2515_macos_defconfig": config,
        }
        with tarfile.open(self.tar, "w:gz") as tf:
            for name, data in entries.items():
                item = tarfile.TarInfo(name)
                item.size = len(data)
                tf.addfile(item, io.BytesIO(data))

    def fake_run(self, cmd, *args, **kwargs):
        if isinstance(cmd, list) and cmd[:1] == ["./unixnu"]:
            if cmd[1] == "defconfig":
                self.defconfig_calls += 1
                if self.create_config:
                    self.config.parent.mkdir(parents=True, exist_ok=True)
                    self.config.write_text(f"CONFIG_MOCK={self.defconfig_calls}\n", encoding="utf-8")
                if self.fail_defconfig:
                    raise subprocess.CalledProcessError(1, cmd)
            elif cmd[1] == "payload":
                image = self.unixnu / olb.PAYLOAD_IMG_REL
                image.parent.mkdir(parents=True, exist_ok=True)
                image.write_bytes(b"synthetic")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and cmd[-2:] == ["rev-parse", "HEAD"]:
            return subprocess.CompletedProcess(cmd, 0, stdout=self.upstream_sha + "\n", stderr="")
        if isinstance(cmd, list) and cmd[0] == "git" and "status" in cmd:
            return subprocess.CompletedProcess(cmd, 0, stdout=" M profiles/test.config\n" if self.upstream_dirty else "", stderr="")
        self.fail(f"Unexpected host command: {cmd}")

    def build(self) -> None:
        with (patch.object(olb.os, "environ", dict(os.environ, OPD_OTA_BUILDER_MOCK_CMD="")),
              patch.object(olb.os, "symlink"),
              patch.object(olb, "discover_llvm_bin", return_value=self.llvm_bin),
              patch.object(olb, "discover_dtc", return_value=self.root / "dtc"),
              patch.object(olb, "ensure_kernelcache_link", return_value=self.root / "kc"),
              patch.object(olb, "extract_payloads_from_fat32", return_value=("args", [])),
              patch.object(olb.subprocess, "run", side_effect=self.fake_run)):
            result = olb.build_from_source_tarball(source_tarball=self.tar, workspace=self.workspace,
                                                   out_dir=self.root / "out")
            self.assertTrue(result["ok"])

    def test_reuses_only_when_source_defconfig_unchanged(self) -> None:
        self.build()
        self.build()
        self.assertEqual(self.defconfig_calls, 1)
        self.write_source(b"CONFIG_TEST=n\n")
        self.build()
        self.assertEqual(self.defconfig_calls, 2)

    def test_missing_or_changed_generated_config_invalidates_cache(self) -> None:
        self.build()
        self.config.unlink()
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.config.write_text("CONFIG_MANUAL=y\n", encoding="utf-8")
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_upstream_commit_and_machine_config_invalidate_cache(self) -> None:
        self.build()
        self.upstream_sha = "b" * 40
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.llvm_bin = self.root / "other-llvm/bin"
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_legacy_stamp_and_dirty_checkout_are_not_reused(self) -> None:
        self.build()
        self.stamp.write_text("old-board-only-hash\n", encoding="utf-8")
        self.build()
        self.assertEqual(self.defconfig_calls, 2)
        self.upstream_dirty = True
        self.build()
        self.assertEqual(self.defconfig_calls, 3)
        self.assertFalse(self.stamp.exists())
        self.build()
        self.assertEqual(self.defconfig_calls, 4)

    def test_failed_defconfig_cannot_leave_a_reusable_stamp(self) -> None:
        self.build()
        self.config.unlink()
        self.fail_defconfig = True
        with self.assertRaises(subprocess.CalledProcessError):
            self.build()
        self.assertFalse(self.stamp.exists())
        self.fail_defconfig = False
        self.build()
        self.assertEqual(self.defconfig_calls, 3)

    def test_success_without_generated_config_is_rejected(self) -> None:
        self.create_config = False
        with self.assertRaisesRegex(RuntimeError, r"\.config"):
            self.build()
        self.assertFalse(self.stamp.exists())

    def test_ensure_workspace_root_policies_preserves_existing_owner_key(self) -> None:
        first = olb.ensure_workspace_root_policies(self.unixnu, [ROOT / "scripts"])
        self.assertIsNotNone(first)
        assert first is not None
        self.assertEqual(
            first["root_content_sha256"],
            "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1",
        )
        second = olb.ensure_workspace_root_policies(self.unixnu, [ROOT / "scripts"])
        self.assertIsNotNone(second)
        assert second is not None
        self.assertEqual(first["trusted_key_sha256"], second["trusted_key_sha256"])


if __name__ == "__main__":
    unittest.main()
