#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-side unit tests for scripts/pad_ui.py (no physical tablet required)."""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import fb_snap_decode  # noqa: E402
import pad_ui  # noqa: E402


class TestCoordinateAndRotationMath(unittest.TestCase):
    """Verify 0/90/180/270 mappings match Opd2515TouchGesture.h & sips -r."""

    def test_normalize_and_sips_rotation(self) -> None:
        self.assertEqual(pad_ui.normalize_rotation(0), 0)
        self.assertEqual(pad_ui.normalize_rotation(90), 90)
        self.assertEqual(pad_ui.normalize_rotation(180), 180)
        self.assertEqual(pad_ui.normalize_rotation(270), 270)
        self.assertEqual(pad_ui.normalize_rotation(360), 0)
        self.assertEqual(pad_ui.normalize_rotation(-90), 270)
        self.assertEqual(pad_ui.normalize_rotation(450), 90)

        for deg in (0, 90, 180, 270):
            self.assertEqual(pad_ui.sips_rotate_deg(deg), deg)

        for bad in (45, 135, -1, 91, True):
            with self.assertRaises(ValueError):
                pad_ui.normalize_rotation(bad)  # type: ignore[arg-type]

    def test_logical_sizes(self) -> None:
        self.assertEqual(pad_ui.logical_size(0), (1680, 2520))
        self.assertEqual(pad_ui.logical_size(90), (2520, 1680))
        self.assertEqual(pad_ui.logical_size(180), (1680, 2520))
        self.assertEqual(pad_ui.logical_size(270), (2520, 1680))

        self.assertEqual(pad_ui.logical_max(0), (1679, 2519))
        self.assertEqual(pad_ui.logical_max(90), (2519, 1679))

    def test_pixel_roundtrip_all_rotations(self) -> None:
        samples = [
            (0, 0),
            (1679, 0),
            (0, 2519),
            (1679, 2519),
            (840, 1260),
            (123, 2100),
            (1580, 34),
        ]
        for deg in (0, 90, 180, 270):
            for px, py in samples:
                lx, ly = pad_ui.sensor_to_logical(px, py, deg)
                rpx, rpy = pad_ui.logical_to_sensor(lx, ly, deg)
                self.assertEqual((rpx, rpy), (px, py), f"rot={deg} ({px},{py}) -> ({lx},{ly}) -> ({rpx},{rpy})")

    def test_exact_kernel_logical_to_phys_values(self) -> None:
        # Matches Opd2515TouchGesture.h::logicalToPhysPx
        # 0 deg: (lx, ly) -> (lx, ly)
        self.assertEqual(pad_ui.logical_to_sensor(100, 200, 0), (100, 200))
        # 90 deg: (lx, ly) -> (ly, 2519 - lx)
        self.assertEqual(pad_ui.logical_to_sensor(0, 0, 90), (0, 2519))
        self.assertEqual(pad_ui.logical_to_sensor(2519, 0, 90), (0, 0))
        self.assertEqual(pad_ui.logical_to_sensor(2420, 34, 90), (34, 99))
        # 180 deg: (lx, ly) -> (1679 - lx, 2519 - ly)
        self.assertEqual(pad_ui.logical_to_sensor(0, 0, 180), (1679, 2519))
        self.assertEqual(pad_ui.logical_to_sensor(100, 200, 180), (1579, 2319))
        # 270 deg: (lx, ly) -> (1679 - ly, lx)
        self.assertEqual(pad_ui.logical_to_sensor(0, 0, 270), (1679, 0))
        self.assertEqual(pad_ui.logical_to_sensor(0, 1679, 270), (0, 0))
        self.assertEqual(pad_ui.logical_to_sensor(2420, 34, 270), (1645, 2420))

    def test_normalized_corners_and_roundtrip(self) -> None:
        for deg in (0, 90, 180, 270):
            # Corners
            for nx, ny in ((0.0, 0.0), (1.0, 0.0), (0.0, 1.0), (1.0, 1.0), (0.25, 0.75), (0.5, 0.5)):
                sx, sy = pad_ui.logical_to_sensor(nx, ny, deg, norm=True)
                rnx, rny = pad_ui.sensor_to_logical(sx, sy, deg, norm=True)
                self.assertAlmostEqual(rnx, nx, delta=0.002, msg=f"rot={deg} nx={nx}")
                self.assertAlmostEqual(rny, ny, delta=0.002, msg=f"rot={deg} ny={ny}")

    def test_clamping(self) -> None:
        self.assertEqual(pad_ui.logical_to_sensor(-50, -50, 0), (0, 0))
        self.assertEqual(pad_ui.logical_to_sensor(9999, 9999, 0), (1679, 2519))
        self.assertEqual(pad_ui.logical_to_sensor(-0.5, 1.5, 0, norm=True), (0, 2519))
        self.assertEqual(pad_ui.logical_to_sensor(9999, 9999, 90), (1679, 0))

    @unittest.skipUnless(sys.platform == "darwin" and shutil.which("sips"), "macOS sips required")
    def test_sips_rotation_dimensions(self) -> None:
        # Confirm `sips -r <deg>` swaps dimensions on 90/270 and keeps on 0/180.
        w, h = 4, 6
        rgb = bytes([0, 0, 0] * (w * h))
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "raw.png"
            fb_snap_decode.write_rgb888_png(src, w, h, rgb)
            for deg, (exp_w, exp_h) in ((90, (6, 4)), (180, (4, 6)), (270, (6, 4))):
                dst = Path(td) / f"rot{deg}.png"
                subprocess.run(
                    ["/usr/bin/sips", "-r", str(pad_ui.sips_rotate_deg(deg)), str(src), "--out", str(dst)],
                    check=True,
                    capture_output=True,
                )
                info = subprocess.check_output(
                    ["/usr/bin/sips", "-g", "pixelWidth", "-g", "pixelHeight", str(dst)],
                    text=True,
                )
                self.assertIn(f"pixelWidth: {exp_w}", info)
                self.assertIn(f"pixelHeight: {exp_h}", info)


