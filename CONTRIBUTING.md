# 贡献指南 / Contributing Guide

感谢为 **OPPO Pad Mini (OPD2515) 原生 macOS 移植项目** 贡献代码、测试与文档！
由于本项目直接涉及内核驱动、底层硬件寄存器与启动引导，为避免引入变砖风险或隐蔽回归，所有 PR 均遵循以下质量与安全规范。

---

## 一、提交 PR 前的基本原则

1. **先搜后提**：提交前请先检索现有 Issues 与 PRs，避免重复工作；涉及架构调整或跨子系统的大改动，请先开 Issue 讨论方案。
2. **单 PR 单职责**：一个 PR 只解决一个明确问题。请勿把无关重构、顺手格式化或仅用于排障的临时诊断日志混入核心修复。
3. **如实申报验证状态**：我们非常欢迎**尚未完成真机验证、但根因清晰且附带权威单测**的 PR。请务必在 PR 模板中如实填写基线 commit、验证级别以及是否包含 PR 外补丁，**切勿**将仅跑过单测或仅在旧版本试跑过的改动标为 `full-hw`。
4. **严格区分 `Fixes` 与 `Refs`**：
   - 仅当你在 OPD2515 真机上复现了原问题、并在修复后证实根因消除时，使用 `Fixes #编号`（自动关闭 Issue）。
   - 若仅为防御性缓解、故障恢复增强或部分修复，请使用 `Refs #编号` 并说明剩余未解决部分。
5. **AI 辅助代码政策**：允许使用 AI 编程助手协助编写代码与测试，但必须在 PR 中如实说明**所使用的工具与具体模型名称**（例如 `Claude Code (Claude Opus 4.6)`、`Codex (GPT-5.4)` 等）。**提交者本人**对每一行提交的代码负责——请勿提交未经阅读、未经编译或凭空臆测寄存器/协议位域的改动。

---

## 二、安全与版权红线（强制）

以下内容会被 CI 自动拦截或由维护者直接拒绝：

- **禁止提交任何专有/敏感文件**：`capture/`、`inputs/`、`work/`、`out/`、Apple IPSW/SDK/KDK、本机提取的 vendor 固件（`.mbn` / `.bin` / `.dtb` / `.ko` / `.elf`）、未脱敏的诊断日志、个人凭据或 `local.toml` / `unixnu.local.toml`。
- **禁止引入破坏性刷盘命令**：脚本与文档中不得引导或执行对 `boot_a`/`boot_b`/`abl_*`/`xbl_*`/`efisp`/`persist`/`userdata` 的 `fastboot flash` / `erase` / `format`；联机试跑只允许纯内存 `fastboot boot`，且仅支持 **GBL Fastboot**（`product=canoe`），严禁使用 `adb reboot bootloader`。
- **禁止触碰已证实的硬件禁区**：
  - 严禁向 `apps-smmu@15000000` 写入 `S2CR[0] = 0x10000`（`TYPE=BYPASS` 会导致 SoC 立即复位）；
  - 严禁在 `arm64e.kernel` 驱动中使用 `__attribute__((weak))`（改用 `visibility("hidden")` 静态解析，避免 `XnuPrelink` chained-fixup 失败）；
  - 严禁擅自移除低位保留区（`0xD4800000`、`0xFC800000`）或触碰 UEFI 遗留 UTRL 区域（`0xd48d9000`）。

---

## 三、跨仓库协作约定（7 个独立 Fork）

本仓库仅保留 `board/opd2515/patches/xnu/` 补丁目录。以下 7 个仓库均在 `GuangYiDing/*` 下独立维护，统一使用 **`opd2515`** 分支：

- `GuangYiDing/UniXNU`
- `GuangYiDing/DarwinBoot`
- `GuangYiDing/RamBlock`
- `GuangYiDing/ArmSmmu4K`
- `GuangYiDing/XnuPrelink`
- `GuangYiDing/AdrenoMetal`
- `GuangYiDing/gbl_root_canoe`

