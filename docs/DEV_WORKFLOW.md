# OPD2515 开发者实操手册（Developer Workflow Handbook）

> 本手册面向所有向本仓库贡献代码、驱动修复、随行套件改动或性能/稳定性优化的开发者与 AI 编程助手，与 [AGENTS.md](../AGENTS.md)、[CONTRIBUTING.md](../CONTRIBUTING.md)、[docs/HARDWARE_REFERENCE.md](HARDWARE_REFERENCE.md) 和 [docs/LESSONS_LEARNED.md](LESSONS_LEARNED.md) 配套使用。

---

## 1. 必读地图（开工前先查，避免踩坑）

| 需求 | 直接查阅 |
|---|---|
| 安全红线、开发铁律与 PR 强制规范 | [AGENTS.md](../AGENTS.md) · [CONTRIBUTING.md](../CONTRIBUTING.md) |
| 跨子系统硬坑与防重犯清单（`L-01`–`L-20`） | [docs/LESSONS_LEARNED.md](LESSONS_LEARNED.md) |
| SMMU 禁区、核心外设物理地址、串口/重启原语 | [docs/HARDWARE_REFERENCE.md](HARDWARE_REFERENCE.md) |
| 从零搭建构建环境（3 源架构 & 7 个 Fork） | [docs/BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md) |
| 性能/发热/功耗/掉线/卡顿 RCA 证据门禁（E0–E3 + Skeptic） | [.agents/skills/opd2515-rca/SKILL.md](../.agents/skills/opd2515-rca/SKILL.md) |
| 宿主机自动化操作平板 macOS GUI 与 E2E 测试（`pad_ui.py`） | [.agents/skills/opd2515-pad-gui/SKILL.md](../.agents/skills/opd2515-pad-gui/SKILL.md) |
| 驱动 Bring-Up、离线缓存逆向与 0 按键真机迭代 Runbook | [.agents/skills/opd2515-fast-bringup/SKILL.md](../.agents/skills/opd2515-fast-bringup/SKILL.md) |
| 一键脱敏诊断采集与 Issue 自动上报（`report_issue.py`） | [.agents/skills/opd2515-report-issue/SKILL.md](../.agents/skills/opd2515-report-issue/SKILL.md) |

> **工具链环境**：标准开发直接使用 Homebrew 安装的 `llvm`、`lld`、`dtc`、`zstd`、`fastboot`（详见 [docs/BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md) 及下文第 6 节）；若你本地工作区配置了自定义 `work/toolchain/env.sh`，可先执行 `[[ -f work/toolchain/env.sh ]] && source work/toolchain/env.sh`。

---

## 2. 所有 PR 必过的基础门禁（无需平板硬件）

任何代码/脚本/配置 PR 提交前，必须在 Mac（或 Linux 跑 Hygiene）本地通过以下两项公开门禁（与 GitHub Actions `pr-ci.yml` 一致）：

```bash
# 1) PR 卫生、安全红线、语法与 boot-args 长度检查
python3 scripts/check_pr_hygiene.py --base origin/main --head HEAD

# 2) Gate C 同源生产代码 Mac 主机单测（-Wall -Wextra -Werror -fsanitize=address,undefined）
python3 scripts/preflight_audit.py --public --gate-c-only --no-cache

# 3) 如改动触控算法，另跑 <1s 电容物理场 A/B 仿真回归
bash scripts/run_touch_bench.sh

# 4) 如改动日常负载/RCA 框架，跑主机单测
python3 -m unittest tests/test_daily_workload.py
```

### 固件 / 配置体量红线（`L-04`）
- **严禁**向内核驱动 `.o` 静态嵌入 >16 KB 的外部固件或配置 blob（易触发 `XnuPrelink` `__DATA_CONST` 段重叠）。
- 中大型固件/注册表/校准数据一律放本地 gitignored `inputs/`，在 `board/opd2515/configs/*.pins` 记录 SHA-256 与字节数，运行时经 `Opd2515VfsFw` 外置加载。

---

