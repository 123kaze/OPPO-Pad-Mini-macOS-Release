# 贡献指南 / Contributing Guide

感谢为 **OPPO Pad Mini (OPD2515) 原生 macOS 移植项目** 贡献代码、测试与文档！
由于本项目直接涉及内核驱动、底层硬件寄存器、启动引导与桌面交互，为保证代码质量、避免变砖风险或隐蔽回归，**所有贡献者（包括人工编写与 AI 辅助提交的 PR）都必须遵守本指南及公开的工程工作流**。

---

## 一、贡献前必读工作流（所有 PR 强制遵守）

本仓库已全面开放核心研发规范、避坑清单、Agent Skills 与自动化测试脚本，开工前请先查阅：

| 文档 / Skill | 强制适用范围 |
| :--- | :--- |
| **[AGENTS.md](AGENTS.md)** | 全员安全红线、开发铁律（只读先行、S1→S2→S3、零静默、Hot-Toggle First）与 AI 助手操作规范 |
| **[docs/DEV_WORKFLOW.md](docs/DEV_WORKFLOW.md)** | 本地门禁、0 按键真机迭代、GUI/RCA 测试命令与离线缓存工具矩阵 |
| **[docs/HARDWARE_REFERENCE.md](docs/HARDWARE_REFERENCE.md)** | SM8845P SMMU 禁区、核心外设物理地址、串口/重启原语与本地 `capture/` 布局 |
| **[docs/LESSONS_LEARNED.md](docs/LESSONS_LEARNED.md)** | 跨子系统高代价技术踩坑与防重犯清单（`L-01`–`L-20`） |
| **[.agents/skills/opd2515-rca/SKILL.md](.agents/skills/opd2515-rca/SKILL.md)** | 所有性能、发热、功耗、掉帧、掉线、稳定性类 PR 必须遵守的 **E0–E3 证据门禁 + Skeptic 审稿** |
| **[.agents/skills/opd2515-pad-gui/SKILL.md](.agents/skills/opd2515-pad-gui/SKILL.md)** | 所有 macOS UI / 触控 / 虚拟键盘 / 锁屏类 PR 必须遵守的 **Act vs Assert 验收规范** |
| **[.agents/skills/opd2515-fast-bringup/SKILL.md](.agents/skills/opd2515-fast-bringup/SKILL.md)** | 驱动 Bring-Up、0 按键探针闭环与本地 `capture/` 缓存逆向 Runbook |

---

## 二、提交 PR 的基本原则

1. **先搜后提**：提交前请先检索现有 Issues 与 PRs，避免重复工作；涉及架构调整或跨子系统的大改动，请先开 Issue 讨论方案。
2. **单 PR 单职责**：一个 PR 只解决一个明确问题。请勿把无关重构、顺手格式化或仅用于排障的临时诊断日志混入核心修复。
3. **如实申报验证状态**：我们欢迎**尚未完成真机验证、但根因清晰且附带权威单测**的 PR。请务必在 PR 模板中如实填写基线 commit、验证级别以及是否包含 PR 外补丁，**切勿**将仅跑过单测或仅在旧版本试跑过的改动标为 `full-hw`。
4. **严格区分 `Fixes` 与 `Refs`**：
   - 仅当你在 OPD2515 真机上复现了原问题、并在修复后证实根因消除时，使用 `Fixes #编号`（自动关闭 Issue）。
   - 若仅为防御性缓解、故障恢复增强或部分修复，请使用 `Refs #编号` 并说明剩余未解决部分。
5. **AI 辅助代码政策**：允许使用 AI 编程助手协助编写代码与测试，但必须让 AI 先阅读并严格遵守本仓 `AGENTS.md` 与 `.agents/skills/`，并在 PR 中如实说明**所使用的工具与具体模型名称**（例如 `Claude Code (Claude Opus 4.6)`、`Codex (GPT-5.4)` 等）。**提交者本人**对每一行提交的代码负责——请勿提交未经阅读、未经编译或凭空臆测寄存器/协议位域的改动。
6. **`docs/LESSONS_LEARNED.md` 沉淀口径**：仅当你的 PR 发现了**跨子系统可复用且经 E2/E3 实证**的隐蔽硬件/内核 ABI/Apple 框架雷区时，才按 [docs/LESSONS_LEARNED.md](docs/LESSONS_LEARNED.md) 第六节标准同步更新；普通单点代码 Bug 仅需通过 Gate C `Red → Green` 单测与 PR 说明锁死，请勿向 `LESSONS_LEARNED.md` 写入一次性排障流水账。

