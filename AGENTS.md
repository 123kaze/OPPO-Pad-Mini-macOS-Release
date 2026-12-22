# AGENTS.md — OPPO Pad Mini (OPD2515) 公开工程规范与 AI Agent 操作手册

> 本文件面向所有在本公开仓库中工作的**开发者、PR 贡献者与 AI 编程助手**（Claude Code / Codex / Cursor / Antigravity / T3 Code 等）。无论你是**协助用户引导装机**，还是**修改源码、排查根因、提交 PR**，执行任何操作前都**必须**严格遵守以下红线与工作流。
>
> **必读配套文档与 Skills（开工前先查）**：
> - **[CONTRIBUTING.md](CONTRIBUTING.md)**：PR 准入标准、验证级别定义、AI 辅助披露与 CI 门禁说明。
> - **[docs/DEV_WORKFLOW.md](docs/DEV_WORKFLOW.md)**：日常开发、测试、0 按键迭代与离线缓存命令速查手册。
> - **[docs/HARDWARE_REFERENCE.md](docs/HARDWARE_REFERENCE.md)**：SMMU 禁区、核心外设物理地址、串口/重启原语与本地 `capture/` 布局。
> - **[docs/LESSONS_LEARNED.md](docs/LESSONS_LEARNED.md)**：跨子系统高代价技术踩坑与防重犯清单（`L-01`–`L-20`）。
> - **[.agents/skills/opd2515-rca/SKILL.md](.agents/skills/opd2515-rca/SKILL.md)**：性能/发热/功耗/掉线/卡顿类 PR 强制遵守的 **E0–E3 证据门禁 + 独立 Skeptic 审稿** SOP。
> - **[.agents/skills/opd2515-pad-gui/SKILL.md](.agents/skills/opd2515-pad-gui/SKILL.md)**：宿主机自动化操作平板 macOS GUI 与 E2E UI 验收 SOP（`scripts/pad_ui.py`）。
> - **[.agents/skills/opd2515-fast-bringup/SKILL.md](.agents/skills/opd2515-fast-bringup/SKILL.md)**：硬件 Bring-Up、缓存逆向、0 按键迭代与防空转 Runbook。
- **[.agents/skills/opd2515-report-issue/SKILL.md](.agents/skills/opd2515-report-issue/SKILL.md)**：AI Agent 一键采集现场、补齐触发步骤、查重脱敏并上报 GitHub Issue SOP（`scripts/report_issue.py`）。

---

## 第一部分：全员不可违背的安全红线（Hard Safety Redlines）

1. **绝不盲刷底层分区**：
   - **严禁**对 `boot_a`、`boot_b`、`abl_*`、`xbl_*`、`efisp`（`sde88`）、`persist`、`userdata` 执行 `fastboot flash`、`fastboot erase` 或 `fastboot format`。
   - 联机体验与开发试跑**只允许**纯内存临时启动：`fastboot boot out/opd2515-stage6b.img`（推荐通过 `bash scripts/boot_macos.sh`、`bash scripts/boot_and_probe.sh` 或 `bash scripts/dev_cycle.sh`）。
2. **绝不提交敏感或专有文件**：
   - `capture/`、`inputs/`、`work/`、`out/`、`local.toml`、`unixnu.local.toml`、Apple IPSW/SDK/KDK、本机提取的 vendor 固件（`.mbn`/`.bin`/`.dtb`/`.ko`/`.elf`）、未脱敏日志或个人凭据/局域网 IP **严禁**提交到 Git 或 PR。
3. **绝不触碰已证实的硬件与内核禁区**：
   - 严禁向 `apps-smmu@15000000` 写入 `S2CR[0] = 0x10000`（`TYPE=BYPASS`，高通 SMMU 会转为 FAULT 致 SoC 立即复位）；
   - 严禁触碰 UEFI 遗留 `0xd48d9000` UTRL 区域，严禁移除低位保留区 `0xD4800000`（8 MiB）与 `0xFC800000`（43 MiB `cont_splash_region`）；
   - 严禁在 `arm64e.kernel` 驱动中使用 `__attribute__((weak))`（改用 `visibility("hidden")` 静态解析），严禁单函数栈帧超预算或新增 `___chkstk_darwin`（`≥ 4 KiB`）；
   - 严禁向内核 `.o` 静态嵌入 >16 KB 的固件/配置 blob（防 `XnuPrelink` `__DATA_CONST` 段重叠，见 `L-04`）；
   - 严禁令 `board/opd2515/board.toml` 内核 `boot-args` 总长 `>= 1,020 B`（`DarwinBoot` `CommandLine[1024]` 上限，见 `L-18`）；
   - 严禁在 `coreaudiod` 持有活跃音频流时直接执行 `rproc audio stop`（见 `L-19`）；严禁将动态 `sysctl` 挂到只读 `CTL_HW`（必须挂到 `kern.*`，见 `L-12`）；硬件/SMMU 卸载必须遵守「先停驱动/停帧、后清页表/复位硬件」两阶段屏障（见 `L-20`）。