## 3. 完整构建、4 重门禁与 0 按键真机迭代（具备 OPD2515 真机时）

### 3.1 常规构建与 0 按键迭代闭环

```bash
# 首选：一键开发闭环（<1s Gate C Fast-Fail → 增量编译 → 异步 0 按键 reboot gbl // 打包+4重门禁 → 纯内存启动 → 探针 → <=80行摘要）
bash scripts/dev_cycle.sh --probe <probe_name> --post-decode <wifi|bt|power|auto> --log out/boot-test.log
bash scripts/dev_cycle.sh --probe stage7_power --dry-run

# 仅编译 + 打包 + 4 重门禁
bash scripts/build_and_audit.sh
bash scripts/build_and_audit.sh --audit-only

# 已有镜像，0 按键切 GBL Fastboot + 纯内存启动 + 声明式探针
bash scripts/boot_and_probe.sh --reboot-from-serial --reboot-from-ssh macos@<pad-ip> --reboot-from-adb \
  out/opd2515-stage6b.img out/boot-test.log --probe wifi_s1 --post-decode auto

# 0 按键直接切回原厂 Android（支持 0x3e 单次切回，保留 macOS BDS 默认项）
bash scripts/reboot_to_android.sh
```

> **重要**：`scripts/probes/*.steps` 内置 `wait:` / `exec:` / `assert:` / `@fail-regex` / `@on-fail` / `@always`，并自动重试 `[s6] worker busy`。编写新探针时注意 `exec:<cmd>::<regex>::<sec>` 的 `<regex>` 末尾**严禁**以 `:` 结尾。

### 3.2 统一连接、版本核验与防踩踏租约锁

```bash
# 自动发现 USB-C ECM IPv6 连接并核验实机运行的 build_id 是否匹配本地镜像
python3 scripts/pad_connect.py status
python3 scripts/pad_connect.py id --expect-boot ramdisk
python3 scripts/pad_connect.py ssh "uname -v"
python3 scripts/pad_connect.py scp local.tar.gz pad:/tmp/
python3 scripts/pad_connect.py recover [--host macos@<pad-ip>]

# 多代理 / 多 Worktree 共享单台实机与构建树时：
bash scripts/setup_worktree.sh                     # 为新建 Git worktree 补齐 work/inputs/capture/out 软链（build_and_audit/dev_cycle 亦会自动调用）
python3 scripts/device_lease.py status
python3 scripts/device_lease.py run --mode exclusive-ui --owner "my-test" --wait 180 -- <cmd>
python3 scripts/device_lease.py hold --ttl 180     # 跨多条命令/短编译的连续实验显式保留会话（避免空档被其他分支 reboot 截胡）
python3 scripts/device_lease.py yield              # 实验完成后立刻释放会话粘性，让排队 worktree 零等待接手
```
- **跨命令软粘性保护**：`exclusive-ui` / `exclusive-boot` 释放后自动为当前 worktree 会话保留默认 `75s` 软粘性（`OPD_LEASE_STICKY_SEC` 可调，`--no-sticky` 或 `yield` 可立即让出），防止其他分支在两轮命令间的读图/思考空档把平板重启；全局锁目录统一落在本机缓存（macOS 为 `~/Library/Caches/opd2515-lease`），父仓、公开仓与所有 worktree 共享同一把物理设备锁。

---

## 4. 专项测试、GUI 自动化与 RCA 归因命令

