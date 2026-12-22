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
                "OPD_LEASE_SESSION",
                "OPD_LEASE_STICKY_SEC",
                "OPD_LEASE_MAX_STREAK_SEC",
                "T3_THREAD_ID",
                "XDG_CACHE_HOME",
            )
        }
        os.environ["OPD_LEASE_DIR"] = str(self.lease_dir)
        for k in (
            "OPD_LEASE_TOKEN",
            "OPD_BUILD_LEASE_TOKEN",
            "OPD_LEASE_BYPASS",
            "OPD_BUILD_LOCK_BYPASS",
            "OPD_LEASE_OWNER",
            "OPD_LEASE_SESSION",
            "OPD_LEASE_STICKY_SEC",
            "OPD_LEASE_MAX_STREAK_SEC",
            "T3_THREAD_ID",
            "XDG_CACHE_HOME",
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

    def test_default_lease_dir_is_host_local_and_shared_across_repos_and_worktrees(self) -> None:
        # All repos, nested parent/public repos, and linked worktrees on the same host
        # must share one host-local physical-device lease directory.
        fake_outer = self.lease_dir / "ext_drive" / "outer"
        fake_inner = fake_outer / "OPPO-Pad-Mini-macOS-Release"
        fake_wt = self.lease_dir / "internal_ssd" / "wt1"
        for p in (fake_outer, fake_inner, fake_wt):
            p.mkdir(parents=True)

        d_root = dl.default_lease_dir(ROOT)
        self.assertEqual(dl.default_lease_dir(fake_outer), d_root)
        self.assertEqual(dl.default_lease_dir(fake_inner), d_root)
        self.assertEqual(dl.default_lease_dir(fake_wt), d_root)
        if sys.platform == "darwin":
            self.assertEqual(d_root, Path.home() / "Library" / "Caches" / "opd2515-lease")
        else:
            self.assertEqual(d_root, Path.home() / ".cache" / "opd2515-lease")

        # XDG_CACHE_HOME override takes precedence
        xdg_dir = self.lease_dir / "xdg-cache"
        os.environ["XDG_CACHE_HOME"] = str(xdg_dir)
        self.assertEqual(dl.default_lease_dir(ROOT), xdg_dir / "opd2515-lease")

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
                "affinity": {
                    "session": "wt:/other/mac/wt",
                    "owner": "home-mac-thread",
                    "branch": "main",
                    "mode": "exclusive-boot",
                    "host": "different-mac.local",
                    "set_at": now,
                    "started_at": now,
                    "expires_at": now + 300.0,
                    "sticky_sec": 300.0,
                    "explicit_hold": True,
                },
                "queue": [],
            }),
            encoding="utf-8",
        )
        tok, inherited = dl.acquire_lease(
            "exclusive-ui", owner="company-mac", session="wt-company", try_only=True, verbose=False
        )
        self.assertFalse(inherited)
        dl.release_lease(tok, sticky_sec=0.0)

    def test_soft_sticky_affinity_blocks_cross_session_hijack_and_allows_same_session(self) -> None:
        # Session A finishes an exclusive-ui command with 10s sticky window
        r_a1 = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "thread-A", "--session", "wt-A",
            "--sticky", "10", "--quiet", "--", "true",
        )
        self.assertEqual(r_a1.returncode, 0, r_a1.stderr)

        # Immediately after A exits (LLM thinking gap):
        # 1) Session B exclusive-boot (reboot hijack!) is BLOCKED
        r_b_boot = self._run_cli(
            "run", "--mode", "exclusive-boot", "--owner", "thread-B", "--session", "wt-B",
            "--try", "--", "true",
        )
        self.assertEqual(r_b_boot.returncode, dl.EXIT_BUSY)
        self.assertIn("affinity:thread-A", r_b_boot.stderr)
        self.assertIn("sticky", r_b_boot.stderr)

        # 2) Session B exclusive-ui is also BLOCKED
        r_b_ui = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "thread-B", "--session", "wt-B",
            "--try", "--", "true",
        )
        self.assertEqual(r_b_ui.returncode, dl.EXIT_BUSY)

        # 3) Session B non-destructive shared-ro IS allowed during soft-sticky
        r_b_ro = self._run_cli(
            "run", "--mode", "shared-ro", "--owner", "thread-B", "--session", "wt-B",
            "--try", "--quiet", "--", "true",
        )
        self.assertEqual(r_b_ro.returncode, 0, r_b_ro.stderr)

        # 4) Session A next command passes immediately (0 wait)
        r_a2 = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "thread-A", "--session", "wt-A",
            "--sticky", "10", "--try", "--quiet", "--", "true",
        )
        self.assertEqual(r_a2.returncode, 0, r_a2.stderr)

        # 5) Wrong session yield cannot clear A's affinity
        r_y_wrong = self._run_cli("yield", "--session", "wt-B", "--json")
        self.assertEqual(r_y_wrong.returncode, 0)
        self.assertFalse(json.loads(r_y_wrong.stdout)["cleared"])

        # 6) Session A yields -> Session B succeeds immediately
        r_y_a = self._run_cli("yield", "--session", "wt-A", "--json")
        self.assertEqual(r_y_a.returncode, 0)
        self.assertTrue(json.loads(r_y_a.stdout)["cleared"])

        r_b_after = self._run_cli(
            "run", "--mode", "exclusive-boot", "--owner", "thread-B", "--session", "wt-B",
            "--no-sticky", "--try", "--quiet", "--", "true",
        )
        self.assertEqual(r_b_after.returncode, 0, r_b_after.stderr)

    def test_affinity_owner_does_not_deadlock_behind_queued_foreign_waiter(self) -> None:
        # Session A finishes cmd 1 with 1.5s sticky window
        r_a1 = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "thread-A", "--session", "wt-A",
            "--sticky", "1.5", "--quiet", "--", "true",
        )
        self.assertEqual(r_a1.returncode, 0)

        # Session B starts waiting in FIFO queue for exclusive-boot
        env_b = os.environ.copy()
        env_b["OPD_LEASE_DIR"] = str(self.lease_dir)
        p_b = subprocess.Popen(
            [
                sys.executable,
                str(ROOT / "scripts/device_lease.py"),
                "run", "--mode", "exclusive-boot", "--owner", "thread-B", "--session", "wt-B",
                "--no-sticky", "--wait", "10", "--quiet", "--", "true",
            ],
            env=env_b,
        )
        # Wait until B is visibly queued
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if dl.get_status()["device"]["queue"]:
                break
            time.sleep(0.05)
        self.assertEqual(len(dl.get_status()["device"]["queue"]), 1)

        # While B is queued, Session A runs cmd 2 and releases with --no-sticky:
        # Must NOT deadlock behind B!
        r_a2 = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "thread-A", "--session", "wt-A",
            "--no-sticky", "--wait", "3", "--quiet", "--", "true",
        )
        self.assertEqual(r_a2.returncode, 0, r_a2.stderr)

        # Now B must wake up and finish cleanly
        self.assertEqual(p_b.wait(timeout=10.0), 0)

    def test_explicit_hold_blocks_even_shared_ro_and_survives_inner_run(self) -> None:
        r_hold = self._run_cli(
            "hold", "--ttl", "30", "--owner", "exp-A", "--session", "wt-A", "--json", "--quiet"
        )
        self.assertEqual(r_hold.returncode, 0, r_hold.stderr)
        aff = json.loads(r_hold.stdout)
        self.assertTrue(aff["explicit_hold"])
        self.assertEqual(aff["session"], "wt-A")

        # Another session is blocked even for shared-ro and hold
        for mode in ("shared-ro", "exclusive-ui", "exclusive-boot"):
            r_b = self._run_cli(
                "run", "--mode", mode, "--owner", "thread-B", "--session", "wt-B", "--try", "--", "true"
            )
            self.assertEqual(r_b.returncode, dl.EXIT_BUSY, f"mode={mode} should be blocked by explicit hold")
        r_b_hold = self._run_cli("hold", "--ttl", "30", "--session", "wt-B", "--try")
        self.assertEqual(r_b_hold.returncode, dl.EXIT_BUSY)

        # Same session runs an inner command with --no-sticky -> succeeds AND keeps explicit_hold intact
        r_a_inner = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "exp-A-step", "--session", "wt-A",
            "--no-sticky", "--try", "--quiet", "--", "true",
        )
        self.assertEqual(r_a_inner.returncode, 0, r_a_inner.stderr)
        st = dl.get_status()
        self.assertIsNotNone(st["device"]["affinity"])
        self.assertTrue(st["device"]["affinity"]["explicit_hold"])

        # Explicit yield clears it -> Session B shared-ro now succeeds
        self.assertEqual(self._run_cli("yield", "--session", "wt-A", "--quiet").returncode, 0)
        r_b_ok = self._run_cli(
            "run", "--mode", "shared-ro", "--owner", "thread-B", "--session", "wt-B",
            "--try", "--quiet", "--", "true",
        )
        self.assertEqual(r_b_ok.returncode, 0, r_b_ok.stderr)

    def test_sticky_streak_cap_prevents_starvation_when_contested(self) -> None:
        env_cap = {"OPD_LEASE_MAX_STREAK_SEC": "0.5", "OPD_LEASE_STICKY_SEC": "2.0"}
        # Session A runs cmd 1 -> sets sticky affinity
        r1 = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "A1", "--session", "wt-A",
            "--quiet", "--", "true",
            env_extra=env_cap,
        )
        self.assertEqual(r1.returncode, 0)

        # Session B queues behind A's sticky affinity
        env_b = os.environ.copy()
        env_b["OPD_LEASE_DIR"] = str(self.lease_dir)
        env_b.update(env_cap)
        p_b = subprocess.Popen(
            [
                sys.executable,
                str(ROOT / "scripts/device_lease.py"),
                "run", "--mode", "exclusive-boot", "--owner", "B1", "--session", "wt-B",
                "--no-sticky", "--wait", "5", "--quiet", "--", "true",
            ],
            env=env_b,
        )
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            if dl.get_status()["device"]["queue"]:
                break
            time.sleep(0.05)

        # After > 0.5s, Session A runs cmd 2 -> streak cap triggers on release, so B must NOT starve!
        time.sleep(0.6)
        r2 = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "A2", "--session", "wt-A",
            "--wait", "3", "--quiet", "--", "true",
            env_extra=env_cap,
        )
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertEqual(p_b.wait(timeout=3.0), 0)

    def test_crash_reclamation_clears_same_session_soft_affinity(self) -> None:
        # Session A establishes soft affinity, then starts a second command that crashes via SIGKILL
        self.assertEqual(
            self._run_cli(
                "run", "--mode", "exclusive-ui", "--owner", "A-prev", "--session", "wt-A",
                "--sticky", "30", "--quiet", "--", "true",
            ).returncode,
            0,
        )
        env_a = os.environ.copy()
        env_a["OPD_LEASE_DIR"] = str(self.lease_dir)
        p = subprocess.Popen(
            [
                sys.executable,
                str(ROOT / "scripts/device_lease.py"),
                "run", "--mode", "exclusive-ui", "--owner", "A-crash", "--session", "wt-A",
                "--sticky", "30", "--quiet", "--", sys.executable, "-c", "import time; time.sleep(60)",
            ],
            env=env_a,
        )
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if dl.get_status()["device"]["leases"]:
                break
            time.sleep(0.05)
        os.kill(p.pid, signal.SIGKILL)
        p.wait(timeout=5.0)

        # Another session must reclaim immediately without waiting 30s on crashed session's soft affinity
        r_b = self._run_cli(
            "run", "--mode", "exclusive-boot", "--owner", "B-reclaim", "--session", "wt-B",
            "--no-sticky", "--try", "--quiet", "--", "true",
        )
        self.assertEqual(r_b.returncode, 0, r_b.stderr)

    def test_status_reports_affinity_and_no_sticky_handoff(self) -> None:
        r_ns = self._run_cli(
            "run", "--mode", "exclusive-boot", "--owner", "A-oneshot", "--session", "wt-A",
            "--no-sticky", "--quiet", "--", "true",
        )
        self.assertEqual(r_ns.returncode, 0)
        st = json.loads(self._run_cli("status", "--json").stdout)
        self.assertIsNone(st["device"]["affinity"])

        r_st = self._run_cli(
            "run", "--mode", "exclusive-ui", "--owner", "A-sticky", "--session", "wt-A",
            "--sticky", "15", "--quiet", "--", "true",
        )
        self.assertEqual(r_st.returncode, 0)
        st2 = json.loads(self._run_cli("status", "--json").stdout)
        self.assertIsNotNone(st2["device"]["affinity"])
        self.assertEqual(st2["device"]["affinity"]["session"], "wt-A")
        self.assertFalse(st2["device"]["affinity"]["explicit_hold"])
        self.assertGreater(st2["device"]["affinity"]["left_sec"], 0.0)


if __name__ == "__main__":
    unittest.main()
