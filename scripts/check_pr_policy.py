#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""OPD2515 PR Policy, Template & Conditional Gate Checker.

Designed to be 100% safe on untrusted pull requests (including `pull_request_target`):
  - Never executes code from the PR branch and never checks out PR commits.
  - Inspects only PR metadata (title, body, labels) and changed file paths
    provided as static JSON/text inputs from the GitHub API or local CLI.
  - Produces structured JSON + an idempotent Markdown PR comment guiding
    contributors on exact missing compliance items.

Exit codes:
  0: Policy passed (or exempted by maintainer label `policy:exempt`).
  1: One or more blocking policy violations found.
  2: Invocation or input error.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any

COMMENT_MARKER = "<!-- opd2515-pr-policy -->"
EXEMPT_LABEL = "policy:exempt"
COMPLIANCE_LABEL = "needs-compliance"

DOCS_ONLY_EXACT = {
    "LICENSE",
    "NOTICE",
    "THIRD_PARTY_NOTICES.md",
    ".github/PULL_REQUEST_TEMPLATE.md",
}
DOCS_ONLY_PREFIXES = (
    "docs/",
    "assets/",
    "LICENSES/",
    ".github/ISSUE_TEMPLATE/",
)

# Firmware-sensitive subsystems (CONTRIBUTING.md §5.4)
FIRMWARE_SENSITIVE_PATTERNS: tuple[re.Pattern[str], ...] = (
    re.compile(
        r"^board/opd2515/package/Opd2515"
        r"(Wifi|Wpa|Awdl|Bluetooth|Bt|Sensors|Orient|Rproc|Stage6|Dpu|Display|Gpu|Vpu|Audio|Power|FastChg|Usb)"
    ),
    re.compile(r"^board/opd2515/package/qcom(_iris)?/"),
    re.compile(r"^board/opd2515/configs/.*\.pins$"),
    re.compile(r"^scripts/(firmware_pins|ota_local_build|prepare_runtime_inputs|prepare_esp_upgrade)\.py$"),
)

# macOS UI / Touch / Keyboard / Lock Screen (CONTRIBUTING.md §5.3)
GUI_SENSITIVE_PATTERNS: tuple[re.Pattern[str], ...] = (
    re.compile(r"^tools/tablet/(OPDTouchControl|OPDInputMethod|OPDUnlock)/"),
    re.compile(r"^board/opd2515/package/Opd2515(Touch|Kbd|Stylus)"),
    re.compile(r"^board/opd2515/package/.*KeyStore"),
)

# Performance / Thermal / Power / Sleep / Wi-Fi SSR / Stability (CONTRIBUTING.md §5.2)
RCA_FILE_PATTERNS: tuple[re.Pattern[str], ...] = (
    re.compile(r"^board/opd2515/package/Opd2515(Power|Lpm|FastChg|IdleDisplay)"),
    re.compile(r"^scripts/(bench_|daily_workload)"),
)
RCA_TITLE_RE = re.compile(
    r"\b(perf|power|thermal|sleep|ulps|jank|fps|ssr|panic|hang|freeze|drain|throttl\w*|latency)\b",
    re.IGNORECASE,
)

FORK_REPOS = (
    "UniXNU",
    "DarwinBoot",
    "RamBlock",
    "ArmSmmu4K",
    "XnuPrelink",
    "AdrenoMetal",
    "gbl_root_canoe",
)
FORK_PR_RE = re.compile(
    r"(?:https?://github\.com/GuangYiDing/(" + "|".join(FORK_REPOS) + r")/pull/\d+"
    r"|GuangYiDing/(" + "|".join(FORK_REPOS) + r")(?:/pull/|#)\d+)",
    re.IGNORECASE,
)

# Conventional commit-style PR title
CONVENTIONAL_TITLE_RE = re.compile(
    r"^(feat|fix|perf|refactor|docs|test|chore|ci|build|revert|style|ota)"
    r"(\([a-zA-Z0-9,._/ -]+\))?!?: .+"
)

# Verification levels in PULL_REQUEST_TEMPLATE.md
VERIFY_CHECKBOX_RE = re.compile(
    r"^\s*-\s*\[([xX])\]\s*`?(docs-only|host-only|partial-hw|full-hw)`?\b",
    re.MULTILINE,
)

