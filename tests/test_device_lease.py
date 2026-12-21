#!/usr/bin/env python3
"""Host-side concurrency, FIFO queue, crash-reclamation & re-entrancy tests for scripts/device_lease.py.

Never touches any physical device or the real ~/.cache/opd2515-lease directory (uses an isolated tempdir).
"""
from __future__ import annotations

import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
import device_lease as dl  # noqa: E402


class DeviceLeaseTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="opd-lease-test-")
        self.lease_dir = Path(self._tmp.name)
        self._old_env = {
            k: os.environ.get(k)
            for k in (
                "OPD_LEASE_DIR",
                "OPD_LEASE_TOKEN",
                "OPD_BUILD_LEASE_TOKEN",
                "OPD_LEASE_BYPASS",
                "OPD_BUILD_LOCK_BYPASS",
                "OPD_LEASE_OWNER",
            )
        }
        os.environ["OPD_LEASE_DIR"] = str(self.lease_dir)
        for k in (
            "OPD_LEASE_TOKEN",
            "OPD_BUILD_LEASE_TOKEN",
            "OPD_LEASE_BYPASS",
            "OPD_BUILD_LOCK_BYPASS",
            "OPD_LEASE_OWNER",
        ):
            os.environ.pop(k, None)

    def tearDown(self) -> None:
        for k, v in self._old_env.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        self._tmp.cleanup()

    def _run_cli(self, *args: str, env_extra: dict[str, str] | None = None) -> subprocess.CompletedProcess:
        env = os.environ.copy()
        env["OPD_LEASE_DIR"] = str(self.lease_dir)
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [sys.executable, str(ROOT / "scripts/device_lease.py"), *args],
            env=env,
            capture_output=True,
            text=True,
            timeout=20.0,
        )

    def test_exclusive_mutual_exclusion_and_try_busy(self) -> None:
        tok, inh = dl.acquire_lease("exclusive-ui", owner="thread-A", ttl_sec=30.0, verbose=False)
        self.assertFalse(inh)
        try:
            # Another exclusive-boot --try must immediately fail with EXIT_BUSY (75)
            r = self._run_cli("run", "--mode", "exclusive-boot", "--owner", "thread-B", "--try", "--", "true")
            self.assertEqual(r.returncode, dl.EXIT_BUSY)
            self.assertIn("BUSY", r.stderr)
            self.assertIn("thread-A", r.stderr)

            # shared-ro must also fail while exclusive-ui is held
            r2 = self._run_cli("run", "--mode", "shared-ro", "--owner", "thread-C", "--try", "--", "true")
            self.assertEqual(r2.returncode, dl.EXIT_BUSY)
        finally:
            dl.release_lease(tok)

        # Now IDLE -> acquire succeeds
        r3 = self._run_cli("run", "--mode", "exclusive-boot", "--owner", "thread-B", "--try", "--", "true")
        self.assertEqual(r3.returncode, 0)

    def test_shared_ro_concurrency_and_exclusive_blocks(self) -> None:
        t1, _ = dl.acquire_lease("shared-ro", owner="reader-1", ttl_sec=30.0, verbose=False)
        t2, _ = dl.acquire_lease("shared-ro", owner="reader-2", ttl_sec=30.0, verbose=False)
        try:
            with self.assertRaises(dl.LeaseBusyError):
                dl.acquire_lease("exclusive-ui", owner="writer", try_only=True, verbose=False)
        finally:
            dl.release_lease(t1)
            dl.release_lease(t2)

    def test_reentrant_token_and_strength_check(self) -> None:
        # exclusive-boot satisfies nested exclusive-ui and shared-ro without deadlocking
        with dl.DeviceLease(mode="exclusive-boot", owner="outer-boot", ttl_sec=30.0, verbose=False) as outer:
            self.assertFalse(outer.inherited)
            with dl.DeviceLease(mode="exclusive-ui", owner="inner-serial", try_only=True, verbose=False) as inner:
                self.assertTrue(inner.inherited)
                self.assertEqual(inner.token, outer.token)
            # Outer lease must still be active after inner exits
            st = dl.get_status()
            self.assertEqual(len(st["device"]["leases"]), 1)

        # shared-ro must NOT satisfy exclusive-ui (prevents shared-ro touching serial/reboot)
        with dl.DeviceLease(mode="shared-ro", owner="ro-outer", ttl_sec=30.0, verbose=False):
            with self.assertRaises(dl.LeaseStrengthError):
                with dl.DeviceLease(mode="exclusive-ui", owner="serial-inner", try_only=True, verbose=False):
                    pass

    def test_fifo_ordering_across_processes(self) -> None:
        order_file = self.lease_dir / "order.txt"
        env = os.environ.copy()
        env["OPD_LEASE_DIR"] = str(self.lease_dir)

        def _spawn(name: str, hold_sec: float) -> subprocess.Popen:
            start_s = f"{name}:start\n"
            end_s = f"{name}:end\n"
            py_cmd = (
                f"import time, pathlib; "
                f"pathlib.Path({str(order_file)!r}).open('a').write({start_s!r}); "
                f"time.sleep({hold_sec}); "
                f"pathlib.Path({str(order_file)!r}).open('a').write({end_s!r})"
            )
            return subprocess.Popen(
                [
                    sys.executable,
                    str(ROOT / "scripts/device_lease.py"),
                    "run",
                    "--mode",
                    "exclusive-ui",
                    "--owner",
                    name,
                    "--wait",
                    "15",
                    "--quiet",
                    "--",
                    sys.executable,
                    "-c",
                    py_cmd,
                ],
                env=env,
            )

        p1 = _spawn("A", 0.7)
        time.sleep(0.2)
        p2 = _spawn("B", 0.4)
        time.sleep(0.2)
        p3 = _spawn("C", 0.2)

        for p in (p1, p2, p3):
            self.assertEqual(p.wait(timeout=15.0), 0)

        lines = order_file.read_text(encoding="utf-8").splitlines()
        self.assertEqual(lines, ["A:start", "A:end", "B:start", "B:end", "C:start", "C:end"])

    def test_crash_reclamation_on_sigkill(self) -> None:
        env = os.environ.copy()
        env["OPD_LEASE_DIR"] = str(self.lease_dir)
        p = subprocess.Popen(
            [
                sys.executable,
                str(ROOT / "scripts/device_lease.py"),
                "run",
                "--mode",
                "exclusive-boot",
                "--owner",
                "crasher",
                "--ttl",
                "120",
                "--quiet",
                "--",
                sys.executable,
                "-c",
                "import time; time.sleep(60)",
            ],
            env=env,
        )
        # Wait until lease is visible
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if dl.get_status()["device"]["leases"]:
                break
            time.sleep(0.05)
        self.assertEqual(len(dl.get_status()["device"]["leases"]), 1)

        # Hard-kill holder with SIGKILL (no finally handler runs)
        os.kill(p.pid, signal.SIGKILL)
        p.wait(timeout=5.0)

        # Next acquirer must reclaim dead PID immediately
        tok, _ = dl.acquire_lease("exclusive-ui", owner="survivor", try_only=True, verbose=False)
        dl.release_lease(tok)

    def test_build_lock_independent_from_device_lease(self) -> None:
        build_a = self.lease_dir / "worktreeA" / "UniXNU"
        build_b = self.lease_dir / "worktreeB" / "UniXNU"
        build_a.mkdir(parents=True)
        build_b.mkdir(parents=True)

        # Holding device exclusive-boot does NOT block build lock, and different build roots do not block each other
        with dl.DeviceLease(mode="exclusive-boot", owner="tablet-user", verbose=False):
            with dl.DeviceLease(
                mode="exclusive-build",
                resource="build",
                build_root=build_a,
                owner="builder-A",
                try_only=True,
                verbose=False,
            ):
                # Another process targeting the SAME build root (without inherited token) must get BUSY
                r_conflict = subprocess.run(
                    [
                        sys.executable,
                        str(ROOT / "scripts/device_lease.py"),
                        "run",
                        "--resource",
                        "build",
                        "--build-root",
                        str(build_a),
                        "--owner",
                        "builder-A2",
                        "--try",
                        "--",
                        "true",
                    ],
                    env={k: v for k, v in os.environ.items() if k != "OPD_BUILD_LEASE_TOKEN"},
                    capture_output=True,
                    text=True,
                    timeout=10.0,
                )
                self.assertEqual(r_conflict.returncode, dl.EXIT_BUSY)

                # Different build root succeeds in parallel
                with dl.DeviceLease(
                    mode="exclusive-build",
                    resource="build",
                    build_root=build_b,
                    owner="builder-B",
                    try_only=True,
                    verbose=False,
                ):
                    pass

    def test_heartbeat_renews_short_ttl(self) -> None:
        with dl.DeviceLease(mode="exclusive-ui", owner="hb-holder", ttl_sec=3.0, verbose=False):
            # Sleep longer than initial 3s TTL; heartbeat (every 2s) must keep it alive
            time.sleep(3.5)
            r = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "scripts/device_lease.py"),
                    "run",
                    "--mode",
                    "exclusive-ui",
                    "--owner",
                    "challenger",
                    "--try",
                    "--",
                    "true",
                ],
                env={k: v for k, v in os.environ.items() if k != "OPD_LEASE_TOKEN"},
                capture_output=True,
                text=True,
                timeout=10.0,
            )
            self.assertEqual(r.returncode, dl.EXIT_BUSY)

    def test_tablet_state_set_and_check(self) -> None:
        fake_img = self.lease_dir / "test.img"
        fake_img.write_bytes(b"OPD2515-TEST-IMAGE-DATA")

        r = self._run_cli(
            "state",
            "set",
            "--os",
            "macos",
            "--img",
            str(fake_img),
            "--repo-root",
            str(ROOT),
            "--overlay",
            "OPDTouchControl.app=touch@test",
            "--owner",
            "unit-test",
            "--json",
        )
        self.assertEqual(r.returncode, 0, r.stderr)
        data = json.loads(r.stdout)
        self.assertEqual(data["os"], "macos")
        self.assertEqual(data["userland_overlays"]["OPDTouchControl.app"], "touch@test")

        # Matching check passes
        r_ok = self._run_cli("state", "check", "--expect-os", "macos", "--img", str(fake_img), "--quiet")
        self.assertEqual(r_ok.returncode, 0)

        # Mismatched OS fails
        r_bad = self._run_cli("state", "check", "--expect-os", "android")
        self.assertNotEqual(r_bad.returncode, 0)

    def test_default_lease_dir_resolves_shared_git_common_dir(self) -> None:
        # Main repo should resolve into <repo>/.git/opd2515-lease
        expected = (ROOT / ".git" / "opd2515-lease").resolve()
        self.assertEqual(dl.default_lease_dir(ROOT), expected)

        # Simulated external worktree pointing to main .git via gitdir + commondir
        fake_main = self.lease_dir / "ext_drive" / "repo"
        fake_git = fake_main / ".git"
        fake_wt_meta = fake_git / "worktrees" / "wt1"
        fake_wt_meta.mkdir(parents=True)
        (fake_wt_meta / "commondir").write_text("../..\n", encoding="utf-8")

        fake_wt = self.lease_dir / "internal_ssd" / "wt1"
        fake_wt.mkdir(parents=True)
        (fake_wt / ".git").write_text(f"gitdir: {fake_wt_meta}\n", encoding="utf-8")

        self.assertEqual(dl.default_lease_dir(fake_wt), (fake_git / "opd2515-lease").resolve())

    def test_cross_host_stale_lease_reclaimed_immediately(self) -> None:
        # Simulate external drive moved from home Mac to company Mac with colliding PID & future TTL
        state_path = self.lease_dir / "device.leases.json"
        now = time.time()
        state_path.write_text(
            json.dumps({
                "leases": {
                    "stale-tok": {
                        "token": "stale-tok",
                        "resource": "device",
                        "mode": "exclusive-boot",
                        "owner": "home-mac-thread",
                        "pid": os.getpid(),  # alive PID on new host, but different hostname!
                        "host": "different-mac.local",
                        "acquired_at": now,
                        "renewed_at": now,
                        "expires_at": now + 300.0,
                        "ttl_sec": 300.0,
                    }
                },
                "queue": [],
            }),
            encoding="utf-8",
        )
        tok, inherited = dl.acquire_lease("exclusive-ui", owner="company-mac", try_only=True, verbose=False)
        self.assertFalse(inherited)
        dl.release_lease(tok)


if __name__ == "__main__":
    unittest.main()
