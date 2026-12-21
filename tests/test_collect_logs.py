#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only regression tests for sanitized diagnostic archive output."""
from __future__ import annotations

import contextlib
import io
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import collect_logs


class CollectLogsTests(unittest.TestCase):
    def test_ipv6_redaction_handles_compressed_and_mapped_addresses(self) -> None:
        samples = {
            "fe80::abcd:1234%en5": "<LINK_LOCAL_V6%en5>",
            "2001:db8::1234": "<IPV6>",
            "::ffff:192.0.2.10": "<IPV6>",
            "2001:db8:0:0:abcd:0:0:1": "<IPV6>",
        }
        for address, expected in samples.items():
            with self.subTest(address=address):
                self.assertEqual(collect_logs.sanitize_text(f"address=[{address}]"),
                                 f"address=[{expected}]")
        self.assertEqual(collect_logs.sanitize_text("remote 2001:db8::1."), "remote <IPV6>.")
        self.assertEqual(collect_logs.sanitize_text("time=12:34:56.789 kernel=27.3 status=OK"),
                         "time=12:34:56.789 kernel=27.3 status=OK")

    def test_host_home_paths(self) -> None:
        inputs = {
            r"repo=C:\Users\Fixture Owner\Projects\opd": r"repo=C:\Users\<user>\Projects\opd",
            "repo=C:/Users/Fixture Owner/Projects/opd": "repo=C:/Users/<user>/Projects/opd",
            "tool.ssh=/home/fixture-owner/bin/ssh": "tool.ssh=/home/<user>/bin/ssh",
            "repo=/Users/fixture-owner/src/opd": "repo=/Users/<user>/src/opd",
            "repo=/Users/Shared/opd": "repo=/Users/Shared/opd",
        }
        for raw, expected in inputs.items():
            with self.subTest(raw=raw):
                self.assertEqual(collect_logs.sanitize_text(raw), expected)

    def test_archive_omits_ssh_target_and_host_from_error(self) -> None:
        target = "fixture-owner@lab-pad"
        with tempfile.TemporaryDirectory() as td:
            out = Path(td) / "diag.zip"
            error = f"ssh: connect to host lab-pad port 22: Connection refused\n{target}: Permission denied"
            with patch.object(collect_logs, "discover_serial_ports", return_value=[]), \
                 patch.object(collect_logs.shutil, "which", return_value=None), \
                 patch.object(collect_logs, "collect_host_info", return_value=r"repo=C:\Users\Fixture Owner\opd"), \
                 patch.object(collect_logs, "run_cmd", return_value=(255, "", error)), \
                 contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(collect_logs.main(["--ssh", target, "--out", str(out)]), 0)
            with zipfile.ZipFile(out) as archive:
                members = {Path(name).name: archive.read(name).decode("utf-8") for name in archive.namelist()}
            joined = "\n".join(members.values())
            for private in ("fixture-owner", "Fixture Owner", "lab-pad"):
                self.assertNotIn(private, joined)
            self.assertIn("Connection refused", members["ssh-diag.txt"])
            self.assertIn("Permission denied", members["ssh-diag.txt"])
            self.assertIn("ssh_rc**: `255`", members["SUMMARY.md"])


    def test_successful_ssh_capture_redacts_all_saved_logs(self) -> None:
        target = "fixture-owner@lab-pad"
        reports_payload = (
            '{"summary": "proc=WeChat path=/Users/fixture-owner/app exc=EXC_BAD_ACCESS", '
            '"raw_crashes": {"WeChat-2026.ips": "{\\"procPath\\": \\"/Users/fixture-owner/WeChat\\"}"}}'
        )
        captures = [
            (0, f"macOS 27.3 on {target}", ""),
            (0, "peer=[2001:db8::1234] status=OK", ""),
            (0, "target=lab-pad log=pen-connected", ""),
            (0, "=== ps ===\n100 1 S 1.0 0.5 4096 00:10 /Users/fixture-owner/app", ""),
            (0, "2026-12-21 native-metal: ok on lab-pad", ""),
            (0, "2026-12-21 NativeAdrenoMetal info on lab-pad", ""),
            (0, reports_payload, ""),
        ]
        with tempfile.TemporaryDirectory() as td, patch.object(collect_logs, "run_cmd", side_effect=captures) as run:
            stage = Path(td)
            result = collect_logs.collect_ssh(target, stage)
            self.assertEqual(result["ssh_rc"], "0")
            self.assertEqual(result["ssh_target"], "<SSH_ENDPOINT>")
            self.assertEqual(result["raw_crashes_count"], "1")
            self.assertIn("ls -lan", run.call_args_list[0].args[0][-1])
            self.assertIn("macOS 27.3", (stage / "ssh-diag.txt").read_text(encoding="utf-8"))
            self.assertEqual((stage / "klog-current.log").read_text(encoding="utf-8"),
                             "peer=[<IPV6>] status=OK")
            self.assertEqual((stage / "companion-logs.txt").read_text(encoding="utf-8"),
                             "target=<SSH_ENDPOINT> log=pen-connected")
            self.assertIn("/Users/<user>/app", (stage / "process-snapshot.txt").read_text(encoding="utf-8"))
            self.assertIn("native-metal: ok on <SSH_ENDPOINT>", (stage / "unified-log-5m.txt").read_text(encoding="utf-8"))
            self.assertIn("NativeAdrenoMetal info on <SSH_ENDPOINT>", (stage / "gpu-metal-log.txt").read_text(encoding="utf-8"))
            self.assertIn("/Users/<user>/app", (stage / "reports-summary.txt").read_text(encoding="utf-8"))
            self.assertIn("/Users/<user>/WeChat", (stage / "crashes" / "WeChat-2026.ips").read_text(encoding="utf-8"))

    def test_link_local_ssh_cmd_uses_ipv6_and_skips_known_hosts(self) -> None:
        cmd = collect_logs._build_ssh_base_cmd("macos@fe80::1234%en18")
        self.assertIn("-6", cmd)
        self.assertIn("StrictHostKeyChecking=no", cmd)
        self.assertIn("UserKnownHostsFile=/dev/null", cmd)
        self.assertNotIn("composedMessage", collect_logs.UNIFIED_LOG_PREDICATE)
        self.assertIn("eventMessage CONTAINS", collect_logs.UNIFIED_LOG_PREDICATE)
        self.assertIn("NativeAdrenoMetal", collect_logs.GPU_METAL_LOG_PREDICATE)


if __name__ == "__main__":
    unittest.main(verbosity=2)