### 4.1 自动化 macOS GUI 与读屏验证（`pad_ui.py`）
详见 [.agents/skills/opd2515-pad-gui/SKILL.md](../.agents/skills/opd2515-pad-gui/SKILL.md)：
```bash
python3 scripts/pad_ui.py status --json
python3 scripts/pad_ui.py shot out/screen.png                  # 自动旋正 PNG（直接看图，不走 OCR）
python3 scripts/pad_ui.py frontmost --json
python3 scripts/pad_ui.py open "Safari" && python3 scripts/pad_ui.py wait-app "Safari"
python3 scripts/pad_ui.py tap 0.5 0.5 --norm
python3 scripts/pad_ui.py evidence out/fail-bundle --name <case> --error "<reason>"
```
- **读屏解码**：串口执行 `fb snap` 后，用 `python3 scripts/fb_snap_decode.py --from-log <log> --index -1 --out <png>` 解码。
- **随行套件热更新防双实例与 `.app.old` 幽灵 inode（见 `docs/LESSONS_LEARNED.md` `L-21`）**：替换 `/Applications/OPDTouchControl.app`（及 `OPDPenBridge` / `OPDUnlock` / `OPDUpdater` 等 `KeepAlive` 随行套件）时，**必须先解压到 `/tmp/*.stage` 并完成磁盘原子替换，最后才 `pkill -x <Process>`** 由 `LaunchAgent` 单实例自动拉起（严禁先 `pkill` 再 `mv`）；重启后须用 `lsof -p $(pgrep -x <Process> | head -n 1) | grep Contents/MacOS/` 核验映射路径与字节数，UI 改动须再用 `scripts/pad_ui.py shot` 实机截屏确认生效。

### 4.2 性能 / 发热 / 功耗 / 120 Hz / AirDrop 量化基准与 RCA
所有相关 PR 必须遵循 [.agents/skills/opd2515-rca/SKILL.md](../.agents/skills/opd2515-rca/SKILL.md) 的 E0–E3 证据门禁：

```bash
# 日常负载采集、前置状态严格对比与 E2 内核逐线程剖析（taskinfo + spindump + UUID 匹配 atos + 闭合率）
python3 scripts/daily_workload.py list-scenarios
python3 scripts/daily_workload.py run baseline_light --tag idle-base
python3 scripts/daily_workload.py watch --tag manual-run --duration 60
python3 scripts/daily_workload.py diff out/daily-workload/base out/daily-workload/curr --strict
python3 scripts/daily_workload.py profile-kernel --sudo-file /path/to/private-pw --seconds 5

# 120 Hz 掉帧自动化基准与零重启 A/B 矩阵
python3 scripts/bench_low_fps.py --tag <tag> --scenarios all --seconds 6

# Stage 7 功耗/温控/流畅度量化对比
bash scripts/bench_stage7.sh --capture <tag> --duration 60 --out-dir out/bench
bash scripts/bench_stage7.sh --diff out/bench/base.json out/bench/<tag>.json

# AirDrop / AWDL / BLE 5 层全栈一键体检
python3 scripts/diag_airdrop.py --out-dir out/rca-airdrop

# 宿主机实时硬件遥测监控页
python3 scripts/hw_monitor.py --port 8765
```

---

## 5. 离线逆向分析工具矩阵（仅针对你本地提取的 gitignored `capture/`）

> **版权与合规红线**：下述脚本仅用于分析你从**自己设备**提取到本地 gitignored `capture/` 的文件，或分析本机 macOS 系统框架。**严禁**将任何提取文件、缓存目录或反汇编产物提交到仓库。

| 分析目标 | 标准工具与方法 | 严禁的慢做法 |
|---|---|---|
| 本地提取的高通 `.ko` | `python3 scripts/ko_decompile_cache.py`（Ghidra C 伪代码，多函数用 `batch`）+ `python3 scripts/ko_disasm_cache.py`（精确 ARM64 复核） | 严禁手动批量重复跑 `llvm-objdump` |
| 本地提取的闭源固件 ELF & `Data.msc` | `python3 scripts/fw_cache.py`（`index`/`show`/`callers`/`grep`/`msc`/`decode`） | 严禁反复全量反汇编或手写一次性解码器 |
| Apple macOS 用户态框架（dyld shared cache） | **单次 `lldb --batch -s <script>` 批量导出**到 `capture/.macos_re_cache/<topic>.txt` 后本地 `rg` 检索 | 严禁循环冷启 `lldb --batch`（`L-01`） |
| 本地 `kernelcache.decompressed` | 单次 Python 脚本批量导出目标 kext 符号/引用/反汇编到 `capture/.macos_re_cache/` | 严禁反复冷读整个 kernelcache（`L-02`） |
| 原厂 Android 运行态对比 | `bash scripts/capture_android_runtime.sh` + `bash scripts/trace_android_live.sh` + `python3 scripts/diff_runtime_trace.py` | 严禁连续 2 次 Boot 停滞后继续盲猜 |