4. **绝不向非适配机型强行引导 & 严禁使用 ABL Fastboot**：
   - 仅支持 **OPPO Pad Mini（`OPD2515` / `OP6548L1`，SM8845P `canoe`）** 与 **GBL Fastboot**（`fastboot getvar product` 必须返回 `canoe`）；**严禁**使用 `adb reboot bootloader`（只进原厂 ABL Fastboot）。
   - 执行 `fastboot boot` 前必须短超时确认 `fastboot devices` 与 `product=canoe`，禁止死等 `< waiting for any device >`。
5. **改盘 / 双系统部署前强制「只读体检 + 离线备份 + 用户二次确认」**：
   - 未经用户明确文字批准，绝不执行 `sgdisk`、`mkfs.fat` 或 `/mnt/vendor/persist/efisp/` 写入；新建 `p17 unixnu_esp` 的 GPT 分区类型**必须为 `0700`，严禁设为 `EF00`**。

---

## 第二部分：源码开发与 PR 贡献强制工作流（所有 PR 必须遵守）

> 所有向本仓库提交的代码、补丁、脚本与配置 PR，无论人工编写还是 AI 辅助生成，**必须完整遵守以下 7 条工程铁律**；未遵守的 PR 将被 CI 拦截或要求修改。

### 1. 跨仓库 7 个独立 Fork 规范（严禁新建旧 `.patch` 目录）
本仓库仅保留 `board/opd2515/patches/xnu/`。以下 7 个仓库均在 `GuangYiDing/*` 下通过 **`opd2515`** 分支维护：`UniXNU`、`DarwinBoot`、`RamBlock`、`ArmSmmu4K`、`XnuPrelink`、`AdrenoMetal`、`gbl_root_canoe`。
- **严禁**在本仓重建上述 7 个子模块的 `.patch` 目录；请直接向对应 Fork 的 `opd2515` 分支提 PR，合入后同步更新 `scripts/setup_build.sh` 中的 `UNIXNU_COMMIT` / `GBL_COMMIT`。

### 2. 只读先行（Read-Only First）与零静默可观测性
- 接入或修改任何未充分文档化的 Qualcomm 寄存器块、时钟、电源或固件状态机前，先实现纯只读转储并与实机真值核对，严禁盲写控制寄存器。
- 协议/帧解析的每个提前 `return` 丢弃分支必须挂独立细分计数器；`MISS` / 异常日志**严禁**用总成功请求数限流（见 `L-06`），严禁在初始化阶段静默吞掉未知错误事件。

### 3. S1 → S2 → S3 垂直切片与防空转止损
- **S1（最小活体）**未在实机打通前，严禁提前铺满 S2/S3 上层代码。
- 同一核心指标连续 **2 次 Boot** 无进展时，严禁继续盲猜配置：第 3 次必须切换为底层计数二分探针，或通过 `scripts/capture_android_runtime.sh` + `scripts/trace_android_live.sh` + `scripts/diff_runtime_trace.py` 与原厂运行态自动 Diff。
- **Hot-Toggle First**：新增深度休眠（`C4/CL5/SS3`）、IFPC、真息屏或激进调频特性首轮验证必须默认 **OFF**，先经串口热开关实机验稳后再设为默认开启。