**流程**：请勿在本仓库新建 `board/opd2515/patches/{unixnu,darwinboot,ramblock,armsmmu4k,xnuprelink,adrenometal,efisp}/` 目录。请直接向对应 Fork 仓的 `opd2515` 分支提 PR，并在本仓库的 PR 描述中附上链接；合入后同步更新 `scripts/setup_build.sh` 中的 `UNIXNU_COMMIT` 或 `GBL_COMMIT`。

---

## 四、本地验证与“真修复”标准

### 1. 主机端静态与同源单测（所有代码 PR 必备）

在提交前，请在 Apple Silicon / Intel Mac 上运行公开安全检查与 Gate C 同源主机单测（使用 `-Wall -Wextra -Werror -fsanitize=address,undefined` 直接编译生产源码）：

```bash
# 1) 卫生与红线检查（对比 origin/main）
python3 scripts/check_pr_hygiene.py --base origin/main --head HEAD

# 2) Gate C 同源主机单测（无需私有 capture/ 或 inputs/）
python3 scripts/preflight_audit.py --public --gate-c-only --no-cache
```

> **测试非自证原则**：协议、算法、加密或状态机修复必须附带 **Fail-before-Fix** 回归测试，且预期向量必须来自独立权威来源（RFC、IEEE 802.11、AOSP 等），不要用修改后代码自己的输出当作预期值。请同时覆盖边界与异常输入（如越界、回绕、全 `0xFF` 读回、篡改校验值）。

### 2. 完整内核构建与实机验证（如你具备 OPD2515 硬件）

- 如已按 `scripts/setup_build.sh` 配置完整本地环境，可运行：
  ```bash
  bash scripts/build_and_audit.sh
  ```
- 真机试跑请**仅使用内存临时启动**（`bash scripts/boot_macos.sh` 或 `fastboot boot <img_path>`），并通过 `python3 scripts/collect_logs.py` 或 `OPDTouchControl` 导出**自动脱敏**的 `SUMMARY.md` 贴入 PR 作为 Before/After 证据。
- 若你暂时没有复现条件（如特定路由器或长时偶发故障），维护者会在审阅通过后协助复测或标记 `needs-reporter-verify` 请原 Issue 报告人回测。

---

## 五、PR 审阅与 CI 流程说明

1. **L0 模板与红线**：填写完整的 PR 模板，保持小而聚焦的 diff。
2. **L1 公开云端 CI（GitHub Actions）**：
   - `hygiene`（`ubuntu-latest`）：自动运行 `scripts/check_pr_hygiene.py`（禁止文件、红线模式、大小限制、Python/Shell 语法）。
   - `gate-c`（标准 `macos-latest`，仅在改动代码/测试/脚本时触发）：自动运行 `scripts/preflight_audit.py --public --gate-c-only --no-cache`。
   - 首次贡献者的工作流需等待维护者审批后触发，以防止资源滥用。
3. **L2/L3 维护者全量审计与实机回归**：出于安全原因，公开 PR **不会**自动在连接真机或含专有固件的机器上执行。维护者审阅 diff 后，会在本地受控环境执行完整 Gate A–D 审计与 0 按键内存启动回归测试（多个并发 PR 可能在集成分支合批验证），并在 PR 评论区贴出带 Commit SHA 与镜像 SHA-256 的验证报告。

---

## 六、常用 PR 验证标签

| 标签 | 含义 |
| :--- | :--- |
| `verified:docs-only` | 仅文档改动 |
| `verified:host-only` | 仅通过主机端检查与 Gate C 单测 |
| `verified:partial-hw` | 已做部分真机验证，仍需补齐场景或在最新 `main` 复测 |
| `verified:full-hw` | 已基于最新 `main` 纯净镜像完成真机复现修复与回归 |
| `verified:reporter` | 已由原 Issue 报告人使用测试镜像实测确认修复 |
| `needs-reporter-verify` | 等待原 Issue 报告人协助回测确认 |
| `needs-hw-verify` | 待维护者或社区在 OPD2515 真机上验证 |
| `safe-to-test` | 维护者已初审 diff，可在本地受控环境编译/上机测试 |
