# OPPO Pad Mini (OPD2515) · 原生 macOS 27.3 掌上生产力

<div align="center">

**简体中文** | [English](README_EN.md)

### **「Apple 十年不肯造的终极形态，我们亲手把它变成了现实。」**

**把 iPadOS 灵魂级触控交互，原汁原味注入满血桌面级原生 macOS 27.3**  
**塞进一台 8.8 英寸 · 2.5K (1680×2520) · 144Hz OLED · 5.39mm 超薄旗舰小平板！**

<table>
  <tr>
    <td align="center" width="57%">
      <img src="assets/screenshots/hero-handheld-landscape.png" alt="横屏手握生产力形态（2.99mm 极窄边框 · 骁龙 8 Gen 5 · macOS 27.3 实机画面）" width="100%" /><br/>
      <b>横屏生产力形态（90° · 2520×1680 · 144Hz OLED）</b><br/>
      <sub>屏幕内为实机无损 PNG 直出 · <a href="assets/screenshots/01-hero-about-this-mac.png">查看原图</a></sub>
    </td>
    <td align="center" width="43%">
      <img src="assets/screenshots/hero-handheld-portrait.png" alt="竖屏单手掌持形态（Safari + Liquid Glass 虚拟键盘实机画面）" width="100%" /><br/>
      <b>竖屏掌持形态（0° · 1680×2520 · 裸机无外设）</b><br/>
      <sub>屏幕内为实机无损 PNG 直出 · <a href="assets/screenshots/08b-portrait-productivity-keyboard.png">查看原图</a></sub>
    </td>
  </tr>
</table>

<p>
  <img src="assets/screenshots/auto-rotate-demo.gif" alt="类 iPadOS 四向自动旋屏与竖屏虚拟键盘实机动态演示" width="680" /><br/>
  <sub><b>ADSP 6 轴 IMU 四向自动旋屏动态演示</b>（实机帧缓冲直出：横屏 90° ↔ 竖屏 0° 零拷贝硬件直出 + 竖屏 Liquid Glass 虚拟键盘无缝适配）</sub>
</p>

> **不是远程桌面、VNC 或模拟器。**  
> 这是直接裸金属运行在高通 **骁龙 8 Gen 5（SM8845P / 8 核 Oryon）+ Adreno 829 Metal GPU + 306 GiB UFS 4.0** 上的**原生 ARM64e macOS 27.3（Golden Gate `26C5035r`）**——支持 **60/90/120/144Hz OLED 真高刷与原生亮度滑块**、**原生 AirDrop**、**AV1 10-bit 硬解**、**SuperVOOC 67W + 第三方 USB-PD PPS 快充**、**OPPO Pencil 3 主动笔**、**类 iPadOS 触控/软键盘/自动旋屏/锁屏套件**，以及**脱线无损 Android ↔ macOS 双系统**。