### 4. 真·同源主机单测与“测试非自证”原则
- 协议编解码、硬件描述符、状态机与算法逻辑必须抽离为零内核依赖的共享头文件/模块，**内核驱动与 `tests/` 主机单测必须 `#include` 编译同一份生产源码**（严禁测抄写副本）。
- 所有逻辑/协议/Bug 修复 PR 必须附带 **Fail-before-Fix** 回归用例，且预期向量来自独立权威来源（RFC / IEEE / AOSP / 原厂真值），禁止用修改后代码自身输出充当断言预期。
- 提交前必须全绿通过：
  ```bash
  python3 scripts/check_pr_hygiene.py --base origin/main --head HEAD
  python3 scripts/preflight_audit.py --public --gate-c-only --no-cache
  ```

### 5. 性能 / 发热 / 功耗 / 掉线 / 卡顿类 PR 强制 RCA 门禁（`opd2515-rca`）
凡涉及性能、发热、功耗、掉帧、掉线或稳定性根因修复的 PR，必须严格执行 [.agents/skills/opd2515-rca/SKILL.md](.agents/skills/opd2515-rca/SKILL.md)：
- **未达 `E2`（互斥分项会计闭合 `≥ 80%` + 精确 `file:line` 符号化）或 `E3`（相同前置条件下的单变量 A/B 干预）的猜测（`E0`/`E1`），严禁作为根因改码**；
- 引用任何派生指标前必须先核对源码定义（防 `L-17` 误读）；
- 对比优化前后必须使用 `python3 scripts/daily_workload.py diff <base> <curr> --strict` 验证前置状态（`gpu_dcvs`/`gpu_ifpc`/`ddr_auto`/`freq_gov`）与窗口时长一致；排查 `kernel_task > 15%` 须使用 `daily_workload.py profile-kernel` 完成 `LC_UUID` 精确匹配符号化；
- 改码前完成独立只读 Adversarial Skeptic 四门禁审查，并在 PR 描述中贴出 E2/E3 证据摘要。

### 6. macOS UI / 交互类 PR 强制实证验收红线（`opd2515-pad-gui`）
凡涉及 `OPDTouchControl`、虚拟键盘、触控手势、自动旋转、锁屏或桌面 UI 的 PR，在声明真机验收时必须遵守：
- **Act vs Assert 严格分离**：内部调试后门（如 `dump` / `probe`）**只允许只读断言**；驱动测试动作必须走真实物理/系统入口（`scripts/pad_ui.py` HID 触控/键盘、真实打开 App、真实菜单与按钮），**严禁**用串口或 IPC 后门跳过真实路径宣告通过；
- **严禁主观 `0–10` 自评分**：仅报告各场景 `PASS / FAIL / BLOCKED` 及真实证据，不得以截图文件大小或 `Info.plist` 字段代替视觉效果；
- **多宿主与稳定不变式**：输入/交互类改动须覆盖至少 3 类不同控件宿主（如 `TextEdit` + `Safari` + `Terminal`/`System Settings`）及受保护密码场景（如适用），验证视觉留证（`fb snap` 旋正 PNG）、关键进程 `pid_drift == {}`、`new_ips == 0`、`smmu_err == 0`，且不篡改 `touch_mode`（`L-07`）；
- **Bug 修复强制 `Red → Green`**：先补修复前稳定复现失败的用例，再改码变绿。

### 7. 真机自动化测试与共享租约纪律
- 具备真机验证条件时，优先用 `bash scripts/dev_cycle.sh --probe <name>` / `bash scripts/boot_and_probe.sh` 与 `scripts/probes/*.steps` 输出 `*-summary.md`，或通过 `python3 scripts/collect_logs.py` 导出脱敏 `SUMMARY.md` 附入 PR；
- 多线程/多 Worktree 共享同一台实机时，必须通过 `scripts/device_lease.py` 串行排队（编译/离线分析期间严禁持锁）。

### 8. `docs/LESSONS_LEARNED.md` 沉淀自检（防重犯 & 防灌水）
- 在提交修复 PR 前做一次 30 秒自检：仅当本次排查发现了**跨子系统可复用且经 E2/E3 实证**的隐蔽硬件/内核 ABI/Apple 框架雷区时，按 [docs/LESSONS_LEARNED.md](docs/LESSONS_LEARNED.md) 第六节准入标准合并或追加一条 `L-XX`；普通单点逻辑 Bug 一律只靠 Gate C `Red → Green` 单测与 PR 说明锁死，**严禁**向 `LESSONS_LEARNED.md` 灌水。