---

## 三、安全、硬件与版权红线（强制拦截）

以下内容会被 CI（`scripts/check_pr_hygiene.py`）自动拦截或由维护者直接拒绝：

- **禁止提交任何专有/敏感文件**：`capture/`、`inputs/`、`work/`、`out/`、Apple IPSW/SDK/KDK、本机提取的 vendor 固件（`.mbn` / `.bin` / `.dtb` / `.ko` / `.elf`）、未脱敏日志、个人凭据、局域网私网 IP 或本机个人绝对路径（`/Users/<personal>`）、`local.toml` / `unixnu.local.toml`。
- **禁止引入破坏性刷盘命令**：脚本与文档中不得引导或执行对 `boot_a`/`boot_b`/`abl_*`/`xbl_*`/`efisp`/`persist`/`userdata` 的 `fastboot flash` / `erase` / `format`；联机试跑只允许纯内存 `fastboot boot`，且仅支持 **GBL Fastboot**（`product=canoe`），严禁使用 `adb reboot bootloader`。
- **禁止触碰已证实的硬件与内核禁区**（详见 `docs/HARDWARE_REFERENCE.md` 与 `docs/LESSONS_LEARNED.md`）：
  - 严禁向 `apps-smmu@15000000` 写入 `S2CR[0] = 0x10000`（`TYPE=BYPASS` 会导致 SoC 立即复位）；
  - 严禁在 `arm64e.kernel` 驱动中使用 `__attribute__((weak))`（改用 `visibility("hidden")` 静态解析），严禁向内核 `.o` 静态嵌入 >16 KB 固件/配置 blob（`L-04`）；
  - 严禁擅自移除低位保留区（`0xD4800000`、`0xFC800000`）或触碰 UEFI 遗留 UTRL 区域（`0xd48d9000`）；
  - 严禁将 `board/opd2515/board.toml` 内核 `boot-args` 拉长至 `>= 1,020 B`（`L-18`）；
  - 严禁把动态 `sysctl` 挂载到只读 `CTL_HW`（必须挂到 `kern.*`，`L-12`）；硬件/SMMU 卸载须执行两阶段屏障（`L-20`）。

---

## 四、跨仓库协作约定（7 个独立 Fork）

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

## 五、分类 PR 质量标准（必须满足）

### 1. 所有代码/脚本 PR 必备：主机端红线与同源单测

提交前请运行公开卫生检查与 Gate C 同源主机单测（`-Wall -Wextra -Werror -fsanitize=address,undefined` 直接编译生产源码）：

```bash
# 1) 卫生、红线、语法与 boot-args 长度检查（对比 origin/main）
python3 scripts/check_pr_hygiene.py --base origin/main --head HEAD

# 2) Gate C 同源主机单测（无需私有 capture/ 或 inputs/）
python3 scripts/preflight_audit.py --public --gate-c-only --no-cache
```

- 如改动触控算法，额外运行 `bash scripts/run_touch_bench.sh`；如改动 `daily_workload*` 工具，额外运行 `python3 -m unittest tests/test_daily_workload.py`。
- **测试非自证原则**：协议、算法、加密或状态机修复必须附带 **Fail-before-Fix** 回归测试，且预期向量必须来自独立权威来源（RFC、IEEE 802.11、AOSP 等），禁止用修改后代码自己的输出当作预期值。请同时覆盖边界与异常输入（越界、回绕、全 `0xFF` 读回、篡改校验值）。

### 2. 性能 / 发热 / 功耗 / 掉帧 / 掉线 / 稳定性类 PR（`opd2515-rca` 强制标准）