class TestHelpersAndParsing(unittest.TestCase):
    def test_parse_fb_hash(self) -> None:
        sample = (
            "some noise\n"
            "[fb-hash] roi=0,0,1680,2520 hash=0xDEADBEEF12345678 luma=142 samples=1024 step=4 flip=99 ms=1\n"
        )
        parsed = pad_ui.parse_fb_hash(sample)
        self.assertIsNotNone(parsed)
        assert parsed is not None
        self.assertEqual(parsed["hash"], "0xdeadbeef12345678")
        self.assertEqual(parsed["roi"], [0, 0, 1680, 2520])
        self.assertEqual(parsed["luma"], 142)
        self.assertEqual(parsed["flip"], 99)
        self.assertIsNone(pad_ui.parse_fb_hash("no hash here"))

    def test_clean_serial_output(self) -> None:
        raw = "\r\ntouch mode\r\n[touch] usage: touch mode <...> (current=touch)\r\n\r\n"
        self.assertEqual(
            pad_ui._clean_serial_output(raw, "touch mode"),
            "[touch] usage: touch mode <...> (current=touch)",
        )

    def test_normalize_ssh_spec(self) -> None:
        self.assertEqual(pad_ui._normalize_ssh_spec("fe80::1%en5"), ("macos@fe80::1%en5", True))
        self.assertEqual(pad_ui._normalize_ssh_spec("macos@[fe80::1%en5]"), ("macos@fe80::1%en5", True))
        self.assertEqual(pad_ui._normalize_ssh_spec("192.0.2.10"), ("macos@192.0.2.10", False))
        self.assertEqual(pad_ui._normalize_ssh_spec("root@192.0.2.10"), ("root@192.0.2.10", False))

    def test_validate_ascii_printable(self) -> None:
        pad_ui._validate_ascii_printable("hello-world 123!@#", cmd_name="type")
        with self.assertRaises(pad_ui.PadUIUsageError):
            pad_ui._validate_ascii_printable("中文", cmd_name="type")
        with self.assertRaises(pad_ui.PadUIUsageError):
            pad_ui._validate_ascii_printable("line1\nline2", cmd_name="type")

    def test_parse_roi(self) -> None:
        self.assertIsNone(pad_ui.parse_roi(None))
        self.assertEqual(pad_ui.parse_roi("10,20,300,400"), (10, 20, 300, 400))
        with self.assertRaises(pad_ui.PadUIUsageError):
            pad_ui.parse_roi("10,20,300")

    def test_resolve_consumer_usage(self) -> None:
        self.assertEqual(pad_ui.resolve_consumer_usage("vol+"), 0xE9)
        self.assertEqual(pad_ui.resolve_consumer_usage("BR-"), 0x70)
        self.assertEqual(pad_ui.resolve_consumer_usage("mute"), 0xE2)
        self.assertEqual(pad_ui.resolve_consumer_usage("0xcd"), 0xCD)
        self.assertEqual(pad_ui.resolve_consumer_usage("6f"), 0x6F)
        with self.assertRaises(pad_ui.PadUIUsageError):
            pad_ui.resolve_consumer_usage("nope")
        with self.assertRaises(pad_ui.PadUIUsageError):
            pad_ui.resolve_consumer_usage("400")

    def test_swipe_endpoints(self) -> None:
        self.assertEqual(pad_ui.swipe_endpoints("up", 0.5, 0.5, 0.4), (0.5, 0.7, 0.5, 0.3))
        self.assertEqual(pad_ui.swipe_endpoints("down", 0.5, 0.5, 0.4), (0.5, 0.3, 0.5, 0.7))
        self.assertEqual(pad_ui.swipe_endpoints("left", 0.5, 0.5, 0.4), (0.7, 0.5, 0.3, 0.5))
        self.assertEqual(pad_ui.swipe_endpoints("right", 0.1, 0.5, 0.4), (0.0, 0.5, 0.30000000000000004, 0.5))
        with self.assertRaises(pad_ui.PadUIUsageError):
            pad_ui.swipe_endpoints("diag")
        with self.assertRaises(pad_ui.PadUIUsageError):
            pad_ui.swipe_endpoints("up", distance=0.0)

    def test_parse_touch_perf_and_kbd_status(self) -> None:
        perf = (
            "[touch] perf: dt_p50=8330 dt_p95=8450 dt_p99=8900 hz=120.0 target_us=8333 "
            "spi_khz=16000(dfs=1) spi_us=420 hdrPoll=0 kbdWakeP50=110 kbdWakeP95=240 "
            "kbdWakeCnt=12 palm=3(en=1) spiErr=0 mode=touch"
        )
        p = pad_ui.parse_touch_perf(perf)
        self.assertEqual(p["dt_p50_us"], 8330)
        self.assertEqual(p["hz"], 120.0)
        self.assertEqual(p["kbd_wake_p95_us"], 240)
        self.assertEqual(p["palm_rejects"], 3)
        self.assertEqual(p["mode"], "touch")

        ks = "[kbd] dev=1(sent=42 err=0 rc=0x0) queued=0 drop=0"
        ki = "[kbd] inject: setCnt=10 dropCnt=0 errCnt=0 activeMods=0x08 activeKeys=00,00,00,00,00,00 wdogReleases=1 rect=[10,20,300,400] directHits=5/9"
        k = pad_ui.parse_kbd_status(ks, ki)
        self.assertEqual(k["sent"], 42)
        self.assertEqual(k["inject"]["active_mods"], "0x08")
        self.assertEqual(k["inject"]["direct_rect"], [10, 20, 300, 400])
        self.assertEqual(k["inject"]["direct_hits"], [5, 9])