### 9. 跨 ColorOS 固件版本与 A/B 槽位防回归纪律
> 不同 ColorOS 整包 / OTA 会覆盖高通子系统固件（`modem_a` 的 WPSS/ADSP、`bluetooth_a`、`soccp_a`、`tz_a` 及 `/vendor/firmware/` 下的 GPU/VPU/Wi-Fi BDF/传感器固件）。维护者本地已留存 **`16.0.8.310(CN01)` 与 `16.0.10.500(CN01)`** 两套固件持续维护，但**实机回归以 `16.0.8.310(CN01)`（`_a` 槽位）为主**。
- **严禁破坏 `.310` 默认路径**：针对 `.500` 或其他 ColorOS 版本的驱动/固件兼容修复，必须优先采用**运行时回包/能力位自协商或有界 fallback**，禁止未经 `.310` 实机验证直接翻转全局默认行为。
- **双版本向量进 Gate C**：凡改动固件加载、容器选择、握手/错误状态机或 `.pins` 解析的 PR，必须在同源主机单测中同时锁死 `.310` 基线与目标固件版本的真实场景；`.pins` 必须维持精确 `(sha256, size)` 成对白名单，严禁放宽校验。
- **PR 与 Issue 必填版本与槽位**：排查或提交涉及 Wi-Fi/BT/GPU/VPU/ADSP/引导/构建的 PR 或 Issue 时，必须采集并注明 **ColorOS 完整版本号**、**Android A/B 槽位（`ro.boot.slot_suffix`）** 与 **macOS 启动槽位（RAM boot / ESP `active` / `next`）**，避免将 A/B 槽位错配或不同子系统固件差异误判为代码 Bug。

---

## 第三部分：用户装机、引导、双系统与升级标准流程

> 仅在协助用户完成本机安装、纯内存体验启动、脱线双系统部署或版本升级时按对应模式执行。

### 模式 0：全新 OPPO Pad Mini 从零装机（0→1，首次必备）

> 务必明确告知用户：本仓库不分发预编译 `boot.img` / `kernel.macho` / 专有固件，全新装机需按 [docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md) 与 [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md) 在 Apple Silicon Mac 上本地构建 `out/opd2515-stage6b.img` 并准备好 GBL、`p16 unixnu` 与 `16.395 GiB SHNGROOT v2` 根盘。

1. 先运行 `bash scripts/check_prereqs.sh` 只读判定设备缺少哪些环节；若仍未解锁 BL / 未装 GBL / 处于 ColorOS 17，引导用户阅读 [docs/UNLOCK_AND_ROOT_GUIDE.md](docs/UNLOCK_AND_ROOT_GUIDE.md)（严禁盲目替用户刷底层分区）。
2. 严格按 [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md) 与 [docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md) 逐项完成：
   - 构建并校验 `16.395 GiB` 根盘：`python3 scripts/build_shngroot.py --out ./shngroot-opd2515-26C5035r.img`（6 项 `kernel.macho.vroot` SHA-256 全部通过）；
   - 任何涉及改写 GPT 或写入 `p16 unixnu` 的操作前，先完成 `backup-gpt-orig/` 主备 GPT 备份并展示精确 LBA，**征得用户明确书面同意后**再执行；
   - 原厂 Android Root ADB 只读提取本机固件：`bash scripts/extract_vendor_fw.sh --for-build`；
   - 本地构建启动镜像：`bash scripts/setup_build.sh` → `(cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig && ./unixnu fetch)` → `python3 scripts/prepare_runtime_inputs.py build-data-seed --gib <306|128|96>` → `python3 scripts/prepare_runtime_inputs.py build-gpu-and-trust --build-plugin` → `python3 scripts/prepare_runtime_inputs.py check` → `bash scripts/build_and_audit.sh`；
   - 进入 GBL Fastboot 并确认用户知晓将初始化 `p16` 中段 Data 卷后，执行**仅此一次** `bash scripts/boot_macos.sh --init-data`，随后部署外置固件与开源随行套件。

### 模式 A：日常零写盘纯内存启动（零风险）

1. 运行 `bash scripts/check_prereqs.sh` 只读体检（确认 `zstd`、`fastboot`、`out/opd2515-stage6b.img` 及 GBL Fastboot `product=canoe`）。
   - 指导用户进入 GBL Fastboot 4 步：① 关机；② **先按住「音量上键（Vol+）」不放，再按「电源键」开机**，看到 `Entering Boot Menu` 松手等 3 秒；③ 音量键选 `Enter Fastboot` 电源键确认；④ 看到 `FASTBOOT MODE` 后插 USB-C 线（严禁使用 `adb reboot bootloader`）。
