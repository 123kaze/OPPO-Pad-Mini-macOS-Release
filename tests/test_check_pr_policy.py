#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host unit tests for scripts/check_pr_policy.py and .github/workflows/pr-policy.yml."""
from __future__ import annotations

import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import check_pr_policy as cpp  # noqa: E402


COMPLIANT_FW_BODY = """
## 变更摘要与根因 / Summary & Root Cause
- 关联 Issue：`Refs #12`
- 核心改动：修复蓝牙容器回退逻辑。

## 验证级别与实证 / Verification
- [x] `partial-hw` — 已在 OPD2515 真机部分验证
- 验证基于的基线 Commit SHA：`596ec68`
- 原厂 ColorOS 固件版本：`OPD2515_16.0.10.500(CN01)`
- Android A/B 槽位与 macOS 启动方式：`Android _b` + `ESP next`

## 专项质量门禁（命中对应类别时必填）

### A. 性能 / 发热 / 功耗 / 掉帧 / 掉线 / 稳定性 PR
- [x] 不适用

### B. macOS UI / 触控 / 虚拟键盘 / 锁屏 PR
- [x] 不适用

### C. 跨 ColorOS 固件版本 / 高通子系统 / `.pins` 相关 PR
- [x] 已在上方如实申报 ColorOS 完整版本、Android A/B 槽位与 macOS 启动槽位

## 提交前强制检查 / Mandatory Checklist
- [x] **已阅读并遵守项目公开工作流**
- [x] **单 PR 单职责**
- [x] **无专有/敏感文件或隐私信息**
- [x] **遵守硬件与内核安全红线**
- [x] **AI 辅助声明 / AI-Assisted Disclosure**
  - 是否使用：`是（AI 已遵循 AGENTS.md，已逐行审阅）`
  - 工具与具体模型名称：`Claude Code (Claude Opus 4.6)`
"""