### Apple 框架单次批量导出模板（防 `L-01`）
```bash
mkdir -p capture/.macos_re_cache
cat << 'EOF' > capture/.macos_re_cache/query.lldb
target create /System/Applications/Calculator.app/Contents/MacOS/Calculator
image lookup -rn 'SLCADisplay::.*(rotat|orient|scale|mode)' SkyLight
disassemble -n 'WS::Displays::SLCADisplay::set_display_rotation(int)'
quit
EOF
/Applications/Xcode.app/Contents/Developer/usr/bin/lldb -b -s capture/.macos_re_cache/query.lldb \
  > capture/.macos_re_cache/display_rot.txt 2>&1
```

---

## 6. 工具链与外部依赖矩阵（按任务按需安装）

大多数自动化脚本（`pad_ui.py`、`pad_connect.py`、`daily_workload.py`、`device_lease.py`、`check_pr_hygiene.py`、`collect_logs.py`、`report_issue.py`）均采用 **Python 3 标准库零第三方依赖**设计。按你的开发场景选择所需工具链即可：

| 开发场景 | 所需工具 / 依赖 | 安装与说明 |
| :--- | :--- | :--- |
| **仅跑 PR Hygiene 检查**（Linux / macOS） | `python3 >= 3.11`、`git`、`bash` | 系统自带或 `brew install python` |
| **跑公开 Gate C 主机单测**（所有代码 PR 必备） | macOS + Xcode Command Line Tools（`clang++`、`swiftc`、`lldb`/`atos`）+ `python3 >= 3.11` | `xcode-select --install`（无需真机、固件或 `work/UniXNU`） |
| **完整构建启动镜像**（`build_and_audit.sh`） | 上述 + Homebrew `llvm`（含 `llvm-objdump`/`llvm-nm`/`lld`）、`dtc`、`zstd`、`android-platform-tools`（`fastboot`/`adb`） | 详见 [docs/BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md)；如本地有自定义 `work/toolchain/env.sh` 可先 `source` |
| **从零编译 AdrenoMetal / Mesa / Shader Cache**（可选） | Rust toolchain（`rust-src`）、`shaderc`、`spirv-tools`、`meson`/`ninja` | 存量用户可用 `prepare_runtime_inputs.py import-from-esp` 跳过编译，详见 [BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md) |
| **编译 `OPDInputMethod` 中文输入法**（可选） | `librime` + `rime-ice` 词库 | `brew install librime`（见 `tools/tablet/OPDInputMethod/`） |
| **0 按键真机迭代 / GUI / RCA 测试** | `fastboot`、`adb`（切 Android 时）、`ssh`/`scp`、`sips`（macOS 内置） | Python 脚本全部零第三方 pip 依赖 |
| **本地 `.ko` C 伪代码反编译缓存**（可选进阶） | Ghidra Headless（`GHIDRA_HOME` 或 Homebrew `ghidra`）+ 兼容 JDK | 仅 `scripts/ko_decompile_cache.py` 需要；`ko_disasm_cache.py` 与 `fw_cache.py` 仅需 `llvm-objdump` |
| **原厂 Android 运行态抓取与 eBPF 动态轨迹**（可选进阶） | Root 权限原厂 Android + `adb`（eBPF 编译另需 `clang`/`llvm`） | 仅 `capture_android_runtime.sh` / `trace_android_live.sh` / `scripts/ebpf/` 需要 |

---

## 7. 公开 `scripts/` 全量目录索引

提交新脚本前请先查此表，优先复用现有工具、避免重复造轮子：