必须遵循 [.agents/skills/opd2515-rca/SKILL.md](.agents/skills/opd2515-rca/SKILL.md)：
- 根因声明必须达到 **`E2`**（互斥分项合计 `≥ 80%` 会计闭合 + 精确 `file:line`）或 **`E3`**（相同前置条件下单变量 A/B 实证）；不得将 `E0` 猜测或 `E1` 相关性包装为根因；
- 引用的每个派生指标必须先核验源码计算逻辑（`L-17`）；
- 前后对比须使用 `python3 scripts/daily_workload.py diff <base> <curr> --strict`（或 `scripts/bench_stage7.sh --diff` / `scripts/bench_low_fps.py`），确保 `gpu_dcvs`/`gpu_ifpc`/`ddr_auto`/`freq_gov` 与采样窗口一致；
- 排查 `kernel_task > 15%` 须附 `daily_workload.py profile-kernel` 的 `LC_UUID` 匹配符号化与闭合率摘要；
- 改码前须完成独立的四门禁审查（Metric truth / Precondition parity / Accounting closure / Correlation vs causation）。

### 3. macOS UI / 触控 / 虚拟键盘 / 锁屏类 PR（`opd2515-pad-gui` 强制标准）

必须遵循 [.agents/skills/opd2515-pad-gui/SKILL.md](.agents/skills/opd2515-pad-gui/SKILL.md)：
- **Act vs Assert 严格分离**：驱动动作必须经真实系统/物理入口（`scripts/pad_ui.py` HID 输入、真实打开目标 App、真实点击界面），内部调试/探针命令仅限只读断言；
- **禁止主观 `0–10` 自评分**：逐项报告 `PASS / FAIL / BLOCKED` 及真实证据；
- 输入/交互类改动至少覆盖 3 类不同宿主 App（如 `TextEdit` + `Safari` + `Terminal`/`System Settings`）及受保护密码输入场景（如适用），验证视觉留证（`fb snap` 旋正 PNG）、`pid_drift == {}`、`new_ips == 0`、`smmu_err == 0` 与 `touch_mode` 未被篡改（`L-07`）；
- Bug 修复须先补修复前稳定复现失败的用例（`Red → Green`）。

### 4. 跨 ColorOS 固件版本与 A/B 槽位相关 PR（必读）

> **背景**：OPPO 不同 ColorOS 整包 / OTA 会覆盖高通子系统固件（包括 UFS `modem_a` 中的 WPSS/ADSP、`bluetooth_a`、`soccp_a`、`tz_a`，以及 `/vendor/firmware/` 中的 GPU/VPU/Wi-Fi BDF/传感器固件）。
> **当前维护策略**：
> - **主实机验证基线**：`OPD2515_16.0.8.310(CN01)`（Android `_a` 槽位）—— 维护者实机回归测试以 `.310` 为主，**任何 PR 均不得破坏 `.310` 的默认启动与运行路径**；
> - **多版本协同维护**：维护者本地已留存 **`16.0.8.310(CN01)` 与 `16.0.10.500(CN01)`** 两套原厂固件用于离线静态比对与持续维护；面向 `.500` 及其他可解锁版本的兼容 PR 遵循 **“对 `.310` 零回归 + 离线真值对照 + 同版本社区真机在最新 `main` 复测”** 闭环验收。

凡涉及以下**固件敏感子系统**的 PR，必须满足下述 4 项要求：
- **受影响范围**：Wi-Fi / AWDL（WPSS、`wifi-bdf.pins`）、蓝牙（`bluetooth_a` `.tlv`/`.mbn`/`ornnv10.bin`）、GPU（GMU/SQE/ZAP、`gpu-firmware.pins`）、视频硬解/硬编（Iris 4、`video-firmware.pins`）、ADSP 依赖链路（音频 / 传感器 / 电池 / 快充 / Type-C PD）、引导/UEFI/TZ/SOCCP、A/B 槽位分区读取，以及 `board/opd2515/configs/*.pins` 与构建/OTA 校验脚本。
- **要求 1 — 运行时自协商优先，严禁破坏 `.310` 默认路径**：跨固件版本差异优先依据**控制器/固件真实回包、能力位或错误码**自动适配或 fallback（例如控制器明确拒绝主 rampatch 容器时再尝试备选容器）；未经 `.310` 实机验证前，**严禁**擅自切换全局默认格式/路径，也禁止依赖易碎的“系统版本号硬编码”。
- **要求 2 — 双版本真值写入 Gate C 回归向量**：协议/状态机/回退逻辑须抽离到零内核依赖共享头文件，并在 `tests/*_host_test.cpp` 中**同时保留 `.310` 基线向量与目标版本（如 `.500`）真实错误/回包向量**，确保后续改动不会悄悄破坏另一套固件。
- **要求 3 — `.pins` 精确多候选白名单，严禁放松校验**：新增不同 ColorOS 版本的固件指纹时，必须维持精确 `(sha256, size)` 成对校验，并在注释或 PR 说明中注明**来源 ColorOS 版本与原厂提取路径**；严禁以放宽/跳过哈希校验绕过差异，严禁提交任何专有固件二进制。
- **要求 4 — 如实申报 ColorOS 版本、A/B 槽位与实测基线**：PR 模板必须写明测试设备的 **ColorOS 完整版本号**、**Android A/B 槽位**（`adb shell getprop ro.boot.slot_suffix` 或 `fastboot getvar current-slot`）、**macOS 启动方式/槽位**（RAM boot / ESP `active` / `next`）以及相关子系统固件版本日志（如蓝牙 `PATCHED FW`、WPSS/ADSP/VPU 版本串）；若真机测试基于旧 release tag 而非最新 `main`，须如实标为 `partial-hw` 并说明差异。

