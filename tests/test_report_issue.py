#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-only Gate C regression tests for `scripts/report_issue.py` and `collect_logs.py` extensions."""
from __future__ import annotations

import contextlib
import io
import json
import sys
import tempfile
import unittest
import urllib.parse
import zipfile
from pathlib import Path
from unittest.mock import patch

SCRIPTS_DIR = Path(__file__).resolve().parents[1] / "scripts"
sys.path.insert(0, str(SCRIPTS_DIR))

import collect_logs  # noqa: E402
import report_issue  # noqa: E402


def _make_bundle(
    dest: Path,
    files: dict[str, str],
    extra_binary: dict[str, bytes] | None = None,
) -> Path:
    folder = "opd2515-diag-20261221-120000"
    with zipfile.ZipFile(dest, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for rel, content in files.items():
            zf.writestr(f"{folder}/{rel}", content.encode("utf-8"))
        for rel, raw in (extra_binary or {}).items():
            zf.writestr(f"{folder}/{rel}", raw)
    return dest


class ReportIssueTests(unittest.TestCase):
    def test_klog_delta_by_head_and_wraparound_anchor(self) -> None:
        before = "line1\nline2\nline3\n"
        after = "line1\nline2\nline3\nline4\nline5\n"
        self.assertEqual(
            collect_logs.compute_klog_delta(before, after, before_head=18, after_head=30),
            "line4\nline5\n",
        )
        self.assertEqual(
            collect_logs.compute_klog_delta(before, before, before_head=18, after_head=18),
            "",
        )
        # Ring wraparound without klog_head
        b_wrap = "old0\nline1\nline2\nline3\n"
        a_wrap = "line1\nline2\nline3\nnewA\nnewB\n"
        self.assertEqual(
            collect_logs.compute_klog_delta(b_wrap, a_wrap, None, None),
            "newA\nnewB\n",
        )

    def test_token_and_private_key_sanitization(self) -> None:
        raw = (
            "Authorization: Bearer abcdef1234567890XYZ\n"
            "token=ghp_1234567890abcdefghijklmnopQRST\n"
            "github_pat_11ABCDEFGH_0123456789abcdefghijk\n"
            "key=sk-proj-1234567890abcdefghijklmnop\n"
            "-----BEGIN OPENSSH PRIVATE KEY-----\nSECRET\n-----END OPENSSH PRIVATE KEY-----\n"
        )
        clean = collect_logs.sanitize_text(raw)
        for leaked in ("ghp_123456", "github_pat_11", "sk-proj-123", "abcdef1234567890", "BEGIN OPENSSH"):
            self.assertNotIn(leaked, clean)
        self.assertEqual(report_issue.audit_privacy_leaks(clean), [])

    def test_privacy_audit_blocks_raw_secrets_and_proprietary_binaries(self) -> None:
        bad_text = (
            "Found ghp_1234567890abcdefghijklmnopQRST at 192.168.1.99 "
            "mac=aa:bb:cc:dd:ee:ff user=/Users/alice/work email=alice@example.com"
        )
        violations = report_issue.audit_privacy_leaks(
            bad_text,
            bundle_members=["opd2515-diag-x/SUMMARY.md", "opd2515-diag-x/vpu40_1v.mbn"],
        )
        rules = {v["rule"] for v in violations}
        self.assertIn("github_token", rules)
        self.assertIn("ipv4_address", rules)
        self.assertIn("mac_address", rules)
        self.assertIn("email", rules)
        self.assertIn("macos_user_path", rules)
        self.assertIn("proprietary_binary", rules)

    def test_privacy_audit_allows_version_strings_and_redacted_placeholders(self) -> None:
        ok_text = (
            "OPD2515_16.0.8.310(CN01) · Version 26.3.1.0 · release=v0.5.0\n"
            "path=/Users/<user>/Desktop path2=/Users/Shared/x path3=/Users/macos/Library\n"
            "ip=<LAN_IP> v6=<LINK_LOCAL_V6%en18> mac=<MAC> email=<EMAIL> loopback=127.0.0.1\n"
        )
        self.assertEqual(report_issue.audit_privacy_leaks(ok_text), [])

    def test_triage_detects_abl_fastboot_and_suppresses_new_issue(self) -> None:
        files = {
            "SUMMARY.md": "# OPD2515 诊断摘要",
            "fastboot-getvar.txt": "product: taro\n",
        }
        triage = report_issue.run_local_triage(files, {"meta": {"fastboot_product": "taro"}})
        codes = {f["code"] for f in triage}
        self.assertIn("abl_fastboot", codes)
        self.assertTrue(any(f["suppress_new_issue"] for f in triage))

    def test_triage_detects_build_pins_mismatch_and_dirty_build(self) -> None:
        files = {
            "SUMMARY.md": "# OPD2515 诊断摘要",
            "build-env.txt": (
                "=== Firmware .pins Verification ===\n"
                "  MISMATCH gen80900_zap.mbn (actual=100B sha=aaaa expected=200B sha=bbbb)\n"
            ),
            "build-log-tail.txt": "FAIL: Gate B sha256 mismatch on gen80900_zap.mbn\n",
        }
        manifest = {"mode": "build-env", "meta": {"repo_head": "64cf077", "repo_dirty": "true"}}
        triage = report_issue.run_local_triage(files, manifest)
        codes = {f["code"] for f in triage}
        self.assertIn("pins_mismatch", codes)
        self.assertIn("dirty_build", codes)
        topic = report_issue.infer_topic("auto", files, "", "")
        self.assertEqual(topic, "build")
        stage = report_issue.infer_stage("", topic, files, triage)
        self.assertEqual(stage, "A")

    def test_end_to_end_bundle_to_draft_respects_budget_and_web_url_cap(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            big_klog = "".join(f"[t={i}] native-metal: rejected format BGRA10XR\n" for i in range(1500))
            bundle = _make_bundle(
                tdp / "opd2515-diag-test.zip",
                {
                    "SUMMARY.md": "# OPD2515 诊断摘要 (20261221-120000)\n- **构建指纹**: `release=v0.5.0 git=64cf0770`\n",
                    "manifest.json": json.dumps(
                        {
                            "schema": "opd2515-diag-v2",
                            "mode": "ssh+serial",
                            "build_info": "release=v0.5.0 git=64cf0770 dirty=0 build_id=64cf0770-abcd1234",
                            "meta": {
                                "repro_new_reports_count": "1",
                                "repro_new_reports": "FlClash-2026-12-21.ips",
                            },
                        }
                    ),
                    "repro-diff.txt": "=== Repro Capture Window (T0 -> T1) ===\nDuration: 5s\nNew DiagnosticReports (1): FlClash-2026-12-21.ips\n",
                    "klog-delta.log": big_klog,
                    "gpu-metal-log-repro.txt": big_klog,
                    "reports-summary.txt": "=== .ips Crash Overview (total=1, panics=0, distinct=1) ===\n  - FlClash count=1 latest=FlClash-2026-12-21.ips (EXC_CRASH SIGABRT)\n",
                },
            )
            out_dir = tdp / "report-out"
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = report_issue.main(
                    [
                        "--bundle",
                        str(bundle),
                        "--title",
                        "FlClash 启动白屏",
                        "--trigger-step",
                        "打开 FlClash.app",
                        "--trigger-step",
                        "等待主窗口渲染",
                        "--frequency",
                        "always",
                        "--expected",
                        "正常显示主界面",
                        "--actual",
                        "窗口纯白并产生崩溃报告",
                        "--ai-note",
                        "日志显示 BGRA10XR 纹理格式被拒绝（待维护者确认）",
                        "--ai-agent",
                        "TestAgent",
                        "--no-network",
                        "--out-dir",
                        str(out_dir),
                        "--json",
                    ]
                )
            self.assertEqual(rc, 0)
            res = json.loads(buf.getvalue())
            self.assertTrue(res["privacy_audit_passed"])
            self.assertEqual(res["topic"], "gpu")
            self.assertEqual(res["stage"], "E")
            self.assertLessEqual(res["draft_chars"], report_issue.MAX_ISSUE_BODY_CHARS)
            self.assertLessEqual(res["web_url_chars"], report_issue.MAX_WEB_URL_CHARS)
            self.assertIn("template=bug_report.yml", res["web_url"])

            draft = Path(res["draft_md"]).read_text(encoding="utf-8")
            self.assertIn("<!-- opd2515-report: v1", draft)
            self.assertIn("topic: gpu", draft)
            self.assertIn("has_repro_window: true", draft)
            self.assertIn("1. 打开 FlClash.app", draft)
            self.assertIn("2. 等待主窗口渲染", draft)
            self.assertIn("尚未经维护者证实", draft)
            self.assertIn("klog-delta.log", draft)

    def test_web_prefill_sanitizes_imported_summary_before_encoding(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            summary = "# logs\nContact fixture@example.test; device at 2001:db8::42\n"
            bundle = _make_bundle(root / "fixture.zip", {"SUMMARY.md": summary})
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = report_issue.main(["--bundle", str(bundle), "--no-network",
                                        "--out-dir", str(root / "out"), "--json"])
            self.assertEqual(rc, 0)
            result = json.loads(buf.getvalue())
            self.assertTrue(result["privacy_audit_passed"])
            fields = urllib.parse.parse_qs(urllib.parse.urlsplit(result["web_url"]).query)
            prefill = fields["summary"][0]
            self.assertNotIn("fixture@example.test", prefill)
            self.assertNotIn("2001:db8::42", prefill)
            self.assertIn("<EMAIL>", prefill)
            self.assertIn("<IPV6>", prefill)

    def test_web_prefill_is_blocked_if_actual_query_fails_audit(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bundle = _make_bundle(root / "fixture.zip", {"SUMMARY.md": "# ok\n"})
            unsafe_url = "https://github.com/x/y/issues/new?" + urllib.parse.urlencode(
                {"summary": "fixture@example.test"})
            buf = io.StringIO()
            with (patch.object(report_issue, "build_web_prefill_url", return_value=unsafe_url),
                  patch.object(report_issue, "copy_to_clipboard", return_value=False) as copy,
                  contextlib.redirect_stdout(buf)):
                rc = report_issue.main(["--bundle", str(bundle), "--submit", "web",
                                        "--no-network", "--out-dir", str(root / "out"), "--json"])
            result = json.loads(buf.getvalue())
            self.assertEqual(rc, 3)
            self.assertFalse(result["privacy_audit_passed"])
            self.assertEqual(result["submit_status"], "blocked_by_privacy_audit")
            self.assertEqual(result["web_url"], "")
            self.assertEqual((root / "out/issue-url.txt").read_text(encoding="utf-8").strip(), "")
            copy.assert_not_called()

    def test_duplicate_search_does_not_send_token_from_raw_panic_text(self) -> None:
        token = "ghp_1234567890abcdefghijklmnopQRST"
        files = {"reports-summary.txt": f"KERNEL_PANIC\npanic(cpu 0): {token} fault\n"}
        queries = report_issue.extract_search_queries("GPU fault", "gpu", files, [])
        self.assertNotIn(token, " ".join(queries))
        with (patch.object(report_issue.shutil, "which", return_value="/usr/bin/gh"),
              patch.object(collect_logs, "run_cmd", return_value=(0, "[]", "")) as run):
            report_issue.search_duplicate_issues("x/y", [token, "GPU fault"])
        self.assertEqual(run.call_count, 1)
        self.assertIn("GPU fault", run.call_args.args[0])

    def test_gist_description_is_sanitized(self) -> None:
        with (patch.object(report_issue.shutil, "which", return_value="/usr/bin/gh"),
              patch.object(collect_logs, "run_cmd", return_value=(0, "https://gist.github.com/fixture", "")) as run):
            url, err = report_issue._create_secret_gist({"SUMMARY.md": "safe"}, "fixture@example.test.zip")
        self.assertEqual(err, "")
        self.assertEqual(url, "https://gist.github.com/fixture")
        args = run.call_args.args[0]
        description = args[args.index("--desc") + 1]
        self.assertNotIn("fixture@example.test", description)
        self.assertIn("<EMAIL>", description)

    def test_gh_submit_requires_confirm_flag_and_blocks_proprietary_binary_zip(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            clean_zip = _make_bundle(tdp / "clean.zip", {"SUMMARY.md": "# ok\n"})
            out1 = tdp / "o1"
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = report_issue.main(
                    ["--bundle", str(clean_zip), "--submit", "gh", "--no-network", "--out-dir", str(out1), "--json"]
                )
            self.assertEqual(rc, 0)
            res1 = json.loads(buf.getvalue())
            self.assertEqual(res1["submit_status"], "confirmation_required")
            self.assertFalse(res1["submitted"])

            # Zip containing a forbidden proprietary firmware file must be blocked (exit 3).
            bad_zip = _make_bundle(
                tdp / "bad.zip",
                {"SUMMARY.md": "# bad\n"},
                extra_binary={"gen80900_zap.mbn": b"\x7fELF"},
            )
            out2 = tdp / "o2"
            buf2 = io.StringIO()
            with contextlib.redirect_stdout(buf2):
                rc2 = report_issue.main(
                    ["--bundle", str(bad_zip), "--submit", "gh", "--confirm", "--no-network", "--out-dir", str(out2), "--json"]
                )
            self.assertEqual(rc2, 3)
            res2 = json.loads(buf2.getvalue())
            self.assertFalse(res2["privacy_audit_passed"])
            self.assertEqual(res2["submit_status"], "blocked_by_privacy_audit")

    def test_duplicate_search_parses_gh_results_and_suggests_open_issue(self) -> None:
        gh_json = json.dumps(
            [
                {"number": 37, "title": "[Bug] Flutter FlClash 白屏", "state": "OPEN", "url": "https://github.com/x/y/issues/37", "labels": [{"name": "bug"}]},
                {"number": 6, "title": "Old closed bug", "state": "CLOSED", "url": "https://github.com/x/y/issues/6", "labels": []},
            ]
        )
        with patch.object(report_issue.shutil, "which", return_value="/usr/bin/gh"), \
             patch.object(collect_logs, "run_cmd", return_value=(0, gh_json, "")):
            dups = report_issue.search_duplicate_issues("x/y", ["FlClash"], allow_network=True)
        self.assertEqual(len(dups), 2)
        self.assertEqual(dups[0]["number"], 37)
        self.assertEqual(dups[0]["state"], "OPEN")

    def test_collect_build_env_detects_pins_mismatch_without_dumping_binary(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            (repo / "board/opd2515/configs").mkdir(parents=True)
            (repo / "inputs").mkdir(parents=True)
            (repo / "board/opd2515/configs/test.pins").write_text(
                "0" * 64 + " fake_fw.mbn 12\n", encoding="utf-8"
            )
            (repo / "inputs/fake_fw.mbn").write_bytes(b"SECRET_BLOB_DATA_123456")
            stage = repo / "stage"
            stage.mkdir()
            info = collect_logs.collect_build_env(stage, repo_dir=repo)
            self.assertEqual(info.get("pins_mismatch"), "fake_fw.mbn")
            txt = (stage / "build-env.txt").read_text(encoding="utf-8")
            self.assertIn("MISMATCH fake_fw.mbn", txt)
            self.assertNotIn("SECRET_BLOB_DATA", txt)

    def test_run_cmd_ebadf_falls_back_to_posix_spawn(self) -> None:
        if not hasattr(collect_logs.os, "posix_spawn"):
            self.skipTest("posix_spawn unavailable")
        ebadf = OSError(collect_logs.errno.EBADF, "Bad file descriptor")
        with patch.object(collect_logs.subprocess, "run", side_effect=ebadf):
            rc, out, _ = collect_logs.run_cmd(["/bin/echo", "posix-spawn-fallback-ok"], timeout=5.0)
        self.assertEqual(rc, 0)
        self.assertEqual(out.strip(), "posix-spawn-fallback-ok")

    def test_search_queries_extract_firmware_filename_from_build_log(self) -> None:
        qs = report_issue.extract_search_queries(
            "本地构建校验失败",
            "build",
            {"build-log-tail.txt": "FAIL: gen80900_zap.mbn SHA-256 mismatch\n"},
            [],
        )
        self.assertIn("gen80900_zap.mbn", qs)


if __name__ == "__main__":
    unittest.main(verbosity=2)