[更新日志 (v0.5.2)](CHANGELOG.md) · [AI 一句话引导](#ai-agent-一句话自动引导启动) · [降级解锁与 Root](docs/UNLOCK_AND_ROOT_GUIDE.md) · [新增用户从零装机 (0→1)](docs/FIRST_TIME_INSTALL.md) · [存量用户安全升级 (→v0.5.2)](docs/UPGRADE_GUIDE.md) · [从源码构建](docs/BUILD_FROM_SOURCE.md) · [日常启动](docs/BOOT_GUIDE.md) · [无损双系统](docs/DUALBOOT_GUIDE.md) · [风险说明](#风险说明与免责声明) · [校验清单](releases/SHA256SUMS.txt)

</div>

---

> **最新版本 [`v0.5.2`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.5.2)**：修复 Go 程序偶发闪退与飞连等软件安装拦截（[#51](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/51) / [`UniXNU#1`](https://github.com/GuangYiDing/UniXNU/pull/1) / [#66](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/66)）、改善 Flutter/网页图形加速与截屏画面并将内置存储正确识别为内置硬盘（[`AdrenoMetal#7`](https://github.com/GuangYiDing/AdrenoMetal/pull/7)/[`#8`](https://github.com/GuangYiDing/AdrenoMetal/pull/8)/[`#9`](https://github.com/GuangYiDing/AdrenoMetal/pull/9)、[`RamBlock#1`](https://github.com/GuangYiDing/RamBlock/pull/1)）；修复锁屏设置（[#46](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/46)）、锁屏后台耗电与解锁清晰度异常（[#69](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/69) / [#48](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/48)）及室内自动亮度飙高（[#49](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/49)）；增强 Wi-Fi 选网与 iPhone 5 GHz 个人热点，原生适配 **ColorOS `16.0.10.500` 及 A/B 双槽位**（[#42](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/42)/[#47](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/47)），并修复自编译用户在线 OTA 升级校验（Closes [#64](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/64)，更新 `OPDTouchControl` v2.0.1 与新版 `OPDUnlock`）。  
> 完整版本历史见 **[CHANGELOG.md](CHANGELOG.md)** · 全新用户请看 **[docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)** · 存量用户（`v0.1.0`–`v0.5.1`）100% 无损升级请看 **[docs/UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md)**。

---

## AI Agent 一句话自动引导启动

本仓库内置面向 AI 助手的安全规范 **[AGENTS.md](AGENTS.md)**（只读体检先行、严禁盲刷关键分区与 `EF00` 误设、自动核验 SHA-256 与机型）。用 **Claude Code / Codex / Cursor / Antigravity / T3 Code** 打开本仓库，直接发送以下任意一句话即可自动执行：

- **① 全新用户从零装机（0→1，构建 16.4 GiB 根盘 + 提取本机固件 + 本地构建镜像 + 首次 `--init-data`）**：
  > 请严格阅读并遵守本仓库的 `AGENTS.md`、`docs/BUILD_FROM_SOURCE.md` 与 `docs/FIRST_TIME_INSTALL.md`，先运行 `scripts/check_prereqs.sh` 只读体检我这台 OPPO Pad Mini (`OPD2515`) 还缺少哪些前置条件，带我完成 `scripts/build_shngroot.py`、`scripts/extract_vendor_fw.sh --for-build`、`scripts/setup_build.sh`、`scripts/prepare_runtime_inputs.py`（生成 Data 种子与 GPU/TrustCache）和 `scripts/build_and_audit.sh`（涉及写盘的步骤必须先备份并征得我明确确认），就绪后完成首次 `--init-data` 引导并部署外置固件与开源随行套件。

- **② 日常零写盘纯内存启动**：
  > 请严格阅读并遵守本仓库的 `AGENTS.md`，先运行 `scripts/check_prereqs.sh` 只读检查环境与 GBL (`canoe`) 状态，全部就绪后用 `scripts/boot_macos.sh`（默认引导本地构建的 `out/opd2515-stage6b.img`，或通过 `--image` 指定）纯内存零写盘启动原生 macOS 27.3。

- **③ 部署脱离电脑线无损双系统**：
  > 请严格阅读并遵守本仓库的 `AGENTS.md` 与 `docs/DUALBOOT_GUIDE.md`，先做只读体检和 GPT/`efisp` 完整备份，展示变更清单与 1 分钟回滚方案并经我明确确认后，再部署 `0700` FAT32 双系统引导。

- **④ 存量用户从旧版无损升级（`v0.1.0`–`v0.4.0` → 最新版，保留全部个人数据，512 GB / 256 GB 通用）**：
  > 请严格阅读并遵守本仓库的 `AGENTS.md`、`docs/BUILD_FROM_SOURCE.md` 与 `docs/UPGRADE_GUIDE.md`，绝不要使用 `--init-data`。先用 `git fetch origin && git reset --hard origin/main` 对齐最新源码；备份我的 `p17 unixnu_esp` 后，用 `scripts/prepare_runtime_inputs.py import-from-esp` 3 秒导入我现有的 `.gpuaddon`/`.trustcache`/`scratch-data.img`（免编 Mesa/Rust），运行 `scripts/build_and_audit.sh` 编译新版 `out/opd2515-stage6b.img`，经我确认后通过 `OPDTouchControl → 系统更新` 或 `scripts/prepare_esp_upgrade.py` 写入 `next` 槽位验证并升格（或在平板上初始化 `sudo opd-updater init-builder` 开启免电脑双槽 OTA），最后更新开源随行套件。

- **⑤ 一键采集现场、补齐触发操作并上报 GitHub Issue（100% 只读）**：
  > 请严格遵守 `AGENTS.md` 与 `.agents/skills/opd2515-report-issue/SKILL.md`（仅只读，绝不写盘、绝不未经我确认自动发帖）。用 `python3 scripts/report_issue.py --json` 采集我这台平板的脱敏现场日志（可现场复现的问题请开启 `--repro` 录制 T0→T1 增量，构建报错请用 `--build-env`），向我补齐触发操作步骤、先做本地自诊与 GitHub 查重，并展示脱敏草稿预览，经我确认后再通过 `gh` 一键提交（或打开预填好的 GitHub Issue 表单）。

---

## 核心亮点

1. **纯触控 + 主动笔的掌上 macOS 生态（无需外接键鼠）**：原生 5 点直触 + 解锁原生「系统设置 → 触控板」11 项多指手势（四指双击毫秒切换）；Liquid Glass 虚拟键盘（6KRO / 悬浮迷你 / 竖屏全宽 / 终端快捷键栏 / 长按变 2D 光标板）+ Rime 中文输入法 + **OPPO Pencil 3 主动笔与磁吸无线充** + 大按钮 PIN / 3×3 手势锁屏 + 四向 IMU 零拷自动旋屏。
2. **2.5K 144Hz OLED 视网膜屏 + 真息屏休眠**：`60/90/120/144 Hz` 动态热切、原生控制中心 OLED 亮度滑块、Display P3 广色域持久化 + True Tone + HBM，以及 DSI PHY v7.2 5-lane ULPS 真息屏（息屏低至 `539 mW`）与零闪屏电源键秒醒。
3. **满血旗舰硬件 + 苹果生态**：骁龙 8 Gen 5（8 核 Oryon + ARMv8 硬件加密）、Adreno 829 Metal（120 Hz 深度降温稳帧）、Iris 4 全格式含 AV1 10-bit 600 fps 硬解、UFS 4.0（`73,648 IOPS` / `1,079 MB/s`，306 GiB 持久 Data 卷 + ROSV 原生支持 Xcode CLT）、WCN7750 Wi-Fi（WPA3 H2E / HE80 / 定位 / 自恢复）+ **原生 AirDrop** + 原生蓝牙 + **SuperVOOC 67W & 第三方 USB-PD PPS 双快充** + **前后双摄像头 & 后置手电筒** + **USB-C DisplayPort Alt-Mode 原生外接双屏（含 DP 音频 / Type-C 数字音频 / 有源 PD 扩展坞边充边用）**。
4. **零写盘尝鲜 + 脱线无损双系统**：支持 `fastboot boot` 零写盘纯内存体验，也支持 LUN0 独立 `512 MiB` 双槽位 ESP——出门不带线，开机按住「音量上键」即可在 macOS 27.3 与原厂 Android 间自由切换。

---

## 全量适配硬件与功能 · 100% 实机直出截图画廊

> 以下 **20+ 张实机截图全部采集自实机运行的 OPPO Pad Mini（BOE 2.5K 144Hz OLED 帧缓冲原生直出，无裁剪、零 P 图）**。

### 1. 原生系统身份与旗舰算力基座（Snapdragon 8 Gen 5 · 8 核 Oryon · 10.31 GB LPDDR5X）

| 原生「关于本机」与桌面总览 | 系统设置 · 通用 → 关于（`OPPO Pad Mini 8.8-inch, 2026` & `PROLED XDR`） |
| :---: | :---: |
| ![关于本机](assets/screenshots/01-hero-about-this-mac.png) | ![通用关于](assets/screenshots/01b-general-about-proled-xdr.png) |
| **OPPO Pad Mini · Qualcomm Snapdragon 8 Gen 5 · 10.31 GB · macOS Golden Gate 27.3** | 完整识别 `OPPO Pad Mini (8.8-inch, 2026)` 与 `Built-in PROLED XDR Display (2520 × 1680)` |

| 系统信息 · 完整 OPPO Pad Mini 硬件身份 | 全硬件实机验证终端（Adreno 829 / ARMv8 Crypto / Iris 4 / UFS 4.0 / `smmu_err=0`） |
| :---: | :---: |
| ![系统信息](assets/screenshots/03-system-info-hardware.png) | ![实时硬件遥测面板](assets/screenshots/13-hardware-telemetry-dashboard.png) |
| 精准识别 `OPD2515_16.0.8.310(CN01)` 固件版本与 `DarwinBoot-OPD2515` 引导器 | 实时核验 8 核 Oryon 硬件加密 ISA、Adreno 829 Metal、144Hz 档位、Iris 4 与 `smmu_err=0` |

---

### 2. BOE 8.8 英寸 2.5K 144Hz OLED 视网膜屏 + macOS 27.3 原生控制中心全联动

| 系统设置 · 原生 `144 / 120 / 90 / 60 Hertz` 四档高刷 + Retina HiDPI | macOS 27.3 原生控制中心全硬件联动 |
| :---: | :---: |
| ![144Hz OLED 显示器设置](assets/screenshots/02-display-144hz-oled-hidpi.png) | ![macOS原生控制中心](assets/screenshots/09-macos-control-center-live.png) |
| **`OPPO Pad Mini 8.8 Retina` · `2520×1680` · True Tone · 原生 144Hz 菜单可选** | Wi-Fi + 蓝牙 + AirDrop「所有人」+ BOE OLED 硬件亮度滑块 + 双扬声器音量全联动 |

---

### 3. iPadOS 灵魂注入：Liquid Glass 多点虚拟键盘（横屏停靠 / 悬浮迷你 / 竖屏全宽三形态）

| 横屏停靠态 Liquid Glass 虚拟键盘 + Safari / Terminal 多窗口办公 | 悬浮迷你深色虚拟键盘（专属终端快捷键栏 `^C/^D/^L/^R/Home/End`） |
| :---: | :---: |
| ![停靠态虚拟键盘](assets/screenshots/04-ipados-keyboard-docked.png) | ![悬浮迷你虚拟键盘](assets/screenshots/05-ipados-keyboard-floating.png) |
| 0ms 零延迟直触、6KRO 无冲、Key Flicks 划键、顶部全套日常编辑快捷键 | 像 iPadOS 一样任意拖拽悬浮在屏幕角落，单手拇指敲命令行写代码毫无压力 |

| 竖屏单手掌持形态 · Safari + 全宽 Liquid Glass 虚拟键盘 | 四向自动旋屏动态演示（横屏 90° ↔ 竖屏 0° 实机帧缓冲） |
| :---: | :---: |
| ![竖屏虚拟键盘](assets/screenshots/08b-portrait-productivity-keyboard.png) | ![自动旋屏动态演示](assets/screenshots/auto-rotate-demo.gif) |
| 竖屏模式下自动重排全宽软键盘，双手握持即可像 iPad mini 一样舒适打字浏览 | ADSP 6 轴 IMU 触发零拷贝硬件旋屏，触控坐标、音量键与虚拟键盘全链路同步 |

---

### 4. Goodix GT9966 原生 5 点直触 + 解锁原生 macOS 触控板 11 项手势 + 液态玻璃控制中心

| 解锁原生「系统设置 → 触控板」（11 项全量多指手势） | 1:1 原厂清透 Liquid Glass 触控控制中心（`OPDTouchControl.app` 展开态） |
| :---: | :---: |
| ![原生触控板设置](assets/screenshots/06-native-trackpad-11-gestures.png) | ![清透液态玻璃控制中心](assets/screenshots/07-opd-liquid-glass-control-center.png) |
| 在 8.8 寸触控屏上原生解锁全套 MacBook 触控板多指手势，四指双击直触↔触控板秒切 | 无边框悬浮清透液态玻璃，直触/触控板/软键盘/锁屏/旋屏/11 项手势一站式调节 |

---

### 5. 8.8 寸自定义 Liquid Glass 触控锁屏（PIN + 九宫格手势）+ 四向自动旋屏 + 桌面双系统切换

| 自定义 Liquid Glass 大按钮 PIN 锁屏界面（横屏双栏 + 单手偏置） | 自定义 Liquid Glass 3×3 九宫格手势锁屏界面（一键切换 PIN / 手势 / 密码） |
| :---: | :---: |
| ![自定义Liquid Glass PIN锁屏](assets/screenshots/14a-lockscreen-pin.png) | ![自定义Liquid Glass 九宫格手势锁屏](assets/screenshots/14b-lockscreen-pattern.png) |
| 原生覆盖冷开机与电源键锁屏，大按钮直触输入即自动解锁系统登录钥匙串 | 专属 3×3 液态玻璃九宫格手势锁屏，支持偏左/居中/偏右单手布局与隐私模式 |

| 类 iPadOS 四向自动旋屏（6 轴 IMU + 动态音量键 + 液态玻璃旋转 HUD） | `OPDTouchControl` 底部双系统一键切换胶囊（+ 触控锁屏快捷配置） |
| :---: | :---: |
| ![四向自动旋屏与HUD](assets/screenshots/08-auto-rotate-portrait.png) | ![双系统一键切换入口](assets/screenshots/07b-opd-dualboot-controls.png) |
| 实拍「`已旋转至 竖屏 (0°) · 自动旋转开启 · 触控与音量已对齐`」清透 HUD 与四向面板 | 桌面直接点「**重启 / 切系统**」或「**GBL Fastboot**」（带二次确认，安全切回 Android） |

---

### 6. WCN7750 满血 Wi-Fi（38 信道全 DFS / 802.11ax / WPA3）+ 真·原生 AirDrop 隔空投送

| 原生「系统设置 → Wi-Fi」（WCN7750 2.4/5 GHz 满血连接与扫描） | Finder 真·原生 AirDrop 隔空投送（`OPPO Pad Mini · Everyone`） |
| :---: | :---: |
| ![Wi-Fi设置](assets/screenshots/10a-wifi-settings.png) | ![AirDrop隔空投送](assets/screenshots/10b-airdrop-finder.png) |
| 完整支持 802.11 a/b/g/n/ac/ax、38 信道含全 DFS、WPA3-SAE/PMF 与原生菜单栏图标 | 实机 `awdl0` 双向极速互传 Mac/iPhone（实测 105 MiB 文件 SHA-256 逐字节一致） |

---

### 7. 原生蓝牙（A2DP AAC + HFP 16kHz mSBC 通话麦）+ 双 TFA9866 扬声器 + 内置麦克风

| 原生「系统设置 → 声音」（双扬声器 + `OPPO Pad Mini Microphone` 实时电平） | 原生「系统设置 → 蓝牙」（可被发现为 `OPPO Pad Mini` + 耳机/iPhone 配对） |
| :---: | :---: |
| ![音频扬声器与麦克风](assets/screenshots/11a-audio-speakers-mic.png) | ![蓝牙外设](assets/screenshots/11b-bluetooth.png) |
| 双 TFA9866 立体声外放 + WCD9378 内置麦克风（右上角橙色录音灯与电平条实时响应） | 原生 `bluetoothd`，实测 TWS 蓝牙耳机 A2DP 听歌 + HFP 16kHz mSBC 语音清晰通话 |

---

### 8. PMIC-GLINK 真实电池遥测（80% 护电池）+ 306 GiB 持久化 UFS 4.0 高速存储

| 原生「系统设置 → 电池」（实时电量、健康度、24 小时充放电与亮屏曲线） | 原生「系统设置 → 存储空间」（独占 306 GiB / 328.56 GB 持久化 APFS Data 卷） |
| :---: | :---: |
| ![电池遥测](assets/screenshots/12a-battery.png) | ![UFS 4.0 持久化存储](assets/screenshots/12b-storage-ufs4.png) |
| 对接 SOCCP PMIC-GLINK，支持 `OUTPUT_SUSPEND` 80% 充电上限滞回护电池与 539mW 息屏 | UFS 4.0 Legacy SDB `QD=16` + SPI 265 中断并发，实测 `73,648 IOPS` / `1,079 MB/s` |

---

## 硬件与系统能力适配总览表

| 子系统 | 芯片 / 硬件规格 | 状态 | 实机实证能力 |
|---|---|:-:|---|
| **CPU & 安全加密** | Qualcomm SM8845P（8 核 Oryon，最高 `3.80 GHz`） | 已完备 | 8 核 SMP、SCMI 调频、PSCI C4（+ CL5 深睡底座，默认关）、ARMv8 `AES/PMULL/SHA1/SHA256`、TSENS 49 路温控 |
| **内存** | 12 GB LPDDR5X | 已完备 | macOS 可用 **`10.31 GiB`**，原生识别 `LPDDR5X` |
| **GPU 图形加速** | Qualcomm Adreno 829 (`gen80900`) | 已完备 | 原生 Metal 桌面、`NativeAdrenoMetal`（`IOSurface` 500 ms 缓存 + 内联编码 + 231 条共享 Shader Cache）、AGX RT-NC 零 `dc civac`、0.3 ms GMU IFPC，稳锁 **120 Hz** 深度降温 |
| **屏幕与亮度** | BOE XN254 8.8" `1680×2520` OLED | 已完备 | **`60/90/120/144 Hz` 动态热切**、**原生控制中心/系统设置 OLED 亮度滑块（#8）**、Display P3 持久化 + True Tone + HBM、四向零拷旋屏、**息屏面板真休眠 `0x28/0x10` + 5-lane DSI ULPS（`539 mW`）与零闪屏唤醒（#9）** |
| **视频硬解 / 硬编** | Qualcomm Iris 4 (`vpu40_1v`) | 已完备 | H.264 / HEVC / VP9 / **AV1 8&10-bit P010 硬解（`480–630 fps`）** + H.264/HEVC 硬编 + **HDR10 PQ / HLG BT.2020** 透传 |
| **触控、主动笔与交互** | Goodix GT9966 + OPPO Pencil 3 + `OPDTouchControl` v3 | 已完备 | 10 MHz SPI 智能休眠 + 5 点直触 + 解锁原生触控板 11 手势；**OPPO Pencil 3 主动笔 HID + MT5806 磁吸无线充 + 灵动岛 HUD**；Liquid Glass 虚拟键盘、Rime 中文输入法、6 ControlWidget、PIN/3×3 手势锁屏 |
| **Wi-Fi & AirDrop** | Qualcomm WCN7750 | 已完备 | 2.4/5 GHz 38 信道（全 DFS）、802.11ax HE80/HE160 + **RX Block Ack REO（#12）**、**WPA3-SAE H2E/PMF（#7）**、**CoreLocation 定位（#13）**、**WPSS 自恢复（#10）** + **原生 AirDrop (`awdl0`)** |
| **蓝牙与音频** | WCN7750 BT + 双 TFA9866 + WCD9378 | 已完备 | 原生 `bluetoothd`（A2DP AAC + HFP 16 kHz mSBC 通话麦）、立体声外放、内置麦克风、实体电源/动态音量键 |
| **传感器中枢** | ADSP SSC（IMU / ALS / 霍尔 / 地磁） | 已完备 | 四向自动旋屏 + 屏下光感自动亮度 + 霍尔磁吸皮套合盖息屏/唤醒 + 3 轴地磁 |
| **电池、双协议快充与 RTC** | PMIC-GLINK + 双 `SC8547D` + PMK8550 RTC | 已完备 | **SuperVOOC v5 原厂快充（最高 67W）+ 第三方 USB-PD PPS 双电荷泵直充 / Fixed 9V/12V 回退（#14）** + 80% 护电池上限 + 跨重启硬件 RTC |
| **存储、系统与诊断** | 512 GB UFS 4.0（LUN0） | 已完备 | `QD=16` GIC 并发（**`73,648 IOPS` / `1,079 MB/s`**）、306 GiB 持久 Data 卷、**ROSV 共享空间 + `/Library/Apple` 自动迁移（#4，支持 Xcode CLT / `.pkg`）**、脱线双系统、`512 KiB klog` 黑匣子与 `collect_logs.py` |
| **USB-C 外接屏、扩展坞与音频** | DWC3 xHCI + QMP DP Alt-Mode + UCSI 2.1 | 已完备 | **USB-C DisplayPort 原生外接双屏（含 DP 音频）** + **`AppleUSBAudio` USB-C 数字耳机/声卡** + **有源 PD/DP 扩展坞无 5V 升压自动 Host 边充边用**；无源 OTG 默认关闭，可在 **OPPO Pad 控制中心**一键开启 5V 反向供电（无外设 10 分钟自动关闭，插电脑保持串口与 `en1` 网卡） |
| **前后双摄与手电筒** | SC1320CS 13MP + SC820CS 8MP + PM8550 Torch | 已完备 | 零固件内核 RAW10 30 fps 出流 + 原生 macOS 27.3 `CMIOExtension` 前后双摄（QuickTime / WebRTC）+ 4 档调光后置手电筒 |
| **实验性 / 路线图** | PSCI CL5 / 完整 SS3 深睡 | 演进中 | PSCI CL5 深睡底座已落盘（默认关闭）；完整 SS3 深睡持续推进中，见 [FAQ 与路线图](docs/FAQ_AND_RECOVERY.md) |

---

## 仓库发布物清单（100% 开源合规）

> **开源与版权合规说明**：本仓库与 GitHub Releases **严禁分发**包含 Apple `26C5035r` 闭源 kext/trustcache/corecrypto/Data 种子、高通/OPPO 专有固件（`gen80900_*`、`bdwlan.elf`、`regdb.bin`、`vpu40_1v.mbn`、`sensors_registry.bin`）或链接 `GPL-2.0-only`（`qcom_iris`）的预编译内核镜像（`boot.img.zst` / `kernel.macho` / `.opdpkg` / `data-*.dbr`）。请按 **[docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md)** 使用你本机提取的固件与 Apple 官方 IPSW 在本地构建 `out/opd2515-stage6b.img`。

本仓库 `releases/` 仅保留纯开源 EFI 引导器与本仓原创开源随行套件，均随附完整许可证与第三方版权声明（[`releases/LICENSE`](releases/LICENSE)、[`releases/THIRD_PARTY_NOTICES.md`](releases/THIRD_PARTY_NOTICES.md)、[`releases/efi/LICENSE`](releases/efi/LICENSE)）及 SHA-256 校验（[releases/SHA256SUMS.txt](releases/SHA256SUMS.txt)）：

| 路径 | 体积 | 说明 |
|---|---:|---|
| [`releases/efi/UniXNU.efi`](releases/efi/UniXNU.efi) / [`DarwinBoot.efi`](releases/efi/DarwinBoot.efi) / [`unixnu.toml.template`](releases/efi/unixnu.toml.template) | 113K / 60K / 1.7K | 纯开源 UEFI 引导套件（`BSD-2-Clause-Patent` / `BSD-2-Clause`，详见 [`releases/efi/LICENSE`](releases/efi/LICENSE)；`UniXNU.efi` 含 FDT-less Boot Guard 兜底；`unixnu.toml.template` 含 `[ui] scale = 4`） |
| [`releases/companion/OPDTouchControl.app.tar.zst`](releases/companion/OPDTouchControl.app.tar.zst) | ~3.0 MiB | 纯 AppKit Liquid Glass 控制中心 + **K1–K5 虚拟键盘极速响应修复** + **合规双槽 OTA v2.0（`oss_only` 在线更新 / 免电脑 `source_build` 平板本机增量编译 / 离线拖入 `boot.img`）** + 手电筒 + USB-C OTG + 首次引导 + 6 ControlWidget + 硬件监控 |
| [`releases/companion/OPDCamera-kit.tar.zst`](releases/companion/OPDCamera-kit.tar.zst) | 30 KiB | 原生 macOS 27.3 `CMIOExtension` 前后双摄插件（免 `sudo` 用户域 `install.sh`） |
| [`releases/companion/OPDUnlock-kit.tar.zst`](releases/companion/OPDUnlock-kit.tar.zst) | 203 KiB | 8.8 寸大按钮 Liquid Glass PIN & 3×3 手势锁屏解锁插件（含 `#+=` 符号层与 1 秒恢复脚本） |
| [`releases/companion/OPDPenBridge-kit.tar.zst`](releases/companion/OPDPenBridge-kit.tar.zst) | 1.3 MiB | OPPO Pencil 3 随行套件：Liquid Glass 图标、液态玻璃灵动岛 HUD、BLE 电量/磁吸态与双击侧键桥接 |
| [`releases/companion/opd-hw-check.tar.zst`](releases/companion/opd-hw-check.tar.zst) | 7.3 KiB | 零依赖硬件体检终端 CLI（`opd-hw-check --doctor` / `--json`） |
| [`tools/tablet/OPDInputMethod/`](tools/tablet/OPDInputMethod/) | 源码 | 可选 Rime 中文输入法构建脚本（用户可在本地配合 Homebrew `librime` 与 `rime-ice` 自行编译） |
| [`scripts/setup_build.sh`](scripts/setup_build.sh) · [`prepare_runtime_inputs.py`](scripts/prepare_runtime_inputs.py) · [`build_and_audit.sh`](scripts/build_and_audit.sh) | — | 一键拉取 `UniXNU` Fork、准备/校验 `runtime/`（存量用户 3 秒导入 / 新用户从零生成）并在本地构建审计 `out/opd2515-stage6b.img` |
| [`scripts/ota_local_build.py`](scripts/ota_local_build.py) · [`build_ota_manifest.py`](scripts/build_ota_manifest.py) | — | 合规双槽 OTA v2.0 构建器（免电脑平板本机增量编译 + 维护者签发 `oss-only`/`source-build` Ed25519 清单） |
| [`scripts/check_prereqs.sh`](scripts/check_prereqs.sh) · [`boot_macos.sh`](scripts/boot_macos.sh) | — | 100% 只读前置体检脚本；一键校验并纯内存 `fastboot boot` 本地构建的启动镜像（首次建盘支持 `--init-data`） |
| [`scripts/build_shngroot.py`](scripts/build_shngroot.py) · [`extract_vendor_fw.sh`](scripts/extract_vendor_fw.sh) | — | 0→1 装机工具：从 Apple 官方 `26C5035r` IPSW 构建校验 `SHNGROOT v2`；从本机 Android 提取构建期与运行期固件 |
| [`scripts/extract_esp_kit.py`](scripts/extract_esp_kit.py) · [`prepare_esp_upgrade.py`](scripts/prepare_esp_upgrade.py) | — | 脱线双系统 EFI 拆包与双槽位 ESP 宿主机 0 写盘安全升级准备脚本 |
| [`scripts/report_issue.py`](scripts/report_issue.py) · [`collect_logs.py`](scripts/collect_logs.py) · [`usb_console.py`](scripts/usb_console.py) · [`AGENTS.md`](AGENTS.md) | — | AI Agent 一键采集现场（含 `T0→T1` 复现录制）/ 自诊查重 / 隐私阻断审计 / GitHub Issue 上报器、USB-C 串口终端、AI 安全规范与 Skills |

---

## 实机适配机型与引导前置条件

### 1. 实机已验证适配机型（请严格核对！）

| 核验维度 | 实机已验证真值 | 兼容性说明 |
|---|---|---|
| **设备名称 / 型号** | **OPPO Pad Mini（`OPD2515` / 内部代号 `OP6548L1` / `ivy`）** | **唯一完成全栈实机验证机型**，严禁在其他品牌或非 SM8845P 平板上盲目引导 |
| **处理器平台** | 高通骁龙 8 Gen 5（`SM8845P` / `alor` / `canoe`，8 核 Oryon） | 依赖实机 `canoe` 设备树与 SMMU 上下文布局 |
| **内存与存储规格** | **12 GB LPDDR5X + 512 GB / 256 GB UFS 4.0** | `12+512 GB` 默认 `306 GiB` Data 种子；**`12+256 GB` 社区已实机验证 `HEALTHY`**（使用 `prepare_runtime_inputs.py build-data-seed --gib 128` 或 `96` 本地生成，详见 [FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)）；`8 GB / 16 GB` 运存请先只读核对 |
| **屏幕面板** | BOE XN254 8.8" `1680×2520 @ 60–144 Hz` OLED | 144Hz 切频、DCI-P3 与 DSI PHY v7.2 ULPS 针对该面板实测签收 |
| **实机基线固件** | **`OPD2515_16.0.8.310(CN01)`**（主实机基线）<br>兼容维护：`16.0.10.500(CN01)` | 不同 ColorOS 整包 / OTA 会覆盖高通子系统固件（WPSS Wi-Fi / 蓝牙 / ADSP / GPU / VPU 等）。项目本地已留存 `.310` 与 `.500` 两套原厂固件用于持续维护与离线比对，**实机全栈回归仍以 `16.0.8.310(CN01)`（`_a` 槽位）为主**；提交 Issue / PR 时请务必注明原厂 ColorOS 版本号与 A/B 槽位（详见 [CONTRIBUTING.md](CONTRIBUTING.md)；降级/解锁现状见 [降级解锁与 Root 教程](docs/UNLOCK_AND_ROOT_GUIDE.md)） |

> **重要须知：本仓库不分发预编译内核镜像，需先在本地构建！**  
> 本仓库不分发任何包含 Apple `26C5035r` 闭源二进制或高通/OPPO 私有固件的预编译 `boot.img` / `kernel.macho`。  
> **首次在全新 OPPO Pad Mini 上安装，请先按 [docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md) 在本地构建 `out/opd2515-stage6b.img`，再按 [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md) 完成 0→1 前置准备**（解锁 Root → 部署 GBL → 划出 `328 GiB` `p16 unixnu` → 用 `scripts/build_shngroot.py` 从 Apple 官方 `26C5035r` IPSW 构建并写入 `16.395 GiB SHNGROOT v2` → 用 `scripts/extract_vendor_fw.sh --for-build` 提取本机固件 → 首次运行一次 `bash scripts/boot_macos.sh --init-data` 初始化 `SHNGDATA`）。

### 2. 引导前置条件清单

| 序号 | 前置条件 | 首次从零装机 (0→1) | 日常内存启动 (`fastboot boot`) | 脱线双系统 (`unixnu_esp`) |
|:-:|---|:-:|:-:|:-:|
| 1 | 宿主机已安装 `zstd`、`fastboot`、`python3`（装机与双系统还需 `adb`，macOS 装机另需 `blacktop/tap/ipsw`） | 必需 | 必需 | 必需 |
| 2 | 平板确认为 **OPPO Pad Mini (`OPD2515` 512 GB / 256 GB)**、**Bootloader 已解锁**且具备 Root（KernelSU/Magisk） | 必需 | 仅需已解锁 | 必需 |
| 3 | 已部署支持 AArch64 EFI 启动的 **GBL Fastboot（仅支持 GBL，不支持 Android 原厂 Fastboot，`fastboot getvar product` 须返回 `canoe`）** | 必需 | 必需 | 必需 |
| 4 | LUN0 `p16 unixnu`（512 GB 推荐 `328 GiB`；256 GB 推荐 `150` 或 `118 GiB`）已通过 `scripts/build_shngroot.py` 写入 `16.395 GiB` macOS 27.3 (`26C5035r`) `SHNGROOT v2` 根系统盘 | 必需 | 必需 | 必需 |
| 5 | `p16` 中段持久化 `SHNGDATA` 已执行过一次 `boot_macos.sh --init-data` 完成初始化（256 GB 机型已在本地生成 `128`/`96 GiB` 种子） | 必需（仅首次） | 已完成 | 已完成 |
| 6 | 已用 `scripts/extract_vendor_fw.sh` 从本机 Android 提取 `vpu40_1v.mbn` + `sensors_registry.bin` 并拷入 macOS `/Users/macos/Library/Firmware/` | 必需（硬解/旋屏） | 已完成 | 已完成 |
| 7 | 已完成 LUN0 主/备 GPT 与 `efisp` 原始只读备份 | 强制必需 | 建议 | 强制必需 |

### 3. 一键只读检查前置条件（0 写盘，强烈建议引导前先跑！）

```bash
# 纯只读自动检测：宿主机工具 + 镜像 SHA-256 + 机型 OPD2515 + 解锁状态 + GBL(canoe) + 分区就绪度
bash scripts/check_prereqs.sh
```

> 也可以手动分项快速核验：
> - **Android 开机态（USB 调试已开）**：
>   ```bash
>   adb shell getprop ro.product.model          # 应含 OPD2515
>   adb shell getprop ro.boot.flash.locked      # 0 表示已解锁
>   adb shell su -c "ls -l /dev/block/by-name/unixnu /mnt/vendor/persist/efisp/BOOTENTRIES"
>   ```
> - **GBL Fastboot 态（仅支持 GBL Fastboot，不支持 Android 原厂 Fastboot，详细进入步骤见下方）**：
>   ```bash
>   fastboot devices                            # 应列出设备序列号
>   fastboot getvar product                     # 必须返回 canoe（确认为 GBL Fastboot，而非原厂 Android ABL！）
>   ```

### 4. 如何进入 GBL Fastboot（详细分步指南）

> **重要声明**：本项目**仅支持 GBL Fastboot**，**不支持** Android 原厂 Fastboot（请勿使用 `adb reboot bootloader`，也不要用「电源键 + 音量下键」进入原厂 ABL Fastboot）。

1. **将平板关机或重启**：先将平板彻底关机（或在系统中点击重启；如画面无响应可长按电源键 10 秒强制断电）。
2. **按住「音量上键」触发 Boot Menu**：
   - 关机状态下，**先按住「音量上键（Vol+）」不放，再按「电源键」开机**（重启时则在屏幕黑屏/刚亮起瞬间按住「音量上键」不放）。
   - 保持按住「音量上键」，直到屏幕出现黑底白字 **`Entering Boot Menu`** 提示后**立即松开所有按键**，静等约 3 秒（系统会等待松手并清空按键缓冲，防止误触菜单）。
3. **在 Boot Menu 中选择 `Enter Fastboot`**：
   - 屏幕显示 **`Boot Menu`** 后，按 **音量上 / 下键** 移动光标选中 **`Enter Fastboot`**，按 **电源键** 确认。
   - 屏幕变为黑底白字 **`FASTBOOT MODE`**，即表示已成功进入 GBL Fastboot；此时用支持数据的 USB-C 数据线连接电脑。
4. **电脑端核验确认为 GBL Fastboot**：
   - 执行 `fastboot devices` 与 `fastboot getvar product`，确认返回 **`product: canoe`** 后再运行启动脚本。

> 若平板当前已在运行本版 macOS：无需手动按实体键，直接点击桌面菜单栏 `OPDTouchControl.app` 底部的 **「GBL Fastboot」** 按钮（带二次确认），或在 USB-C 串口输入 `reboot gbl` / SSH 执行 `sysctl -w kern.opd2515_reboot_gbl=1`，约 7 秒自动直进 **`FASTBOOT MODE`**。

---

## 快速上手路径（新增用户 vs 存量用户分流）

### 路线 0：新增用户从零安装（0→1，首次必读）

如果你的平板尚未装过 macOS 27.3，请按完整 7 步可复现教程操作（覆盖降级解锁 → 分区 → 构建 `SHNGROOT v2` → 提取本机固件 → 本地源码构建 `out/opd2515-stage6b.img` → 首次 `--init-data` → 随行套件）：  
- **[docs/FIRST_TIME_INSTALL.md · 新增用户从零安装完整教程（0→1）](docs/FIRST_TIME_INSTALL.md)**  
- **[docs/BUILD_FROM_SOURCE.md · 从源码构建详细手册（含三源架构与环境依赖）](docs/BUILD_FROM_SOURCE.md)**

### 路线 U：存量用户安全升级（`v0.1.0`–`v0.4.0` → 最新版，100% 保留数据）

如果你已经在平板上运行旧版 macOS 27.3（无论 512 GB 还是 256 GB），**严禁使用 `--init-data`**！支持 **Mac 3 秒导入旧 `p17` 极速重编**、**免电脑平板本机增量编译双槽 OTA** 与 **3 秒仅更新开源套件** 三种路线：  
- **[docs/UPGRADE_GUIDE.md · 存量用户安全升级完整指南](docs/UPGRADE_GUIDE.md)**

### 阶段 1：日常零写盘内存启动（已完成阶段 0 后）

```bash
# 1. 克隆本公开仓库
git clone https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release.git
cd OPPO-Pad-Mini-macOS-Release

# 2. 按上方「如何进入 GBL Fastboot」4 步操作，待屏幕显示 FASTBOOT MODE 后用 USB-C 线连接电脑
# 3. 先做纯只读前置条件体检（0 写盘，核验 product=canoe 与镜像 SHA-256）
bash scripts/check_prereqs.sh

# 4a. 【仅全新装机第一次启动】初始化 306 GiB 持久化 SHNGDATA Data 卷（切勿日常重复执行）：
bash scripts/boot_macos.sh --init-data

# 4b. 【日常每次启动】运行一键校验 + 解压 + 纯内存启动脚本（绝不写盘、保留全部数据！）：
bash scripts/boot_macos.sh
```

> **初始系统登录凭据**：镜像内预置的初始管理员账户名与密码均为 **`macos`**（用户名：`macos`，密码：`macos`；同样适用于首次 SSH 登录与 `sudo`，建议首次进入桌面后在「系统设置 → 用户与群组」中按需修改密码）。

### 阶段 2：脱离电脑线无损双系统（出门不带线，开机一键选 Android / macOS）

完整分步说明、GPT 分区类型 **`0700` 防踩坑必读红线**、双内核保底部署以及 **1 分钟无损回滚方案**，请务必通读：
**[docs/DUALBOOT_GUIDE.md · 脱离电脑线无损双系统完整教程](docs/DUALBOOT_GUIDE.md)**

---

## 参与贡献与公开工程工作流（Contributors & AI Agents）

欢迎提交 Bug 修复、驱动改进、随行套件优化与测试！为保证 PR 质量，**所有贡献者（含 AI 编程助手）均须遵守本仓公开的工程工作流与门禁**：
- **强制规范与避坑**：[CONTRIBUTING.md](CONTRIBUTING.md) · [AGENTS.md](AGENTS.md) · [docs/DEV_WORKFLOW.md](docs/DEV_WORKFLOW.md) · [docs/HARDWARE_REFERENCE.md](docs/HARDWARE_REFERENCE.md) · [docs/LESSONS_LEARNED.md](docs/LESSONS_LEARNED.md)
- **内置 Agent Skills（`.agents/skills/`）**：[`opd2515-rca`](.agents/skills/opd2515-rca/SKILL.md)（E0–E3 证据门禁与 Skeptic 审稿）· [`opd2515-pad-gui`](.agents/skills/opd2515-pad-gui/SKILL.md)（自动化 GUI 与读屏验收）· [`opd2515-fast-bringup`](.agents/skills/opd2515-fast-bringup/SKILL.md)（0 按键探针闭环与本地缓存逆向）

---

## 风险说明与免责声明

在下载、引导或部署双系统之前，请务必完整阅读并充分评估以下风险，**确认接受并自行承担全部后果后再行操作**：

1. **解锁 Bootloader 与官方保修 / 安全特性风险**：
   - 解锁 Bootloader 会清除设备数据，可能导致官方保修失效、TEE / Play Integrity / Widevine L1 高清版权认证降级，以及部分银行/政企应用触发环境检测。
2. **机型不匹配与误操作变砖风险**：
   - 本镜像**仅实机验证适配 OPPO Pad Mini（`OPD2515` 12GB/512GB）**，切勿在其他机型或未核验硬件规格的设备上强行启动或写入分区。
   - **严禁**对 `boot_a`、`abl_*`、`xbl_*`、`efisp`（`sde88`）、`persist` 执行 `fastboot flash`、`erase` 或 `format`；部署双系统时若误将 `p17 unixnu_esp` 设为 `EF00`（而非 `0700`），将导致原厂引导配置错乱，必须严格遵守文档操作。
3. **数据丢失风险（务必先备份）**：
   - 任何涉及调整 LUN0 GPT 分区表的脱线双系统部署，均存在因断电、命令输错或扇区边界误判引发 Android `userdata` 或 macOS `Data` 卷数据丢失的风险；操作前**必须**把重要个人数据及原始 GPT/`efisp` 备份到外部电脑。
4. **研究型移植系统稳定性与硬件边界提醒**：
   - 本项目属于社区底层硬件移植，不提供商业级稳定性承诺；尽管已通过长时间压测与 `smmu_err=0` 验收，极端场景下仍可能偶发重启、应用兼容差异或耗电偏高（完整 SS3 深度休眠仍在演进中，长时间高负载请注意机身散热与电量，切勿作为唯一主力数据盘）。
5. **知识产权、开源许可与致谢**：
   - **特别致谢 [UniXNU](https://github.com/UniXNU/UniXNU)**：本项目的引导链（`UniXNU.efi`、`DarwinBoot.efi`）、`XnuPrelink`、图形栈（`AdrenoMetal` / `Adreno740` / `ArmSmmu4K` / `AdrenoPM4` / `AirNir`）及众多核心基础组件均深深建立在 **[UniXNU](https://github.com/UniXNU/UniXNU)** 及 `UniXNU-sheng`、`UniXNU-iceland` 等社区贡献者的卓越工作之上——**没有 UniXNU，就没有本项目**。
   - 本仓库默认采用 **`BSD-2-Clause-Patent`**（完整原文、原版权行、专利授权条款与标准 `DISCLAIMER` 见 [`LICENSE`](LICENSE)）；全部第三方开源组件版权声明与完整许可证文本（含 `BSD-2-Clause-Patent`、`MIT`、`BSD-2-Clause`、`GPL-2.0-only`、`APSL-2.0`、`GPL-3.0-only`）见 [`NOTICE`](NOTICE)、[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) 与 [`LICENSES/`](LICENSES/)。
   - `board/opd2515/package/qcom_iris/` 下源自 `UniXNU/QcomIris` / Linux `iris` 的 25 个文件采用 **`GPL-2.0-only`**，仅以源码形式提供、仅供用户本地个人构建使用，**禁止公开再分发链接后的组合内核镜像**。
   - 本仓库为独立社区研究项目，与 **Apple Inc.**、**OPPO**、**Qualcomm** 及上游 **UniXNU** 均无任何官方关联、授权或背书。所有脚本、文档与引导件均按“现状（AS IS）”提供，不对任何直接或间接的设备损坏、数据丢失或收益损失承担责任。