class TestCliArgumentParsing(unittest.TestCase):
    def setUp(self) -> None:
        self.parser = pad_ui.build_parser()

    def test_global_flags_before_and_after(self) -> None:
        a1 = self.parser.parse_args(["--json", "--no-lease", "--lease-wait", "12", "status"])
        self.assertTrue(a1.json)
        self.assertTrue(a1.no_lease)
        self.assertEqual(a1.lease_wait, 12.0)

        a2 = self.parser.parse_args(["status", "--json", "--no-lease", "--lease-wait", "7"])
        self.assertTrue(a2.json)
        self.assertTrue(a2.no_lease)
        self.assertEqual(a2.lease_wait, 7.0)

    def test_subcommands_parse(self) -> None:
        a = self.parser.parse_args(["shot", "out/a.png", "--raw", "--scale", "4"])
        self.assertEqual((a.command, a.out, a.raw, a.scale), ("shot", "out/a.png", True, 4))

        a = self.parser.parse_args(["tap", "0.5", "0.25", "--norm"])
        self.assertEqual((a.command, a.x, a.y, a.norm), ("tap", 0.5, 0.25, True))

        a = self.parser.parse_args(["drag", "10", "20", "300", "400", "--ms", "500"])
        self.assertEqual((a.command, a.x1, a.y2, a.ms), ("drag", 10.0, 400.0, 500))

        # Negative dy must parse as integer delta, not as an option flag.
        a = self.parser.parse_args(["scroll", "0.5", "0.5", "-5", "--steps", "12", "--ms", "200", "--norm"])
        self.assertEqual((a.command, a.dy, a.steps, a.ms, a.norm), ("scroll", -5, 12, 200, True))

        a = self.parser.parse_args(["clip", "get", "--json"])
        self.assertEqual((a.command, a.clip_action, a.json), ("clip", "get", True))

        a = self.parser.parse_args(["clip", "set", "hello"])
        self.assertEqual((a.command, a.clip_action, a.text), ("clip", "set", "hello"))

        a = self.parser.parse_args(["paste", "-"])
        self.assertEqual((a.command, a.text), ("paste", "-"))

        a = self.parser.parse_args(["copy-all", "--wait", "0.5"])
        self.assertEqual((a.command, a.wait), ("copy-all", 0.5))

        a = self.parser.parse_args(["wait-app", "Chrome", "--timeout", "6"])
        self.assertEqual((a.command, a.name, a.timeout), ("wait-app", "Chrome", 6.0))

        a = self.parser.parse_args(["wait-frame-change", "--timeout", "4", "--roi", "0,0,100,100"])
        self.assertEqual((a.command, a.timeout, a.roi), ("wait-frame-change", 4.0, "0,0,100,100"))

        a = self.parser.parse_args(["evidence", "out/ev1", "--name", "fail", "--scale", "4"])
        self.assertEqual((a.command, a.out_dir, a.name, a.scale), ("evidence", "out/ev1", "fail", 4))

        a = self.parser.parse_args(["--json", "ssh", "ls", "-la", "/tmp"])
        self.assertTrue(a.json)
        self.assertEqual(a.cmd, ["ls", "-la", "/tmp"])

        a = self.parser.parse_args(["drag2", "0.2", "0.8", "0.8", "0.2", "--ms", "400", "--norm"])
        self.assertEqual((a.command, a.x1, a.y2, a.ms, a.norm), ("drag2", 0.2, 0.2, 400, True))

        a = self.parser.parse_args(["pinch", "0.5", "0.5", "0.1", "0.3", "--ms", "350", "--norm"])
        self.assertEqual((a.command, a.cx, a.r1, a.r2, a.ms), ("pinch", 0.5, 0.1, 0.3, 350))

        a = self.parser.parse_args(["swipe", "up", "--fingers", "2", "--distance", "0.5", "--ms", "200"])
        self.assertEqual((a.command, a.direction, a.fingers, a.distance, a.ms), ("swipe", "up", 2, 0.5, 200))

        a = self.parser.parse_args(["hold", "0.5", "0.5", "--ms", "600", "--norm"])
        self.assertEqual((a.command, a.ms), ("hold", 600))

        a = self.parser.parse_args(["sim", "3f_up"])
        self.assertEqual((a.command, a.gesture, a.allow_mode_change), ("sim", "3f_up", False))

        a = self.parser.parse_args(["cons", "vol+"])
        self.assertEqual((a.command, a.key), ("cons", "vol+"))

        a = self.parser.parse_args(["raw-key", "08", "2c"])
        self.assertEqual((a.command, a.mods, a.usage), ("raw-key", "08", "2c"))

        a = self.parser.parse_args(["run", "script.json", "--continue-on-error"])
        self.assertEqual((a.command, a.file, a.continue_on_error), ("run", "script.json", True))

        a = self.parser.parse_args(["frame", "gest", "0.2,0.5", "2:0.8,0.5", "--norm"])
        self.assertEqual((a.command, a.route, a.contacts, a.norm), ("frame", "gest", ["0.2,0.5", "2:0.8,0.5"], True))

        a = self.parser.parse_args(["release", "--route", "gest"])
        self.assertEqual((a.command, a.route), ("release", "gest"))

        a = self.parser.parse_args(["multi-drag", "hid", "0.2,0.8:0.2,0.2", "0.8,0.8:0.8,0.2", "--ms", "300", "--keep-down", "--norm"])
        self.assertEqual((a.command, a.route, len(a.fingers), a.ms, a.keep_down, a.norm), ("multi-drag", "hid", 2, 300, True, True))

        a = self.parser.parse_args(["rotate", "0.5", "0.5", "0.2", "-45", "45", "--ms", "400", "--segments", "8", "--route", "gest", "--norm"])
        self.assertEqual((a.command, a.start_deg, a.end_deg, a.segments, a.route), ("rotate", -45.0, 45.0, 8, "gest"))

        a = self.parser.parse_args(["swipe", "left", "--fingers", "4", "--spacing", "0.08", "--route", "gest"])
        self.assertEqual((a.command, a.fingers, a.spacing, a.route), ("swipe", 4, 0.08, "gest"))

    def test_default_lease_modes(self) -> None:
        self.assertEqual(pad_ui._default_lease_mode(self.parser.parse_args(["frontmost"])), "shared-ro")
        self.assertEqual(pad_ui._default_lease_mode(self.parser.parse_args(["wait-app", "Finder"])), "shared-ro")
        self.assertEqual(pad_ui._default_lease_mode(self.parser.parse_args(["clip", "get"])), "shared-ro")
        self.assertEqual(pad_ui._default_lease_mode(self.parser.parse_args(["clip", "set", "x"])), "exclusive-ui")
        self.assertEqual(pad_ui._default_lease_mode(self.parser.parse_args(["shot", "a.png"])), "exclusive-ui")
        self.assertEqual(pad_ui._default_lease_mode(self.parser.parse_args(["tap", "1", "2"])), "exclusive-ui")
        self.assertEqual(
            pad_ui._default_lease_mode(self.parser.parse_args(["frontmost", "--lease-mode", "exclusive-ui"])),
            "exclusive-ui",
        )