### 5. 完整内核构建与真机验证（如具备 OPD2515 硬件）

- 如已按 [docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md) 配置完整本地环境，可运行 `bash scripts/build_and_audit.sh` 或使用一键 0 按键闭环 `bash scripts/dev_cycle.sh --probe <probe_name>`（探针库位于 `scripts/probes/*.steps`，与 `check_pr_hygiene.py` 推荐探针一一对应）。
- 真机试跑**只允许纯内存临时启动**（`fastboot boot`），并通过 `scripts/boot_and_probe.sh` 生成的 `*-summary.md` 或 `python3 scripts/collect_logs.py` 导出的脱敏 `SUMMARY.md` 贴入 PR 作为 Before/After 证据。
- 若暂时没有复现条件，维护者会在审阅通过后协助复测或标记 `needs-reporter-verify` 请原 Issue 报告人回测。

---

## 六、PR 审阅与 CI 流程说明

1. **L0 模板与规范自动门禁（`PR Policy Check`，`.github/workflows/pr-policy.yml`）**：
   - 在 PR 创建、编辑正文或推送后数秒内自动运行（无需等待首次贡献者审批，且严格不检出或执行 PR 代码），由 `scripts/check_pr_policy.py` 核验官方 PR 模板必填项（验证级别、基线 Commit SHA、AI 辅助披露与具体模型名、`Fixes #` vs `Refs #` 一致性，以及按改动文件动态触发的专项门禁 A/B/C 与 ColorOS 版本/A-B 槽位申报）。
   - 未通过时会自动更新单条机器人清单评论并标记 `needs-compliance`；作者编辑 PR 描述补齐后数秒内自动复检置绿。该检查与 `PR Gate Summary` 同为 `main` 分支合入必填状态检查。
2. **L1 公开云端 CI（`PR Gate Summary`，`.github/workflows/pr-ci.yml`）**：
   - `hygiene`（`ubuntu-latest`）：自动运行 `scripts/check_pr_hygiene.py`（禁止文件、安全红线含 `S2CR[0]=0x10000`/`__attribute__((weak))`/`CTL_HW` 动态 `sysctl`、`boot-args` 长度、新增文件 SPDX 头、新增主机单测 Gate C 注册校验、敏感路径/IP、`.steps`/Python/Shell 语法及跨子系统改动提示）。
   - `gate-c-linux` / `gate-c-macos`：自动运行 `scripts/preflight_audit.py --public --gate-c-only`（便携 C++/C/Python 单测走 `ubuntu-latest` 秒级快车道，仅在改动 Swift/ObjC/OTA 时按需触发 `macos-latest`）。
   - 首次贡献者的 `pr-ci.yml` 工作流需等待维护者审批后触发，以防止资源滥用。
3. **L2/L3 维护者全量审计与实机回归**：出于安全原因，公开 PR **不会**自动在连接真机或含专有固件的机器上执行。维护者审阅 diff 后，会在受控环境结合本地留存的 `.310` / `.500` 离线固件真值进行交叉核对，并以 **`16.0.8.310(CN01)` 实机为主**执行完整 Gate A–D 审计与 0 按键内存启动回归测试（必要时辅以故障注入/镜像分支验证，并请 `.500` 等目标版本报告人基于最新 `main` 复测），在 PR 评论区贴出带 Commit SHA 与镜像 SHA-256 的验证报告。

---

## 七、常用 PR 验证标签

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