class CheckPrPolicyTests(unittest.TestCase):
    def test_compliant_firmware_pr_passes(self) -> None:
        res = cpp.evaluate_pr_policy(
            title="fix(bt): try fallback rampatch container on controller rejection",
            body=COMPLIANT_FW_BODY,
            changed_files=[
                "board/opd2515/package/Opd2515Bluetooth.c",
                "board/opd2515/package/Opd2515BtProto.h",
                "tests/bt_host_test.cpp",
            ],
            repo_root=ROOT,
        )
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["errors"], [])
        self.assertEqual(res["verify_level"], "partial-hw")

    def test_compliant_docs_only_pr_without_ai(self) -> None:
        body = """
## 验证级别与实证 / Verification
- [x] `docs-only` — 仅文档改动

## 提交前强制检查 / Mandatory Checklist
- [x] 已阅读并遵守项目公开工作流
- [x] 单 PR 单职责
- [x] 无专有/敏感文件或隐私信息
- [x] **AI 辅助声明 / AI-Assisted Disclosure**
  - 是否使用：`否`
"""
        res = cpp.evaluate_pr_policy(
            title="docs(guide): clarify GBL fastboot instructions",
            body=body,
            changed_files=["README.md", "docs/BUILD_FROM_SOURCE.md"],
            repo_root=ROOT,
        )
        self.assertTrue(res["ok"], res)
        self.assertEqual(res["errors"], [])

    def test_docs_only_rejected_when_code_changed(self) -> None:
        body = """
- [x] `docs-only`
## 提交前强制检查 / Mandatory Checklist
- [x] 1
- [x] 2
- [x] 3
- [x] **AI 辅助声明**
  - 是否使用：`否`
"""
        res = cpp.evaluate_pr_policy(
            title="fix(wifi): tweak timeout",
            body=body,
            changed_files=["board/opd2515/package/Opd2515Wifi.cpp"],
            repo_root=ROOT,
        )
        self.assertFalse(res["ok"])
        self.assertTrue(any("docs-only" in e for e in res["errors"]), res["errors"])

    def test_host_only_forbids_fixes_issue_keyword(self) -> None:
        body = """
- 关联 Issue：Fixes #42
- [x] `host-only`
- 验证基于的基线 Commit SHA：`596ec68`
## 提交前强制检查 / Mandatory Checklist
- [x] 1
- [x] 2
- [x] 3
- [x] **AI 辅助声明**
  - 是否使用：`否`
"""
        res = cpp.evaluate_pr_policy(
            title="fix(tests): add parser bounds test",
            body=body,
            changed_files=["tests/test_check_pr_hygiene.py"],
            repo_root=ROOT,
        )
        self.assertFalse(res["ok"])
        self.assertTrue(any("Fixes #42" in e for e in res["errors"]), res["errors"])

    def test_untouched_ai_placeholder_rejected(self) -> None:
        raw_template = (ROOT / ".github/PULL_REQUEST_TEMPLATE.md").read_text(encoding="utf-8")
        # Even if a contributor checks host-only and fills baseline SHA, untouched AI placeholder must fail
        body = raw_template.replace("- [ ] `host-only`", "- [x] `host-only`").replace(
            "- 验证基于的基线 Commit SHA：", "- 验证基于的基线 Commit SHA：`596ec68`"
        )
        res = cpp.evaluate_pr_policy(
            title="fix(scripts): minor tweak",
            body=body,
            changed_files=["scripts/check_pr_hygiene.py"],
            repo_root=ROOT,
        )
        self.assertFalse(res["ok"])
        self.assertTrue(any("AI 辅助声明" in e for e in res["errors"]), res["errors"])

    def test_missing_template_and_conditional_gates_caught(self) -> None:
        # Simulates a free-form PR touching display + UI + sleep without the template
        body = """
## Summary
Wire idle display sleep to OLED ULPS.
Changes:
- `Opd2515Dpu.cpp`: add idle ULPS hook
- `Opd2515Cam.cpp`: tweak I2C helper
"""
        res = cpp.evaluate_pr_policy(
            title="feat(display): wire idle display sleep to ULPS",
            body=body,
            changed_files=[
                "board/opd2515/package/Opd2515DpuProbe.cpp",
                "tools/tablet/OPDTouchControl/OPDTouchControlApp.swift",
            ],
            repo_root=ROOT,
        )
        self.assertFalse(res["ok"])
        joined_err = "\n".join(res["errors"])
        self.assertIn("验证级别", joined_err)
        self.assertIn("AI 辅助声明", joined_err)
        self.assertIn("### C.", joined_err)
        self.assertIn("### B.", joined_err)
        self.assertIn("### A.", joined_err)
        self.assertIn("ColorOS", joined_err)
        # Non-existent files in body must be flagged as drift warning
        self.assertTrue(any("Opd2515Dpu.cpp" in w for w in res["warnings"]), res["warnings"])

    def test_policy_exempt_label_converts_errors_to_warnings(self) -> None:
        res = cpp.evaluate_pr_policy(
            title="revert: emergency rollback",
            body="Quick revert",
            changed_files=["scripts/check_pr_hygiene.py"],
            labels=["policy:exempt"],
            repo_root=ROOT,
        )
        self.assertTrue(res["ok"])
        self.assertTrue(res["exempted"])
        self.assertEqual(res["errors"], [])
        self.assertTrue(any("policy:exempt" in w for w in res["warnings"]))

    def test_pr_policy_workflow_security_invariants(self) -> None:
        """Guard .github/workflows/pr-policy.yml against pull_request_target checkout/injection bugs."""
        wf = ROOT / ".github/workflows/pr-policy.yml"
        self.assertTrue(wf.is_file(), "Missing .github/workflows/pr-policy.yml")
        text = wf.read_text(encoding="utf-8")
        non_comment = "\n".join(ln for ln in text.splitlines() if not ln.lstrip().startswith("#"))
        self.assertIn("pull_request_target:", non_comment)
        self.assertIn("ref: ${{ github.event.pull_request.base.ref }}", non_comment)
        # Must NEVER check out untrusted PR head code
        self.assertNotRegex(non_comment, r"\bref:\s*.*pull_request\.head")
        self.assertNotIn("github.event.pull_request.head", non_comment)
        # Must NEVER interpolate untrusted PR title/body directly into shell
        self.assertNotRegex(non_comment, r"\$\{\{\s*github\.event\.pull_request\.(title|body)\s*\}\}")
        self.assertIn("PR Policy Check", non_comment)
        self.assertIn("persist-credentials: false", non_comment)


if __name__ == "__main__":
    unittest.main()
