#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for scripts/check_pr_hygiene.py safety and workflow guardrails."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import check_pr_hygiene as cph  # noqa: E402


class CheckPrHygieneTests(unittest.TestCase):
    def test_probe_steps_syntax_valid_and_invalid(self) -> None:
        ok_data = b"""# comment
@fail-regex PANIC
@summary-regex \\[sys\\]
wait:\\[hwmon\\] ready::30
exec:sys health::smmu_err=0::10
assert:smmu_err=0::3
@on-fail
exec?:sys snap::smmu_err=::6
@always
sleep:1
"""
        self.assertEqual(cph._check_probe_steps_syntax("scripts/probes/ok.steps", ok_data), [])

        bad_colon = b"exec?:usb status::\\[usb\\] alt:::6\n"
        errs = cph._check_probe_steps_syntax("scripts/probes/bad.steps", bad_colon)
        self.assertTrue(any(":::" in e for e in errs), errs)

        bad_dir = b"unknown_cmd:foo\n"
        errs2 = cph._check_probe_steps_syntax("scripts/probes/bad2.steps", bad_dir)
        self.assertTrue(any("unrecognized probe directive" in e for e in errs2), errs2)

        empty_errs = cph._check_probe_steps_syntax("scripts/probes/empty.steps", b"# only comment\n")
        self.assertTrue(any("no executable steps" in e for e in empty_errs), empty_errs)

    def test_all_repo_probes_exist_and_parse(self) -> None:
        pdir = ROOT / "scripts/probes"
        self.assertTrue(pdir.is_dir(), "scripts/probes/ must exist")
        for _, names in cph.PROBE_RULES:
            for name in names:
                self.assertTrue((pdir / f"{name}.steps").is_file(), f"Missing PROBE_RULES target: {name}.steps")
        self.assertTrue((pdir / "coldboot_b1.steps").is_file())
        for sf in sorted(pdir.glob("*.steps")):
            errs = cph._check_probe_steps_syntax(str(sf.relative_to(ROOT)), sf.read_bytes())
            self.assertEqual(errs, [], f"Probe syntax error in {sf.name}: {errs}")

    def test_board_toml_kernel_args_limit(self) -> None:
        real_bt = ROOT / "board/opd2515/board.toml"
        self.assertIsNone(cph._check_board_toml_kernel_args("board/opd2515/board.toml", real_bt.read_bytes()))

        ok_toml = b'[boot]\nkernel_args = ["cpus=8", "smp=1"]\n'
        self.assertIsNone(cph._check_board_toml_kernel_args("board/opd2515/board.toml", ok_toml))

        too_long = ('[boot]\nkernel_args = ["' + ("a" * 1020) + '"]\n').encode("utf-8")
        err = cph._check_board_toml_kernel_args("board/opd2515/board.toml", too_long)
        self.assertIsNotNone(err)
        self.assertIn("1020", err or "")

    def test_personal_host_path_regex(self) -> None:
        self.assertIsNotNone(cph.RE_PERSONAL_HOST_PATH.search("/Users/alice/project/foo.py"))
        self.assertIsNone(cph.RE_PERSONAL_HOST_PATH.search("/Users/macos/Library/Firmware/foo.bin"))
        self.assertIsNone(cph.RE_PERSONAL_HOST_PATH.search("/Users/Shared/cache"))
        self.assertIsNone(cph.RE_PERSONAL_HOST_PATH.search("/Users/runner/work/repo"))

    def test_gate_c_platform_routing(self) -> None:
        docs_only = [("M", "README.md"), ("M", "docs/BUILD_FROM_SOURCE.md")]
        self.assertFalse(cph._needs_gate_c(docs_only))
        self.assertFalse(cph._needs_gate_c_macos(docs_only))

        portable_cpp = [
            ("M", "board/opd2515/package/Opd2515Bluetooth.c"),
            ("M", "board/opd2515/package/Opd2515BtProto.h"),
            ("M", "tests/bt_host_test.cpp"),
        ]
        self.assertTrue(cph._needs_gate_c(portable_cpp))
        self.assertFalse(cph._needs_gate_c_macos(portable_cpp))

        portable_py = [("M", "scripts/build_shngroot.py"), ("M", "tests/test_build_shngroot.py")]
        self.assertTrue(cph._needs_gate_c(portable_py))
        self.assertFalse(cph._needs_gate_c_macos(portable_py))

        swift_app = [("M", "tools/tablet/OPDTouchControl/Keyboard/OPDKeyboardEngine.swift")]
        self.assertTrue(cph._needs_gate_c(swift_app))
        self.assertTrue(cph._needs_gate_c_macos(swift_app))

        ota_script = [("M", "scripts/ota_local_build.py")]
        self.assertTrue(cph._needs_gate_c(ota_script))
        self.assertTrue(cph._needs_gate_c_macos(ota_script))

        ci_workflow = [("M", ".github/workflows/pr-ci.yml")]
        self.assertTrue(cph._needs_gate_c(ci_workflow))
        self.assertTrue(cph._needs_gate_c_macos(ci_workflow))

    def test_ctl_hw_dynamic_sysctl_regex(self) -> None:
        self.assertIsNotNone(cph.RE_CTL_HW_DYNAMIC_SYSCTL.search("gOid.oid_parent = &sysctl__hw_children;"))
        self.assertIsNotNone(cph.RE_CTL_HW_DYNAMIC_SYSCTL.search("SYSCTL_INT(_hw, OID_AUTO, foo, CTLFLAG_RW, &v, 0, \"\");"))
        self.assertIsNone(cph.RE_CTL_HW_DYNAMIC_SYSCTL.search("gOid.oid_parent = &sysctl__kern_children;"))
        self.assertIsNone(cph.RE_CTL_HW_DYNAMIC_SYSCTL.search("const bool r = name[0] == CTL_HW && name[1] == HW_PAGESIZE;"))

    def test_new_source_spdx_check(self) -> None:
        ok = b"// SPDX-License-Identifier: BSD-2-Clause-Patent\nint main() { return 0; }\n"
        bad = b"// No license header\nint main() { return 0; }\n"
        self.assertIsNone(cph._check_new_source_spdx("board/opd2515/package/Opd2515Foo.cpp", ok))
        self.assertIsNotNone(cph._check_new_source_spdx("board/opd2515/package/Opd2515Foo.cpp", bad))
        # Patches under board/opd2515/patches/ are exempt
        self.assertIsNone(cph._check_new_source_spdx("board/opd2515/patches/xnu/0010-foo.patch", bad))

    def test_orphan_host_test_detection(self) -> None:
        preflight = 'tests/bt_host_test.cpp\ntests/display_host_test.cpp\n'
        others = {
            "tests/display_host_test.cpp": '#include "idle_cases_test.cpp"\n',
        }
        test_body = b"// SPDX-License-Identifier: BSD-2-Clause-Patent\nint main() { return 0; }\n"
        self.assertIsNone(cph._check_registered_host_test("tests/bt_host_test.cpp", test_body, preflight, others))
        self.assertIsNone(cph._check_registered_host_test("tests/idle_cases_test.cpp", test_body, preflight, others))
        err = cph._check_registered_host_test("tests/orphan_host_test.cpp", test_body, preflight, others)
        self.assertIsNotNone(err)
        self.assertIn("preflight_audit.py", err or "")

    def test_cross_subsystem_detection(self) -> None:
        single = [
            ("M", "board/opd2515/package/Opd2515Wifi.cpp"),
            ("M", "board/opd2515/package/Opd2515Stage6.cpp"),
            ("M", "board/opd2515/package/Opd2515Rproc.cpp"),
        ]
        self.assertEqual(cph._detect_driver_subsystems(single), ["wifi"])

        multi = [
            ("M", "board/opd2515/package/Opd2515DpuProbe.cpp"),
            ("M", "board/opd2515/package/Opd2515Camera.cpp"),
            ("M", "board/opd2515/package/Opd2515Rtc.cpp"),
        ]
        self.assertEqual(cph._detect_driver_subsystems(multi), ["display", "camera", "power"])


if __name__ == "__main__":
    unittest.main()
