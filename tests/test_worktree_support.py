#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Unit tests for linked Git worktree hydration and isolated build wiring."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
SETUP_WORKTREE_SH = REPO_ROOT / "scripts/setup_worktree.sh"
BUILD_AND_AUDIT_SH = REPO_ROOT / "scripts/build_and_audit.sh"
DEV_CYCLE_SH = REPO_ROOT / "scripts/dev_cycle.sh"
BOOT_AND_PROBE_SH = REPO_ROOT / "scripts/boot_and_probe.sh"
DRIVER_BUILD_PY = REPO_ROOT / "board/opd2515/scripts/build-opd2515-drivers.py"


def _run(cmd: list[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        cmd,
        cwd=str(cwd),
        capture_output=True,
        text=True,
        check=True,
    )


class WorktreeSupportTests(unittest.TestCase):
    def _init_repo_with_shared_dirs(self, root: Path) -> tuple[Path, Path]:
        parent = root / "workspace"
        main_repo = parent / "repo"
        (main_repo / "scripts").mkdir(parents=True)
        shutil.copy2(SETUP_WORKTREE_SH, main_repo / "scripts/setup_worktree.sh")
        os.chmod(main_repo / "scripts/setup_worktree.sh", 0o755)

        # Simulate main checkout holding relative symlinks (e.g. work -> ../work)
        # alongside a real directory (out/) to verify realpath resolution.
        for name in ("work", "inputs", "capture"):
            shared = parent / name
            shared.mkdir(parents=True, exist_ok=True)
            (shared / "marker.txt").write_text(f"{name}-ok\n", encoding="utf-8")
            os.symlink(f"../{name}", main_repo / name)
        (main_repo / "out").mkdir()
        (main_repo / "out/marker.txt").write_text("out-ok\n", encoding="utf-8")
        (main_repo / ".gitignore").write_text("/work\n/inputs\n/capture\n/out\n", encoding="utf-8")

        _run(["git", "init", "-q", "-b", "main"], cwd=main_repo)
        _run(["git", "config", "user.email", "test@example.com"], cwd=main_repo)
        _run(["git", "config", "user.name", "Test"], cwd=main_repo)
        _run(["git", "add", ".gitignore", "scripts/setup_worktree.sh"], cwd=main_repo)
        _run(["git", "commit", "-q", "-m", "init"], cwd=main_repo)
        return parent, main_repo

    def test_main_checkout_is_noop_and_keeps_default_image(self):
        with tempfile.TemporaryDirectory() as td:
            _, main_repo = self._init_repo_with_shared_dirs(Path(td))
            res = _run(["bash", "scripts/setup_worktree.sh"], cwd=main_repo)
            self.assertIn("Main checkout", res.stdout)
            img = _run(
                ["bash", "scripts/setup_worktree.sh", "--default-output-img"],
                cwd=main_repo,
            ).stdout.strip()
            self.assertEqual(img, "out/opd2515-stage6b.img")

    def test_external_worktree_hydrates_links_and_isolates_default_image(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            parent, main_repo = self._init_repo_with_shared_dirs(root)
            # Place linked worktree outside workspace parent (mirrors ~/.t3/worktrees/...)
            wt_dir = root / "external_worktrees" / "t3-issue48"
            wt_dir.parent.mkdir(parents=True)
            _run(
                ["git", "worktree", "add", "-q", "-b", "fix/issue-48_test", str(wt_dir), "main"],
                cwd=main_repo,
            )

            res = _run(["bash", "scripts/setup_worktree.sh"], cwd=wt_dir)
            self.assertIn("linked=4", res.stdout)

            for name in ("work", "inputs", "capture"):
                link = wt_dir / name
                self.assertTrue(link.is_symlink(), f"{name} should be a symlink")
                self.assertEqual(link.resolve(), (parent / name).resolve())
                self.assertEqual((link / "marker.txt").read_text(encoding="utf-8").strip(), f"{name}-ok")

            out_link = wt_dir / "out"
            self.assertTrue(out_link.is_symlink())
            self.assertEqual(out_link.resolve(), (main_repo / "out").resolve())

            img = _run(
                ["bash", "scripts/setup_worktree.sh", "--default-output-img"],
                cwd=wt_dir,
            ).stdout.strip()
            self.assertEqual(img, "out/opd2515-wt-fix-issue-48_test.img")

            # Idempotent re-run keeps existing valid links.
            res2 = _run(["bash", "scripts/setup_worktree.sh"], cwd=wt_dir)
            self.assertIn("linked=0 kept=4", res2.stdout)

            # Broken symlink gets healed cleanly without touching healthy links.
            (wt_dir / "work").unlink()
            os.symlink("/nonexistent/stale/work", wt_dir / "work")
            res3 = _run(["bash", "scripts/setup_worktree.sh"], cwd=wt_dir)
            self.assertIn("linked=1 kept=3", res3.stdout)
            self.assertEqual((wt_dir / "work").resolve(), (parent / "work").resolve())

            # Calling main checkout's script with --root hydrates older PR worktrees too.
            (wt_dir / "inputs").unlink()
            res4 = _run(
                ["bash", str(main_repo / "scripts/setup_worktree.sh"), "--root", str(wt_dir)],
                cwd=root,
            )
            self.assertIn("linked=1 kept=3", res4.stdout)
            self.assertEqual((wt_dir / "inputs").resolve(), (parent / "inputs").resolve())

    def test_build_scripts_wire_unixnu_device_and_cache_key(self):
        build_sh = BUILD_AND_AUDIT_SH.read_text(encoding="utf-8")
        self.assertIn('UNIXNU_DEVICE="$ROOT/board/opd2515"', build_sh)
        self.assertIn("setup_worktree.sh", build_sh)
        self.assertIn("--default-output-img", build_sh)

        dev_sh = DEV_CYCLE_SH.read_text(encoding="utf-8")
        self.assertIn("setup_worktree.sh", dev_sh)
        self.assertIn("--default-output-img", dev_sh)

        boot_sh = BOOT_AND_PROBE_SH.read_text(encoding="utf-8")
        self.assertIn("setup_worktree.sh", boot_sh)

        driver_py = DRIVER_BUILD_PY.read_text(encoding="utf-8")
        self.assertIn("str(KITS.resolve())", driver_py)


if __name__ == "__main__":
    unittest.main()
