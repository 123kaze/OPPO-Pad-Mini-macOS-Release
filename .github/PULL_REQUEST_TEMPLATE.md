## 变更摘要与根因 / Summary & Root Cause

<!--
  所有 PR 均必须遵守 AGENTS.md、CONTRIBUTING.md、docs/LESSONS_LEARNED.md 及对应 .agents/skills/ 工作流。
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
- [ ] 内核补丁（仅限 `board/opd2515/patches/xnu/`）
- [ ] 随行套件 / 工具（`tools/tablet/`、`scripts/`）
- [ ] 主机单测（`tests/`）
- [ ] 文档 / 工作流（`README*`、`docs/`、`.agents/`）
- [ ] 其他（请说明）：

> **涉及 7 个独立 Fork 仓时必填**（`UniXNU`、`DarwinBoot`、`RamBlock`、`ArmSmmu4K`、`XnuPrelink`、`AdrenoMetal`、`gbl_root_canoe`）：
> 对应 Fork 仓的 PR 链接（请勿在主仓新增旧式子模块 `.patch` 目录）：`无 / <URL>`
> 是否已同步 `scripts/setup_build.sh` 中的 `UNIXNU_COMMIT` / `GBL_COMMIT`：`是 / 否 / 不适用`

## 验证级别与实证 / Verification

<!-- 请如实勾选实际完成的最高验证级别；未做真机测试请直说，不会因此被直接拒绝 -->

- [ ] `docs-only` — 仅文档改动，无代码/脚本变更
- [ ] `host-only` — 仅运行了主机端静态检查与同源单测（未上真机）
- [ ] `partial-hw` — 已在 OPD2515 真机部分验证（例如基于旧 commit、仅测了部分场景，或未做长时回归）
- [ ] `full-hw` — 已基于最新 `main` 纯净镜像在 OPD2515 真机完成复现修复与回归验证

**验证环境信息（如实填写）：**

- 验证基于的基线 Commit SHA：
- 原厂 ColorOS 固件版本（如 `OPD2515_16.0.8.310(CN01)` / `OPD2515_16.0.10.500(CN01)` / 不适用）：
- Android A/B 槽位与 macOS 启动方式（如 `Android _a` + `ESP active` / `next` / `RAM boot`，可用 `adb shell getprop ro.boot.slot_suffix` 查看）：
- 是否包含 **本 PR 之外的临时补丁 / 临时 `.pins` 修改 / 诊断日志**（如有请说明）：
- 实际运行的命令与结果（例如 `check_pr_hygiene.py`、`preflight_audit.py --public --gate-c-only`、`dev_cycle.sh --probe ...`）：

```text
# 粘贴关键命令与 SUMMARY 输出（确保已脱敏）
```

**Before vs After 证据：**

- 修复前（Fail-before-Fix 单测失败 / 复现日志 / 异常现象）：
- 修复后（外部权威向量通过 / 脱敏 `collect_logs.py` `SUMMARY.md` 或探针摘要）：
- 已知未覆盖场景 / 局限性：

## 专项质量门禁（命中对应类别时必填）

### A. 性能 / 发热 / 功耗 / 掉帧 / 掉线 / 稳定性 PR（遵循 `.agents/skills/opd2515-rca/SKILL.md`）
- [ ] 不适用
- [ ] 根因证据等级达到 **E2（`≥80%` 会计闭合 + `file:line`）** 或 **E3（同前置条件单变量 A/B 实证）**，无 E0/E1 伪装根因
- [ ] 已核对所引用派生指标的源码定义，且对比运行前置状态一致（`daily_workload.py diff --strict` / `bench_stage7.sh --diff` / `bench_low_fps.py`）
- [ ] 已完成独立 Skeptic 四门禁核验（或已附 `profile-kernel` UUID 匹配符号化摘要）

### B. macOS UI / 触控 / 虚拟键盘 / 锁屏 PR（遵循 `.agents/skills/opd2515-pad-gui/SKILL.md`）
- [ ] 不适用
- [ ] 严格遵守 **Act vs Assert 分离**（真实物理/系统入口触发动作，未用后门驱动；未使用主观 `0–10` 自评分）
- [ ] 真机验收覆盖多宿主控件（如适用）并确认视觉留证、`pid_drift == {}`、`new_ips == 0`、`smmu_err == 0` 及 `touch_mode` 未被篡改

### C. 跨 ColorOS 固件版本 / 高通子系统 / `.pins` 相关 PR（Wi-Fi、蓝牙、GPU、VPU、ADSP、引导/槽位、构建校验）
- [ ] 不适用
- [ ] 确认未破坏主实机基线 **`OPD2515_16.0.8.310(CN01)`** 默认路径（跨版本兼容优先采用运行时回包自协商/有界 fallback，而非未经 `.310` 实测直接切换默认行为）
- [ ] 已在 Gate C 同源单测中同时覆盖基线（`.310`）与目标固件版本（如 `.500`）的真实状态/回包向量；如新增 `.pins` 候选，维持精确 `(sha256, size)` 配对并注明来源版本
- [ ] 已在上方如实申报 ColorOS 完整版本、Android A/B 槽位与 macOS 启动槽位，并说明是否已在最新 `main` 基线复测

## 提交前强制检查 / Mandatory Checklist

- [ ] **已阅读并遵守项目公开工作流**：已对照 `AGENTS.md`、`CONTRIBUTING.md`、`docs/LESSONS_LEARNED.md` 与 `docs/HARDWARE_REFERENCE.md` 自检
- [ ] **单 PR 单职责**：仅包含与本任务直接相关的最小改动，无无关格式化或调试残留
- [ ] **无专有/敏感文件或隐私信息**：未提交 `capture/`、`inputs/`、`work/`、`out/`、Apple IPSW/KDK、vendor 固件、`.ko`/`.mbn`/`.bin`、局域网 IP、本机个人路径或未脱敏日志
- [ ] **遵守硬件与内核安全红线**：未引入 `S2CR[0] = 0x10000`、`__attribute__((weak))`（内核驱动）、`>16 KB` 内核静态固件、`boot-args >= 1020 B`、`CTL_HW` 动态 `sysctl`、`fastboot flash/erase/format` 底层分区命令或 `adb reboot bootloader`
- [ ] **测试非自证**（如新增逻辑/协议/加密修复）：测试向量来自独立/权威来源（RFC、IEEE、AOSP、原厂抓包等），且能复现修复前的缺陷（`Red → Green`）
- [ ] **AI 辅助声明 / AI-Assisted Disclosure**：本 PR 是否使用 AI 编程助手生成或修改代码？
  - 是否使用：`否 / 是（AI 已遵循 AGENTS.md 与 .agents/skills/，我已逐行审阅并按上述级别独立验证）`
  - 若使用，请注明工具与**具体模型名称**（例如：`Claude Code (Claude Opus 4.6)`、`Codex (GPT-5.4)`、`Cursor (Gemini 3.1 Pro)` 等）：`不适用 / <工具与模型>`