class TestMockedPrimitives(unittest.TestCase):
    def test_wait_app_and_timeout(self) -> None:
        pad = pad_ui.PadUI(use_lease=False)
        seq = [{"app": "Finder"}, {"app": "Google Chrome", "pid": 42}]
        with mock.patch.object(pad, "frontmost", side_effect=seq):
            res = pad.wait_app("Chrome", timeout=5.0, interval=0.01)
        self.assertTrue(res["matched"])
        self.assertEqual(res["attempts"], 2)

        with mock.patch.object(pad, "frontmost", return_value={"app": "Finder"}):
            with self.assertRaises(pad_ui.PadUITimeoutError) as ctx:
                pad.wait_app("NeverHere", timeout=0.05, interval=0.01)
        self.assertEqual(ctx.exception.exit_code, pad_ui.EXIT_TIMEOUT)

    def test_wait_frame_change(self) -> None:
        pad = pad_ui.PadUI(use_lease=False)
        seq = [
            {"hash": "0x1", "luma": 10, "flip": 1},
            {"hash": "0x1", "luma": 10, "flip": 1},
            {"hash": "0x2", "luma": 12, "flip": 2},
        ]
        with mock.patch.object(pad, "fb_hash", side_effect=seq):
            res = pad.wait_frame_change(timeout=2.0, interval=0.01)
        self.assertTrue(res["changed"])
        self.assertEqual(res["before_hash"], "0x1")
        self.assertEqual(res["after_hash"], "0x2")
        self.assertEqual(res["polls"], 2)

    def test_capture_evidence_best_effort(self) -> None:
        pad = pad_ui.PadUI(use_lease=False)
        with tempfile.TemporaryDirectory() as td:
            with (
                mock.patch.object(pad, "shot", return_value={"path": str(Path(td) / "screen.png"), "width": 1260, "height": 840}),
                mock.patch.object(pad, "frontmost", side_effect=pad_ui.PadUIConnectError("ssh down")),
                mock.patch.object(pad, "agent_snap", return_value={"pids": {"WindowServer": 123}, "ips_count": 0}),
                mock.patch.object(pad, "get_touch_mode", return_value="touch"),
            ):
                meta = pad.capture_evidence(td, name="smoke", error="boom")
            self.assertEqual(meta["touch_mode"], "touch")
            self.assertIn("frontmost", meta["errors"])
            self.assertTrue((Path(td) / "meta.json").is_file())
            self.assertTrue((Path(td) / "agent_snap.json").is_file())
            loaded = json.loads((Path(td) / "meta.json").read_text(encoding="utf-8"))
            self.assertEqual(loaded["error"], "boom")

    def test_sim_4f_toggle_guard(self) -> None:
        pad = pad_ui.PadUI(use_lease=False)
        with self.assertRaises(pad_ui.PadUIUsageError):
            pad.sim("4f_toggle")
        with mock.patch.object(pad, "serial_exec", return_value="[hid] simgest (5,0) done") as m:
            res = pad.sim("4f_toggle", allow_mode_change=True)
        self.assertTrue(res["ok"])
        m.assert_called_once()

    def test_pinch_clamping_and_rotation(self) -> None:
        pad = pad_ui.PadUI(use_lease=False)
        with mock.patch.object(pad, "serial_exec", return_value="[hid] pinch (840,1260) done") as m:
            # At rot=0, cx=0.1 -> sx=168, so max_r = 168. r2=0.4 (672) must clamp to 168.
            res = pad.pinch(0.1, 0.5, 0.05, 0.4, ms=300, norm=True, rot=0)
        self.assertEqual(res["sensor_center"], [168, 1260])
        self.assertEqual(res["sensor_radii"], [84, 168])
        m.assert_called_once_with("touch pinch 168 1260 84 168 300", expect_re=r"\[hid\] pinch .* done", timeout=6.0)

    def test_run_actions_and_repeat(self) -> None:
        pad = pad_ui.PadUI(use_lease=False)
        calls: list[str] = []

        def fake_serial(cmd: str, **kwargs):
            calls.append(cmd)
            op = cmd.split()[1] if cmd.startswith("touch ") else "kbd"
            return f"[hid] {op} (0,0) done"

        actions = [
            {"op": "repeat", "count": 2, "actions": [
                {"op": "swipe", "direction": "up", "fingers": 2, "distance": 0.4, "ms": 100, "rot": 0},
            ]},
            {"op": "sleep", "ms": 1},
            {"op": "tap", "x": 0.5, "y": 0.5, "norm": True, "rot": 0},
        ]
        with mock.patch.object(pad, "serial_exec", side_effect=fake_serial):
            res = pad.run_actions(actions)
        self.assertTrue(res["ok"])
        self.assertEqual(res["steps_run"], 3)
        self.assertEqual(len(calls), 3)
        self.assertTrue(calls[0].startswith("touch drag2 "))
        self.assertTrue(calls[1].startswith("touch drag2 "))
        self.assertEqual(calls[2], "touch tap 840 1260")

    def test_frame_and_multi_drag_line_length_under_usbcon_127(self) -> None:
        pad = pad_ui.PadUI(use_lease=False)
        cmds: list[str] = []

        def fake_serial(cmd: str, **kwargs):
            cmds.append(cmd)
            self.assertLessEqual(len(cmd.encode("ascii")), 127, f"command exceeds usbcon cmdline[128]: {cmd!r}")
            if cmd.startswith("touch m0 "):
                return f"[touch] m0 n={cmd.split()[2]}"
            if cmd.startswith("touch frame "):
                r = cmd.split()[2]
                n = cmd.split()[3]
                return f"[hid] frame ({n},{1 if r == 'gest' else 0}) done"
            if cmd.startswith("touch mgo "):
                rt = cmd.split()[2]
                fl = (1 if "gest" in rt else 0) | (2 if "+" in rt else 0)
                n = (len(cmd.split()) - 4) // 2
                return f"[hid] multi ({n},{fl}) done"
            return ""

        worst_5_frame = [(i, 1679, 2519) for i in range(5)]
        worst_5_drag = [(i, 1679, 2519, 1679, 2519) for i in range(5)]
        with mock.patch.object(pad, "serial_exec", side_effect=fake_serial):
            pad.frame(worst_5_frame, route="gest", rot=0)
            pad.release(route="gest")
            pad.multi_drag(worst_5_drag, ms=5000, route="gest", keep_down=True, rot=0)
            pad.swipe("up", fingers=3, route="gest", rot=0)
        self.assertEqual(cmds[1], "touch frame gest 0")
        self.assertTrue(cmds[2].startswith("touch m0 5 "))
        self.assertTrue(cmds[3].startswith("touch mgo gest+ 5000 "))

    def test_rotate_chains_single_m0_and_releases_on_error(self) -> None:
        pad = pad_ui.PadUI(use_lease=False)
        cmds: list[str] = []

        def fake_serial(cmd: str, **kwargs):
            cmds.append(cmd)
            if cmd.startswith("touch m0 "):
                return "[touch] m0 n=2"
            if cmd.startswith("touch mgo "):
                rt = cmd.split()[2]
                fl = (1 if "gest" in rt else 0) | (2 if "+" in rt else 0)
                return f"[hid] multi (2,{fl}) done"
            if cmd.startswith("touch frame "):
                return "[hid] frame (0,0) done"
            return ""

        with mock.patch.object(pad, "serial_exec", side_effect=fake_serial):
            res = pad.rotate(0.5, 0.5, 0.2, 0, 90, ms=240, segments=4, route="hid", norm=True, rot=0)
        self.assertTrue(res["ok"])
        self.assertEqual(sum(1 for c in cmds if c.startswith("touch m0 ")), 1)
        self.assertEqual(sum(1 for c in cmds if c.startswith("touch mgo hid+ ")), 3)
        self.assertEqual(sum(1 for c in cmds if c.startswith("touch mgo hid ")), 1)

        # Simulate failure on 2nd segment -> must emit release frame.
        cmds2: list[str] = []

        def fail_mid(cmd: str, **kwargs):
            cmds2.append(cmd)
            if cmd.startswith("touch m0 "):
                return "[touch] m0 n=2"
            if len([c for c in cmds2 if c.startswith("touch mgo ")]) == 2:
                raise pad_ui.PadUITimeoutError("boom")
            if cmd.startswith("touch mgo "):
                return "[hid] multi (2,2) done"
            if cmd.startswith("touch frame "):
                return "[hid] frame (0,0) done"
            return ""

        with mock.patch.object(pad, "serial_exec", side_effect=fail_mid):
            with self.assertRaises(pad_ui.PadUITimeoutError):
                pad.rotate(0.5, 0.5, 0.2, 0, 90, ms=240, segments=4, route="hid", norm=True, rot=0)
        self.assertEqual(cmds2[-1], "touch frame hid 0")


if __name__ == "__main__":
    unittest.main()
