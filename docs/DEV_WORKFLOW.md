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

> **工具链环境**：完整构建环境下先 `source work/toolchain/env.sh`（内含 `llvm-objdump`、`llvm-nm`、`fastboot`、`dtc`）。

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

# 多代理 / 多 Worktree 共享单台实机时使用跨 worktree FIFO 租约锁（编译期间严禁持锁）
python3 scripts/device_lease.py status
python3 scripts/device_lease.py run --mode exclusive-ui --owner "my-test" --wait 180 -- <cmd>
```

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
- **随行 App 热更新防双实例**：替换 `/Applications/OPDTouchControl.app` 时须先解压到 `/tmp/*.stage` 再原子替换，随后 `pkill -x OPDTouchControl` 由 `LaunchAgent` 单实例自动拉起。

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