| 分组 | 脚本 / 目录 | 核心用途 |
| :--- | :--- | :--- |
| **PR 门禁与诊断上报** | `check_pr_hygiene.py` | PR 卫生、安全红线、`boot-args` 长度、`.steps`/Python/Shell 语法检查（与 CI 同步） |
| | `preflight_audit.py` | 四重门禁（Gate A 目标文件 / Gate B 真值 / Gate C 同源单测 `--public --gate-c-only` / Gate D 镜像） |
| | `collect_logs.py`、`report_issue.py` | 一键多通道脱敏诊断包采集、T0→T1 复现抓包与结构化 Issue 上报 |
| **环境与源码构建** | `setup_build.sh`、`check_prereqs.sh` | 拉取锁定的 `UniXNU` / `gbl_root_canoe` Fork、检查宿主机与设备前置条件 |
| | `extract_vendor_fw.sh`、`pack_sensors_registry.py` | 从本机 Android 只读提取运行/构建固件到 `inputs/` 并核验 `.pins` |
| | `build_shngroot.py`、`prepare_runtime_inputs.py`、`grow_data_seed.py` | 构建 `SHNGROOT` 根盘、准备 GPU/TrustCache/Data 种子、导入现有 ESP 负载 |
| | `build_and_audit.sh`、`pack_bootimg.py`、`patch_bootimg_args.py` | 一键 Fast-Fail Gate C + 增量编译 + APFS 打包 + 4 重审计、调整 bootimg 参数 |
| **启动、双系统与 OTA** | `boot_macos.sh`、`extract_esp_kit.py`、`prepare_esp_upgrade.py`、`deploy_esp_kernel.sh` | 纯内存 `fastboot boot`、导出双内核 ESP 套件、双槽安全升级 |
| | `ota_local_build.py`、`build_ota_manifest.py` | 平板本机免电脑双槽 OTA 构建与合规清单生成 |
| **0 按键闭环与连接** | `dev_cycle.sh`、`boot_and_probe.sh`、`reboot_to_android.sh` | 编译→0 按键重叠 `reboot gbl`→纯内存启动→声明式探针→摘要；0 按键回原厂 Android（`0x3e`） |
| | `usb_console.py`、`pad_connect.py`、`device_lease.py` | USB-C CDC-ACM 串口探针终端、USB-C ECM IPv6 SSH/SCP/`build_id` 核验、跨 Worktree FIFO 租约锁 |
| | `scripts/probes/`（24 个 `.steps`） | 各子系统声明式真机回归探针库（覆盖 `check_pr_hygiene.py` 全部 `PROBE_RULES`） |
| **自动化 GUI 与读屏** | `pad_ui.py`、`ui_harness.py`、`fb_snap_decode.py`、`extract_ipados27_golden.py` | 宿主机自主 GUI 操作/测试 API（`PadUI`）、双通道连接基座、`fb snap` 旋正解码、iPadOS 27 黄金向量校验 |
| **RCA 归因与专项压测** | `daily_workload.py`、`daily_workload_lib.py`、`daily_workload_report.py`、`scripts/scenarios/`（3 个 JSON） | 日常负载监测、`diff --strict` 前置状态对比、`profile-kernel` E2 内核符号化剖析 |
| | `bench_low_fps.py`、`bench_stage7.sh`、`run_touch_bench.sh` | 120 Hz 掉帧 A/B 矩阵、Stage 7 功耗/温控基准对比、`<1s` 触控电容场 A/B 仿真 |
| | `diag_airdrop.py`、`hw_monitor.py` | AirDrop/AWDL/BLE 五层体检、宿主机实时硬件遥测 Web 面板 |
| **本地逆向与动态 Diff** | `ko_decompile_cache.py`、`ko_disasm_cache.py`、`fw_cache.py` | 针对本地 gitignored `capture/` 的 `.ko` 反编译/反汇编与固件 ELF/`Data.msc` 持久化缓存 |
| | `capture_android_runtime.sh`、`trace_android_live.sh`、`diff_runtime_trace.py`、`scripts/ebpf/` | 原厂 Android 只读快照、无侵入 eBPF 轨迹采集与 macOS 启动日志自动三表 Diff |