2. 确认 `FAIL: 0` 后纯内存启动：`bash scripts/boot_macos.sh`。
3. 可选：`python3 scripts/usb_console.py` 观察串口日志，控制台就绪后发送只读 `sys snap` 核验 `smmu_err=0`。
4. 初始账户名与密码均为 `macos`（建议进桌面后修改），引导按 [docs/BOOT_GUIDE.md](docs/BOOT_GUIDE.md) 部署开源随行套件。

### 模式 B：脱离电脑线无损双系统部署（仅用户明确要求时执行）

1. 通读 [docs/DUALBOOT_GUIDE.md](docs/DUALBOOT_GUIDE.md) 与 [docs/FAQ_AND_RECOVERY.md](docs/FAQ_AND_RECOVERY.md)。
2. 运行 `bash scripts/check_prereqs.sh` 并完成只读全量备份（`sda-gpt-primary.bin`、`sda-gpt-backup.bin`、`efisp-sde88.bin`、`BOOTENTRIES.orig` + SHA-256），同时运行 `python3 scripts/extract_esp_kit.py out/opd2515-stage6b.img --out esp-stage`。
3. **展示精确分区规划与 1 分钟回滚方案并获用户明确同意后**，再创建 `0700` FAT32 `p17 unixnu_esp`、拷贝 `/EFI/`、追加 `BOOTENTRIES` 并验机。

### 模式 C：存量用户安全无损升级（100% 保留数据）

1. **严禁使用 `--init-data`**（会清空 `SHNGDATA`）。先 `git fetch origin && git reset --hard origin/main` 对齐最新主分支。
2. 按 [docs/UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md) 选择三条路线之一：Mac 宿主机 `import-from-esp` 3 分钟极速重编 + `prepare_esp_upgrade.py --slot next` 双槽试跑；或平板本机 `sudo opd-updater init-builder` 免电脑双槽 OTA；或仅更新 `releases/companion/` 开源随行套件。写入/升格槽位前须征得用户明确确认。
3. 升级后运行 `~/bin/opd-hw-check --doctor` 确认 `HEALTHY`。

### 模式 D：AI 一键采集现场并上报 GitHub Issue（100% 只读）

严格遵守 [.agents/skills/opd2515-report-issue/SKILL.md](.agents/skills/opd2515-report-issue/SKILL.md)：
1. 按问题类型调用 `python3 scripts/report_issue.py --json`（可现场复现问题优先 `--repro` 截取 `T0→T1` 增量，构建/`.pins` 失败用 `--build-env --topic build`，平板本机用 `--local`，或用 `--bundle` 导入桌面 `opd2515-diag-*.zip`）。
2. 机器自动采集的硬件/指纹/崩溃信息不重复追问，仅用最多 1 轮极简追问补齐「**原厂 ColorOS 版本号与 Android A/B 槽位 / macOS 启动槽位**（若未自动采集到） + 触发步骤 / 复现频率 / 预期与实际现象」。
3. 先处理本地自诊提示（如误进 ABL Fastboot、缺外置固件）与 GitHub 查重（命中已有 Open Issue `#N` 时优先 `--comment-on N` 补充现场）。
4. 确认 `privacy_audit_passed == true` 并将标题、分类、脱敏正文预览呈现给用户，**严禁未经用户明确确认自动发布到 GitHub**；确认后再用 `--submit gh --confirm`（可选 `--attach-gist`）或 `--submit web --open` 提交，且原始日志事实与可选 AI 初步观察（`--ai-note`）必须物理隔离。

### 异常排障与安全退路
- **镜像校验失败**：严禁启动受损镜像，重新核验构建或网络下载。
- **锁屏异常**：通过 USB-C `en1` IPv6 SSH 或 Wi-Fi SSH 运行 `OPDUnlock` 包内的 `sudo bash restore_authdb.sh` 恢复原生登录界面。
- **卡死或黑屏无响应**：优先串口输入 `reboot gbl`（或 SSH `sysctl -w kern.opd2515_reboot_gbl=1`）；若均无响应，长按 **电源键 10 秒** 强制重启即可回到原厂 Android 或重新进入 GBL Fastboot。
