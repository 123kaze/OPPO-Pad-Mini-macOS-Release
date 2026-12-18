## 变更摘要与根因 / Summary & Root Cause

<!--
  请简明说明：
  1. 这个 PR 解决什么问题？根因是什么？
  2. 为什么采用当前方案，而不是其他方案？
  3. 关联 Issue 时请严格区分：
     - 仅在【真机复现并证实根因消除】后使用 `Fixes #编号`（或 `Closes #编号`）
     - 若仅为主机单测验证、防御性缓解或部分修复，请使用 `Refs #编号`
-->

- 关联 Issue：`Refs #`（如已真机确认彻底修复，请改为 `Fixes #`）
- 变更动机与根因：
- 核心改动：

## 变更范围 / Scope

<!-- 请保持“单 PR 单职责”，避免把无关重构或临时诊断日志混入核心修复 -->

- [ ] 内核驱动 / 板级配置（`board/opd2515/`）
- [ ] 内核补丁（仅限 `board/opd2515/patches/xnu/` 或 `efisp/`）
- [ ] 随行套件 / 工具（`tools/tablet/`、`scripts/`）
- [ ] 主机单测（`tests/`）
- [ ] 文档（`README*`、`docs/`）
- [ ] 其他（请说明）：

> **涉及 6 个独立 Fork 仓时必填**（`UniXNU`、`DarwinBoot`、`RamBlock`、`ArmSmmu4K`、`XnuPrelink`、`AdrenoMetal`）：
> 对应 Fork 仓的 PR 链接（请勿在主仓新增旧式子模块 `.patch` 目录）：`无 / <URL>`
> 是否已同步 `scripts/setup_build.sh` 中的 `UNIXNU_COMMIT`：`是 / 否 / 不适用`

## 验证级别与实证 / Verification

<!-- 请如实勾选实际完成的最高验证级别；未做真机测试请直说，不会因此被直接拒绝 -->

- [ ] `docs-only` — 仅文档改动，无代码/脚本变更
- [ ] `host-only` — 仅运行了主机端静态检查与同源单测（未上真机）
- [ ] `partial-hw` — 已在 OPD2515 真机部分验证（例如基于旧 commit、仅测了部分场景，或未做长时回归）
- [ ] `full-hw` — 已基于最新 `main` 纯净镜像在 OPD2515 真机完成复现修复与回归验证

**验证环境信息（如实填写）：**

- 验证基于的基线 Commit SHA：
- 是否包含 **本 PR 之外的临时补丁 / 诊断日志**（如有请说明）：
- 实际运行的命令与结果（例如 `python3 scripts/preflight_audit.py --public --gate-c-only`）：

```text
# 粘贴关键命令与 SUMMARY 输出
```

**Before vs After 证据：**

- 修复前（Fail-before-Fix 单测失败 / 复现日志 / 异常现象）：
- 修复后（外部权威向量通过 / 脱敏 `collect_logs.py` 或 `SUMMARY.md` 摘要）：
- 已知未覆盖场景 / 局限性：

## 提交前检查 / Checklist

- [ ] **单 PR 单职责**：仅包含与本任务直接相关的最小改动，无无关格式化或调试残留
- [ ] **无专有/敏感文件**：未提交 `capture/`、`inputs/`、`work/`、`out/`、Apple IPSW/KDK、本机 vendor 固件、`.ko`/`.mbn`/`.bin` 或个人隐私日志
- [ ] **遵守硬件安全红线**：未引入 `S2CR[0] = 0x10000`、`__attribute__((weak))`（内核驱动）、`fastboot flash/erase/format` 底层分区命令或 `adb reboot bootloader`
- [ ] **测试非自证**（如新增逻辑/协议/加密修复）：测试向量来自独立/权威来源（RFC、IEEE、AOSP、原厂抓包等），且能复现修复前的缺陷
- [ ] **AI 辅助声明 / AI-Assisted Disclosure**：本 PR 是否使用 AI 编程助手生成或修改代码？
  - 是否使用：`否 / 是（我已逐行审阅并按上述级别独立验证）`
  - 若使用，请注明工具与**具体模型名称**（例如：`Claude Code (Claude Opus 4.6)`、`Codex (GPT-5.4)`、`Cursor (Gemini 3.1 Pro)` 等）：`不适用 / <工具与模型>`