CLOSING_ISSUE_RE = re.compile(r"\b(fixes|closes|resolves)\s+#(\d+)\b", re.IGNORECASE)

# Baseline commit/version line (flexible enough for template and natural variants)
BASELINE_LINE_RE = re.compile(
    r"(?:基线|baseline|Commit\s*SHA)[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)
BASELINE_VALUE_RE = re.compile(
    r"(?:\b[0-9a-f]{7,40}\b|\bv\d+\.\d+(?:\.\d+)?\b|\borigin/main\b|\bmain\b)",
    re.IGNORECASE,
)

# ColorOS version & Android A/B slot lines
COLOROS_LINE_RE = re.compile(
    r"(?:原厂\s*)?ColorOS[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)
SLOT_LINE_RE = re.compile(
    r"(?:Android\s*A/B\s*槽位|A/B\s*槽位|槽位与\s*macOS\s*启动|Android\s*slot)[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)

# AI disclosure markers
AI_SECTION_RE = re.compile(
    r"(AI\s*辅助声明|AI-Assisted\s*Disclosure)",
    re.IGNORECASE,
)
AI_PLACEHOLDER_PATTERNS: tuple[re.Pattern[str], ...] = (
    re.compile(r"否\s*/\s*是（AI\s*已遵循"),
    re.compile(r"不适用\s*/\s*<工具与模型>"),
    re.compile(r"<工具与模型>"),
    re.compile(r"<tool\s*(?:and|&|/)\s*model>", re.IGNORECASE),
)
AI_USED_NO_RE = re.compile(
    r"是否使用[^\n]*?[：:]\s*`?\s*(否|no|未使用|none)\b",
    re.IGNORECASE,
)
AI_USED_YES_RE = re.compile(
    r"是否使用[^\n]*?[：:]\s*`?\s*(是|yes)\b",
    re.IGNORECASE,
)
AI_MODEL_LINE_RE = re.compile(
    r"(?:具体模型名称|工具与\*{0,2}具体模型名称|model(?:\s*name)?)[^\n]*?[：:]\s*(.+)",
    re.IGNORECASE,
)

CHECKLIST_HEADER_RE = re.compile(
    r"(提交前强制检查|Mandatory\s*Checklist)",
    re.IGNORECASE,
)

# Standard doc/workflow files often cited in commands/context, not drift targets
STANDARD_CONTEXT_FILES = {
    "scripts/check_pr_hygiene.py",
    "scripts/check_pr_policy.py",
    "scripts/preflight_audit.py",
    "scripts/dev_cycle.sh",
    "scripts/boot_and_probe.sh",
    "scripts/collect_logs.py",
    "scripts/report_issue.py",
    "scripts/daily_workload.py",
    "scripts/bench_stage7.sh",
    "scripts/bench_low_fps.py",
    "scripts/pad_ui.py",
    "scripts/setup_build.sh",
    "scripts/build_and_audit.sh",
    "scripts/run_touch_bench.sh",
    "board/opd2515/board.toml",
    "board/opd2515/configs/unixnu.toml.template",
}

BACKTICK_CODE_FILE_RE = re.compile(
    r"`((?:(?:board|tests|tools|scripts)/[A-Za-z0-9_./-]+\.(?:cpp|c|h|hpp|mm|m|swift|py|sh|toml|pins|patch))"
    r"|(?:Opd2515[A-Za-z0-9_]+\.(?:cpp|c|h|mm)))`"
)


def _strip_comments_and_fences(text: str) -> str:
    """Remove HTML comments and fenced code blocks so template hints / logs do not trigger rules."""
    no_comments = re.sub(r"<!--[\s\S]*?-->", "", text)
    no_fences = re.sub(r"```[\s\S]*?```", "", no_comments)
    return no_fences


def _is_docs_only_file(path: str) -> bool:
    norm = path.replace("\\", "/")
    if norm in DOCS_ONLY_EXACT or norm.endswith(".md"):
        return True
    return any(norm.startswith(p) for p in DOCS_ONLY_PREFIXES)


def _extract_section(text: str, heading_re: re.Pattern[str]) -> str | None:
    """Extract markdown section starting at heading_re up to next heading of same/higher level."""
    lines = text.splitlines()
    start_idx: int | None = None
    start_level = 3
    for idx, line in enumerate(lines):
        if heading_re.search(line):
            m = re.match(r"^\s*(#{1,6})\s+", line)
            start_level = len(m.group(1)) if m else 3
            start_idx = idx
            break
    if start_idx is None:
        return None
    out = [lines[start_idx]]
    for line in lines[start_idx + 1 :]:
        m = re.match(r"^\s*(#{1,6})\s+", line)
        if m and len(m.group(1)) <= start_level:
            break
        out.append(line)
    return "\n".join(out)


def _section_marks_not_applicable(section: str) -> bool:
    return bool(re.search(r"^\s*-\s*\[[xX]\]\s*(不适用|N/?A)\b", section, re.MULTILINE | re.IGNORECASE))


def _section_checked_count(section: str) -> int:
    return len(re.findall(r"^\s*-\s*\[[xX]\]\s+", section, re.MULTILINE))


def _clean_field_value(raw: str) -> str:
    val = raw.strip().strip("`").strip()
    return val


def _is_placeholder_or_empty(val: str) -> bool:
    if not val:
        return True
    low = val.lower()
    if low in ("-", "—", "tbd", "todo", "xxx", "<url>", "<sha>", "<工具与模型>"):
        return True
    if val.startswith("<") and val.endswith(">"):
        return True
    return False


def _is_not_applicable_val(val: str) -> bool:
    low = val.strip().strip("`").lower()
    return low in ("不适用", "n/a", "na", "none", "无", "host-only", "无真机")


def _extract_ai_block(text: str) -> str | None:
    lines = text.splitlines()
    start: int | None = None
    for i, line in enumerate(lines):
        if AI_SECTION_RE.search(line):
            start = i
            break
    if start is None:
        return None
    out = [lines[start]]
    for line in lines[start + 1 :]:
        if re.match(r"^\s*#{1,3}\s+", line):
            break
        out.append(line)
    return "\n".join(out)


def _check_body_file_drift(
    clean_body: str,
    changed_files: list[str],
    repo_root: Path | None,
) -> list[str]:
    """Detect files cited in PR body that do not exist in repo or were not changed in diff."""
    warnings: list[str] = []
    changed_norm = {f.replace("\\", "/") for f in changed_files}
    changed_basenames = {Path(f).name for f in changed_norm}

    seen_tokens: set[str] = set()
    nonexistent: list[str] = []
    untouched_drivers: list[str] = []

    for m in BACKTICK_CODE_FILE_RE.finditer(clean_body):
        tok = m.group(1).replace("\\", "/")
        if tok in seen_tokens:
            continue
        seen_tokens.add(tok)

        if tok in STANDARD_CONTEXT_FILES or Path(tok).name in {Path(p).name for p in STANDARD_CONTEXT_FILES}:
            continue
        if tok in changed_norm or Path(tok).name in changed_basenames:
            continue

        if repo_root is not None:
            if "/" in tok:
                exists = (repo_root / tok).exists()
            else:
                # Bare Opd2515*.cpp/c/h/mm filename
                exists = any((repo_root / "board/opd2515/package").rglob(tok))
            if not exists:
                nonexistent.append(tok)
                continue

        # Only warn on untouched driver files if explicitly listed as a bullet item in Changes/Design section
        # (avoid false positives when merely referencing another file for context).
        if tok.startswith("Opd2515"):
            bullet_re = re.compile(
                r"^\s*[-*]\s+(?:\*\*[^*]+\*\*\s*[:：]?\s*)?`" + re.escape(tok) + r"`",
                re.MULTILINE,
            )
            if bullet_re.search(clean_body):
                untouched_drivers.append(tok)

    if nonexistent:
        listed = ", ".join(f"`{p}`" for p in nonexistent[:6])
        warnings.append(
            f"PR 正文提及了仓库中不存在的文件路径（可能存在正文与实际 diff 不一致）：{listed}"
        )
    if untouched_drivers:
        listed = ", ".join(f"`{p}`" for p in untouched_drivers[:6])
        warnings.append(
            f"PR 正文改动条目中列出了本次 diff 未修改的驱动文件：{listed}（请核对描述准确性）"
        )
    return warnings


def evaluate_pr_policy(
    title: str,
    body: str,
    changed_files: list[str],
    labels: list[str] | None = None,
    repo_root: Path | None = None,
    is_draft: bool = False,
) -> dict[str, Any]:
    """Evaluate PR metadata against OPD2515 contribution & quality policy."""
    errors: list[str] = []
    warnings: list[str] = []
    triggered_gates: list[str] = []

    labels_set = set(labels or [])
    norm_files = [f.replace("\\", "/") for f in changed_files]
    clean_body = _strip_comments_and_fences(body or "")

    # 1. PR Title format (Warning only)
    if not CONVENTIONAL_TITLE_RE.match((title or "").strip()):
        warnings.append(
            "PR 标题建议采用 Conventional Commits 格式，例如 `fix(wifi): ...`、`feat(display): ...`、`docs(guide): ...`。"
        )

    # 2. Verification Level (Required, exactly one)
    checked_levels = [m.group(2) for m in VERIFY_CHECKBOX_RE.finditer(clean_body)]
    verify_level: str | None = None
    if len(checked_levels) == 0:
        errors.append(
            "未勾选验证级别：请套用官方 PR 模板（`.github/PULL_REQUEST_TEMPLATE.md`），"
            "从 `docs-only` / `host-only` / `partial-hw` / `full-hw` 中如实勾选一项。"
        )
    elif len(checked_levels) > 1:
        errors.append(
            f"验证级别勾选了多项（{', '.join(f'`{x}`' for x in checked_levels)}），请仅勾选实际完成的最高一项。"
        )
    else:
        verify_level = checked_levels[0]

    has_non_docs = any(not _is_docs_only_file(f) for f in norm_files) if norm_files else False
    if verify_level == "docs-only" and has_non_docs:
        errors.append("本次改动包含代码/脚本/配置，不能勾选 `docs-only`，请改选 `host-only` / `partial-hw` / `full-hw`。")

    # 3. Fixes/Closes #N consistency with verification level
    closing_hits = CLOSING_ISSUE_RE.findall(clean_body)
    if closing_hits:
        refs_str = ", ".join(f"`{kw} #{num}`" for kw, num in closing_hits[:4])
        if verify_level in ("docs-only", "host-only"):
            errors.append(
                f"当前验证级别为 `{verify_level}`（未真机确认根因消除），禁止使用 {refs_str} 自动关闭 Issue，请改为 `Refs #编号`。"
            )
        elif verify_level == "partial-hw":
            warnings.append(
                f"当前验证级别为 `partial-hw` 但使用了 {refs_str}；若仅为防御性缓解或部分验证，建议改为 `Refs #编号`。"
            )

    # 4. Baseline Commit SHA (Required when non-docs-only)
    if verify_level != "docs-only" and (has_non_docs or not norm_files):
        baseline_matches = [m.group(1) for m in BASELINE_LINE_RE.finditer(clean_body)]
        baseline_ok = any(
            not _is_placeholder_or_empty(_clean_field_value(v)) and BASELINE_VALUE_RE.search(v)
            for v in baseline_matches
        )
        if not baseline_ok:
            errors.append(
                "未填写「验证基于的基线 Commit SHA」（请注明 7+ 位 Commit SHA 或 release tag，如 `596ec68` 或 `v0.5.1`）。"
            )

    # 5. Mandatory Checklist presence
    checklist_sec = _extract_section(clean_body, CHECKLIST_HEADER_RE)
    if checklist_sec is None:
        errors.append(
            "缺少「提交前强制检查 / Mandatory Checklist」区块：请完整套用 `.github/PULL_REQUEST_TEMPLATE.md`。"
        )
    elif _section_checked_count(checklist_sec) < 3:
        warnings.append(
            "「提交前强制检查 / Mandatory Checklist」勾选数量较少，请确认已逐项自检安全红线与单 PR 单职责。"
        )

    # 6. AI-Assisted Disclosure (Mandatory for ALL PRs)
    ai_block = _extract_ai_block(clean_body)
    if ai_block is None:
        errors.append(
            "缺少强制「AI 辅助声明 / AI-Assisted Disclosure」：请注明是否使用 AI 编程助手；"
            "若使用，必须注明工具与具体模型名称（如 `Claude Code (Claude Opus 4.6)`、`Codex (GPT-5.4)`）。"
        )
    else:
        if any(p.search(ai_block) for p in AI_PLACEHOLDER_PATTERNS):
            errors.append(
                "「AI 辅助声明」仍保留默认模板占位符（如 `否 / 是` 或 `<工具与模型>`），请如实填写具体选项与模型名称。"
            )
        else:
            is_no = bool(AI_USED_NO_RE.search(ai_block)) and not bool(AI_USED_YES_RE.search(ai_block))
            if not is_no:
                # Must specify a concrete tool/model name
                model_hits = [_clean_field_value(m.group(1)) for m in AI_MODEL_LINE_RE.finditer(ai_block)]
                # Also allow inline statement on the AI disclosure line when not using the sub-bullet
                has_concrete_model = any(
                    not _is_placeholder_or_empty(v) and not _is_not_applicable_val(v) and len(v) >= 3
                    for v in model_hits
                )
                if not has_concrete_model:
                    # Check if a known tool/model pattern appears in ai_block outside the example text
                    stripped_examples = re.sub(r"（例如[：:][^）]*）|\(e\.g\.[^)]*\)", "", ai_block)
                    if re.search(
                        r"\b(claude|gpt-|codex|gemini|antigravity|cursor|copilot|opencode|deepseek|qwen|o[134]-|sonnet|opus)\b",
                        stripped_examples,
                        re.IGNORECASE,
                    ):
                        has_concrete_model = True
                if not has_concrete_model:
                    errors.append(
                        "「AI 辅助声明」已声明使用 AI（或未明确填「否」），但未注明具体工具与模型名称。"
                    )

    # 7. Conditional Gate C: Firmware-sensitive subsystems (CONTRIBUTING.md §5.4)
    fw_hits = [f for f in norm_files if any(p.search(f) for p in FIRMWARE_SENSITIVE_PATTERNS)]
    if fw_hits and verify_level != "docs-only":
        triggered_gates.append("Gate C (ColorOS 固件/高通子系统)")
        gate_c_sec = _extract_section(clean_body, re.compile(r"###\s*C\.", re.IGNORECASE))
        if gate_c_sec is None:
            errors.append(
                f"本 PR 触及固件敏感路径（如 `{fw_hits[0]}`），缺少「专项质量门禁 ### C.（跨 ColorOS 固件版本 / 高通子系统）」区块。"
            )
        elif _section_marks_not_applicable(gate_c_sec):
            errors.append(
                f"本 PR 触及固件敏感路径（如 `{fw_hits[0]}`），专项门禁 C 不可勾选「不适用」；请说明对主基线 `.310` 的兼容性与单测覆盖情况。"
            )

        # ColorOS version & A/B slot required for hw-verified firmware PRs
        coloros_vals = [_clean_field_value(m.group(1)) for m in COLOROS_LINE_RE.finditer(clean_body)]
        slot_vals = [_clean_field_value(m.group(1)) for m in SLOT_LINE_RE.finditer(clean_body)]
        if verify_level in ("partial-hw", "full-hw", None):
            has_coloros = any(
                not _is_placeholder_or_empty(v) and not _is_not_applicable_val(v) for v in coloros_vals
            )
            has_slot = any(
                not _is_placeholder_or_empty(v) and not _is_not_applicable_val(v) for v in slot_vals
            )
            if not has_coloros:
                errors.append(
                    "触及固件敏感子系统且包含真机验证时，必须在验证环境信息中填写「原厂 ColorOS 固件版本」（如 `OPD2515_16.0.8.310(CN01)` / `OPD2515_16.0.10.500(CN01)`）。"
                )
            if not has_slot:
                errors.append(
                    "触及固件敏感子系统且包含真机验证时，必须在验证环境信息中填写「Android A/B 槽位与 macOS 启动方式」（如 `Android _a` + `ESP active` / `RAM boot`）。"
                )

    # 8. Conditional Gate B: macOS UI / Touch / Keyboard / Lock Screen (CONTRIBUTING.md §5.3)
    gui_hits = [f for f in norm_files if any(p.search(f) for p in GUI_SENSITIVE_PATTERNS)]
    if gui_hits and verify_level != "docs-only":
        triggered_gates.append("Gate B (macOS UI / 触控 / 锁屏)")
        gate_b_sec = _extract_section(clean_body, re.compile(r"###\s*B\.", re.IGNORECASE))
        if gate_b_sec is None:
            errors.append(
                f"本 PR 触及 UI/触控/锁屏路径（如 `{gui_hits[0]}`），缺少「专项质量门禁 ### B.（opd2515-pad-gui）」区块。"
            )
        elif _section_marks_not_applicable(gate_b_sec):
            # Only error if Swift/ObjC UI files under tools/tablet/ are modified and hw verified
            ui_app_hits = [f for f in gui_hits if f.startswith("tools/tablet/")]
            if ui_app_hits and verify_level in ("partial-hw", "full-hw"):
                errors.append(
                    f"本 PR 修改了桌面套件 UI/服务（如 `{ui_app_hits[0]}`），专项门禁 B 不可勾选「不适用」。"
                )
            else:
                warnings.append(
                    f"本 PR 触及 `{gui_hits[0]}` 但专项门禁 B 勾选了「不适用」，请审稿人确认无需 GUI Act vs Assert 验收。"
                )

    # 9. Conditional Gate A: Performance / Power / Sleep / SSR / Stability RCA (CONTRIBUTING.md §5.2)
    rca_file_hits = [f for f in norm_files if any(p.search(f) for p in RCA_FILE_PATTERNS)]
    rca_title_hit = bool(RCA_TITLE_RE.search(title or ""))
    if (rca_file_hits or rca_title_hit) and verify_level != "docs-only":
        triggered_gates.append("Gate A (性能/功耗/睡眠/稳定性 RCA)")
        gate_a_sec = _extract_section(clean_body, re.compile(r"###\s*A\.", re.IGNORECASE))
        if gate_a_sec is None:
            errors.append(
                "本 PR 涉及性能/功耗/睡眠/稳定性改动，缺少「专项质量门禁 ### A.（opd2515-rca）」区块。"
            )
        elif _section_marks_not_applicable(gate_a_sec) and rca_file_hits:
            warnings.append(
                f"本 PR 修改了功耗/睡眠/基准路径（如 `{rca_file_hits[0]}`），但专项门禁 A 勾选了「不适用」，请确认是否需要 E2/E3 闭合实证。"
            )

    # 10. 7-Fork coordination check
    touches_setup_build = "scripts/setup_build.sh" in norm_files
    fork_pr_urls = FORK_PR_RE.findall(clean_body)
    if touches_setup_build or fork_pr_urls:
        triggered_gates.append("7-Fork 协同")
        has_commit_sync_note = bool(re.search(r"(UNIXNU_COMMIT|GBL_COMMIT|setup_build\.sh)", clean_body))
        if touches_setup_build and not fork_pr_urls and not re.search(r"GuangYiDing/", clean_body):
            warnings.append(
                "本 PR 修改了 `scripts/setup_build.sh`，建议在正文注明对应 `GuangYiDing/*` Fork 仓的 PR 链接或 commit 说明。"
            )
        if fork_pr_urls and not has_commit_sync_note:
            warnings.append(
                "正文引用了独立 Fork 仓 PR，请在模板 7-Fork 协同栏注明 `scripts/setup_build.sh` 中 `UNIXNU_COMMIT`/`GBL_COMMIT` 的同步状态。"
            )

    # 11. Body vs Diff file drift check (Warning)
    warnings.extend(_check_body_file_drift(clean_body, norm_files, repo_root))

    exempted = EXEMPT_LABEL in labels_set
    if exempted and errors:
        for e in errors:
            warnings.append(f"[Exempted via `{EXEMPT_LABEL}`] {e}")
        errors = []

    ok = len(errors) == 0
    return {
        "ok": ok,
        "exempted": exempted,
        "is_draft": is_draft,
        "verify_level": verify_level,
        "triggered_gates": triggered_gates,
        "errors": errors,
        "warnings": warnings,
        "changed_count": len(norm_files),
    }


def render_markdown(result: dict[str, Any], pr_number: int | None = None) -> str:
    """Render idempotent Markdown summary suitable for PR comment and GITHUB_STEP_SUMMARY."""
    ok = result["ok"]
    exempted = result["exempted"]
    errors: list[str] = result["errors"]
    warnings: list[str] = result["warnings"]
    gates: list[str] = result["triggered_gates"]
    verify_level = result.get("verify_level") or "未勾选"

    if ok and exempted:
        badge = f"PASS（已由维护者通过 `{EXEMPT_LABEL}` 豁免）"
    elif ok:
        badge = "PASS"
    else:
        badge = "ACTION REQUIRED（未通过规范门禁）"

    lines = [
        COMMENT_MARKER,
        f"### PR 规范与模板自动门禁：**{badge}**",
        "",
        f"- 申报验证级别：`{verify_level}` | 改动文件数：`{result['changed_count']}`",
    ]
    if gates:
        lines.append(f"- 命中的专项门禁：{', '.join(f'`{g}`' for g in gates)}")

    if errors:
        lines.extend(["", "#### 需要补齐的阻塞项（修完后编辑本 PR 正文即可自动重检）"])
        for err in errors:
            lines.append(f"- [FAIL] {err}")
        lines.extend(
            [
                "",
                "> 请对照 [`.github/PULL_REQUEST_TEMPLATE.md`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/blob/main/.github/PULL_REQUEST_TEMPLATE.md) 与 "
                "[`CONTRIBUTING.md`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/blob/main/CONTRIBUTING.md) 补齐上述条目。编辑 PR 描述后本检查会在数秒内自动重跑，"
                "无需重新推送 commit。",
            ]
        )

    if warnings:
        lines.extend(["", "#### 提醒与人工复核关注点（非阻塞）"])
        for w in warnings:
            lines.append(f"- [WARN] {w}")

    if ok and not warnings:
        lines.extend(["", "所有模板必填项、AI 辅助披露与条件门禁检查均已通过。"])

    return "\n".join(lines) + "\n"


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 PR policy and template checker")
    ap.add_argument("--meta", type=Path, help="JSON file with PR metadata {title, body, labels, draft, number}")
    ap.add_argument("--files", type=Path, help="JSON file with list of changed file paths or GitHub files objects")
    ap.add_argument("--pr-json", type=Path, help="Combined JSON from `gh pr view --json number,title,body,files,labels,isDraft`")
    ap.add_argument("--repo", type=Path, default=None, help="Optional repo root (trusted base branch) for path existence checks")
    ap.add_argument("--json-out", type=Path, default=None, help="Write JSON result to file")
    ap.add_argument("--comment-out", type=Path, default=None, help="Write Markdown comment to file")
    ap.add_argument("--markdown", action="store_true", help="Print Markdown summary to stdout")
    args = ap.parse_args()

    title = ""
    body = ""
    labels: list[str] = []
    changed_files: list[str] = []
    is_draft = False
    pr_number: int | None = None

    if args.pr_json is not None:
        data = json.loads(args.pr_json.read_text(encoding="utf-8"))
        title = data.get("title") or ""
        body = data.get("body") or ""
        pr_number = data.get("number")
        is_draft = bool(data.get("isDraft") or data.get("draft"))
        raw_labels = data.get("labels") or []
        labels = [l["name"] if isinstance(l, dict) else str(l) for l in raw_labels]
        raw_files = data.get("files") or []
        changed_files = [
            (f.get("path") or f.get("filename") or "") if isinstance(f, dict) else str(f)
            for f in raw_files
        ]
    elif args.meta is not None:
        meta = json.loads(args.meta.read_text(encoding="utf-8"))
        title = meta.get("title") or ""
        body = meta.get("body") or ""
        pr_number = meta.get("number")
        is_draft = bool(meta.get("draft") or meta.get("isDraft"))
        raw_labels = meta.get("labels") or []
        labels = [l["name"] if isinstance(l, dict) else str(l) for l in raw_labels]
        if args.files is not None:
            raw_files = json.loads(args.files.read_text(encoding="utf-8"))
            changed_files = [
                (f.get("filename") or f.get("path") or "") if isinstance(f, dict) else str(f)
                for f in raw_files
            ]
    else:
        print("ERROR: provide either --pr-json or --meta", file=sys.stderr)
        return 2

    changed_files = [f for f in changed_files if f]
    result = evaluate_pr_policy(
        title=title,
        body=body,
        changed_files=changed_files,
        labels=labels,
        repo_root=args.repo,
        is_draft=is_draft,
    )
    md = render_markdown(result, pr_number=pr_number)

    if args.json_out is not None:
        args.json_out.write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    if args.comment_out is not None:
        args.comment_out.write_text(md, encoding="utf-8")

    if args.markdown:
        print(md, end="")
    else:
        print(json.dumps(result, indent=2, ensure_ascii=False))

    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
