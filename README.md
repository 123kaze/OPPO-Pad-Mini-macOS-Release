# OPPO Pad Mini (OPD2515) · 原生 macOS 27.3 掌上生产力终极发行版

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

> **不是远程桌面，不是 VNC，不是模拟器，不是套壳。**  
> 这是直接裸金属运行在高通 **骁龙 8 Gen 5（SM8845P / 8 核 Oryon）+ Adreno 829 Metal GPU + 306 GiB UFS 4.0** 上的**原生 ARM64e macOS 27.3（Golden Gate `26C5035r`）**——支持 **60/90/120/144Hz OLED 真高刷**、**原生 AirDrop 隔空投送**、**AV1 10-bit 600fps 硬件解码**、**全套类 iPadOS 液态玻璃触控/软键盘/自动旋屏/PIN 手势锁屏**，以及**脱离电脑线的无损 Android ↔ macOS 真双系统**！

[AI 一句话自动引导](#ai-agent-一句话自动引导启动) · [降级解锁与 Root](docs/UNLOCK_AND_ROOT_GUIDE.md) · [从零装机教程 (0→1)](docs/FIRST_TIME_INSTALL.md) · [安全升级指南 (→v0.2.4)](docs/UPGRADE_GUIDE.md) · [日常启动](docs/BOOT_GUIDE.md) · [无损双系统](docs/DUALBOOT_GUIDE.md) · [从源码构建](docs/BUILD_FROM_SOURCE.md) · [风险说明](#风险说明与免责声明) · [校验清单](releases/SHA256SUMS.txt)

</div>

---

## AI Agent 一句话自动引导启动

本仓库已内置面向 AI 助手的安全操作规范 **[AGENTS.md](AGENTS.md)**（强制只读体检先行、严禁盲刷关键分区、严禁 `EF00` 误设、自动核验 SHA-256 与机型）。  
克隆本仓库后，直接用 **Claude Code / Codex / Cursor / Antigravity / T3 Code** 打开本目录，复制下面**任意一句话**发给你的 AI 助手即可全自动带你完成体检与启动：

- **① 全新 OPPO Pad Mini 从零装机（0→1，构建 16.4 GiB macOS 根盘 + 提取本机固件 + 首次 `--init-data` 引导）**：
  > 请严格阅读并遵守本仓库的 `AGENTS.md` 与 `docs/FIRST_TIME_INSTALL.md`，先运行 `scripts/check_prereqs.sh` 只读体检我这台 OPPO Pad Mini (`OPD2515`) 还缺少哪些前置条件（GBL、`p16 unixnu` 分区、`16.4 GiB SHNGROOT v2` 根镜像、本机固件或首次 `SHNGDATA` 初始化）；用 `scripts/build_shngroot.py` 和 `scripts/extract_vendor_fw.sh` 带我一步步补齐（涉及分区/写盘的步骤必须先备份并征得我明确确认），全部就绪后帮我完成首次 `--init-data` 引导并部署外置固件与随行触控套件。

- **② 已完成装机后的日常零写盘纯内存启动**：
  > 请严格阅读并遵守本仓库的 `AGENTS.md`，先运行 `scripts/check_prereqs.sh` 只读检查我的电脑环境和 OPPO Pad Mini (`OPD2515`) 状态，确认 `p16 unixnu`、`SHNGROOT` 与 `GBL (canoe)` 全部就绪后，用 `scripts/boot_macos.sh` 帮我纯内存零写盘引导启动原生 macOS 27.3。

- **③ 部署脱离电脑线无损双系统**：
  > 请严格阅读并遵守本仓库的 `AGENTS.md` 与 `docs/DUALBOOT_GUIDE.md`，先执行只读前置条件体检和离线分区/efisp 完整备份，核对无误并向我展示精确变更清单与 1 分钟回滚方案、经我明确确认后，再协助我部署脱离电脑线的 `0700` FAT32 双系统引导。

- **④ 从 `v0.1.0`–`v0.2.3` 无损升级至 `v0.2.4`（保留 `SHNGROOT` 与全部 `306 GiB` 数据）**：
  > 请严格阅读并遵守本仓库的 `AGENTS.md` 与 `docs/UPGRADE_GUIDE.md`，绝不要使用 `--init-data`。先校验并解压 `v0.2.4` 镜像，带我完成纯内存 RAM 试跑；若我已部署 `p17 unixnu_esp` 脱线双系统，先完整备份 `unixnu_esp` 并用 `scripts/prepare_esp_upgrade.py` 优先写入 `next` 槽位（含全部 5 个内核组件，从 `v0.2.1` 及更早版本升级时同步替换 `DarwinBoot.efi`，保持 `stable` 不动），经我明确确认后再写入与升格；最后按需更新随行套件（推荐更新含黑匣子日志的 `OPDTouchControl.app`、安装 `opd-colorspace` Display P3 持久化守护进程与可选 `OPDInputMethod.app.tar.zst`）并完成验收。

- **⑤ 遇到问题？一键采集脱敏日志并自动定位原因（100% 只读）**：
  > 请严格遵守本仓库的 `AGENTS.md`（仅执行只读操作，绝不写盘或刷写分区）。运行 `python3 scripts/collect_logs.py` 自动探测我这台 OPPO Pad Mini 当前处于 SSH / USB-C 串口 / Fastboot 还是 Android 模式并生成脱敏诊断包 `opd2515-diag-*.zip`；如果我已把平板桌面导出的诊断包路径发给你，请先阅读其中的 `SUMMARY.md`、`hardware.json`、`sysctls.txt`、`firmware.json`、`ips-summary.txt` 与 `klog-current.log` 尾部，告诉我最可能的根因和最小安全排查步骤。

---

## 核心亮点：告别蓝牙键鼠，裸机纯触控玩转满血 2K 144Hz 掌上 macOS！

1. **无需外接蓝牙键鼠——把 iPadOS 的灵魂交互焊进桌面级 macOS 27.3，纯手指搞定全部日常操作！**
   - **裸机即满血移动生产力**：得益于全栈自研的类 iPadOS 触控生态，出门**根本不需要多背一套蓝牙键盘和鼠标**——单靠双手握持这台 8.8 寸小平板，网页浏览、多窗口办公、文件管理、AirDrop 传图、写代码敲终端、锁屏解锁与双系统切换全部指尖丝滑直达！
   - **原生 5 点电容直触 + 虚拟触控板双模秒切**：激活 macOS 27.3 原生触控体系（36pt 隐形热区、红黄绿交通灯放大、触控加宽菜单），并**解锁原生「系统设置 → 触控板」全部 11 项多指手势**，四指双击在「直触点按」与「精准触控板」之间毫秒级无缝热切！
   - **比 iPadOS 更懂生产力的 Liquid Glass 虚拟键盘**：零延迟 6 键无冲（6KRO）、停靠全宽 / 悬浮迷你双形态自由切换、Key Flicks 上划输入符号、顶部专属**日常 & 终端快捷键栏（`⌘C/V`、`^C/^D/^L/^R/Home/End`）**、任意按键长按变身 **2D 触控板精准移动光标**、密码框零权限自动弹出！
   - **四向全自动硬件旋屏（`0° / 90° / 180° / 270°`）**：ADSP SSC 6 轴 IMU 驱动，四向 100% 零拷贝硬件直出，**触控坐标 + 实体音量键方向随握持角度自动对齐**，附带清透液态玻璃旋转提示 HUD！
   - **8.8 寸大按钮 Liquid Glass PIN & 九宫格手势锁屏解锁**：原生覆盖冷开机与电源键锁屏，支持左/中/右单手偏置与手势隐私模式，解锁即自动解锁系统登录钥匙串！
   - **1:1 Apple 原厂级清透 Liquid Glass 控制中心（`OPDTouchControl.app`）**：无边框悬浮液态玻璃面板，一键掌控触控、软键盘、锁屏、旋屏、手势与双系统重启！

2. **2.5K 144Hz OLED 掌上视网膜神屏——丝滑到犯规**
   - 8.8 英寸 BOE XN254 OLED，`1680×2520 / 2520×1680` 点对点 `2.0× / 2.5×` 原生 Retina HiDPI。
   - **原生系统设置可选 `60 / 90 / 120 / 144 Hertz` 四档真硬件高刷动态热切**！
   - 原生 **DCI-P3 广色域（`OPPO Pad Mini 8.8 Retina`）+ True Tone + HBM 高亮模式 + 3nm DSI PHY v7.2 硬件 ULPS（息屏待机功耗低至 `539 mW`）**。

3. **满血旗舰硬件全家桶——不是能开机，是能当主力机猛干活**
   - **CPU**：高通骁龙 8 Gen 5（SM8845P）8 核 Oryon 异构 SMP（最高 `3.80 GHz` 睿频 + **ARMv8 硬件加密 ISA `AES / PMULL / SHA1 / SHA256`** + PSCI C4 + TSENS 49 路温控）。
   - **GPU**：**Adreno 829** 原生 Metal 硬件加速桌面 + DCVS 动态调频 + IFPC 智能休眠。
   - **视频引擎**：**Iris 4 全格式电影级硬件编解码**——H.264 / HEVC / VP9 / **AV1 8-bit & 10-bit P010 零拷贝硬解飙至 `480–630 fps`** + H.264/HEVC 硬件编码 + **HDR10 PQ / HLG BT.2020** 色彩元数据透传！
   - **高速存储**：UFS 4.0 `QD=16` GIC 中断并发，实测 **`73,648 IOPS` / `1,079 MB/s`**，独占 **`306 GiB` 持久化 APFS `Data` 卷**！
   - **苹果生态打通**：WCN7750 2.4/5 GHz 38 信道（全 DFS + 802.11ax HE80/HE160 + WPA3-SAE/PMF）+ **真·原生 AirDrop 隔空投送（`awdl0`）** + 原生蓝牙（A2DP AAC + **HFP 16 kHz mSBC 通话麦**）+ 双 TFA9866 立体声扬声器 + WCD9378 内置麦克风！
   - **贴心硬件细节**：PMIC-GLINK 真实电池遥测 + **80% 充电上限滞回护电池** + 屏下光感 `tcs3720` 自动亮度 + 霍尔磁吸皮套合盖息屏/开盖唤醒 + PMK8550 硬件 RTC 跨重启精准时钟！

4. **脱离电脑线真·无损双系统**
   - 既支持 **`fastboot boot` 零写盘纯内存启动**（一条命令 10 秒尝鲜，重启秒回原厂 Android），也支持 **LUN0 独立 `512 MiB` 双内核 ESP 无损双系统**——出门不带一根线，开机按住「音量上键」即可在 **macOS 27.3** 与 **原厂 Android** 之间自由穿梭！

---

## 全量适配硬件与功能 · 100% 实机直出截图画廊

> 以下 **20+ 张实机截图全部采集自最新 `06ddc4a` 实机运行的 OPPO Pad Mini（BOE 2.5K 144Hz OLED 帧缓冲原生直出，无刘海、无裁剪、零 P 图）**，逐一印证每一项已适配的硬件与 iPadOS 级交互能力。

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

| 子系统 | 芯片 / 硬件规格 | 当前状态 | 实机实证亮点 |
|---|---|:-:|---|
| **CPU & 安全加密** | Qualcomm SM8845P（8 核 Oryon，最高 `3.80 GHz`） | 已完备 | 8 核 SMP、SCMI 调频、PSCI C4、**ARMv8 `AES/PMULL/SHA1/SHA256` 硬件指令**、TSENS 49 路温控 |
| **内存** | 12 GB LPDDR5X | 已完备 | macOS 可用 **`10.31 GiB`**，完整识别 `LPDDR5X` |
| **GPU 图形加速** | Qualcomm Adreno 829 (`gen80900`) | 已完备 | 原生 Metal 硬件加速桌面、`NativeAdrenoMetal`（IO 一致性 `cc=7`、零 `dladdr` 缓存、231 条 `primelist` 共享 Shader Cache）、全场景稳锁 **120 Hz**（`glass_blur 118.3 fps`）、DCVS + IFPC |
| **屏幕显示** | BOE XN254 8.8" `1680×2520` OLED | 已完备 | **`60/90/120/144 Hz` 动态热切**、DCI-P3 广色域、True Tone、HBM、`2.0×/2.5×` Retina HiDPI、四向零拷旋屏、**DSI PHY v7.2 ULPS 息屏 `539 mW`** |
| **视频硬解 / 硬编** | Qualcomm Iris 4 (`vpu40_1v`) | 已完备 | **H.264 / HEVC / VP9 / AV1 8&10-bit P010 硬解（`480–630 fps`）** + H.264/HEVC 硬编 + **HDR10 PQ / HLG BT.2020** 透传 |
| **触控与手势** | Goodix GT9966 32×48 互电容 HBP | 已完备 | **10 MHz SPI `122 Hz` 轮询** + 分水岭/椭圆掌托与边缘误触抑制 + **原生 macOS 27.3 5 点直触** + 解锁原生触控板设置（11 项手势）+ 四指双击双模热切 |
| **iPadOS 交互套件** | `OPDTouchControl.app` v3.0 + `OPDUnlock` + `opd-hw-check` | 已完备 | **iPadOS 27 物理级虚拟键盘**（QuickType / 分裂键盘 / 82 变体 / 28 Flick / 36 键桌面组合键）+ **6 枚原生 ControlWidget** + **13 子系统硬件监控主窗口** + **大按钮 PIN & 3×3 手势锁屏** |
| **Wi-Fi & AirDrop** | Qualcomm WCN7750 | 已完备 | 2.4/5 GHz 38 信道（含全 16 个 DFS）+ 802.11ax HE80/HE160 + WPA3-SAE/PMF + **真·原生 AirDrop (`awdl0`)** |
| **蓝牙** | Qualcomm WCN7750 BT | 已完备 | 原生 `bluetoothd`、A2DP AAC 立体声 + **HFP 16 kHz mSBC 通话麦** + 跨重启自动回连 |
| **扬声器与麦克风** | 双 TFA9866 功放 + WCD9378 | 已完备 | 原生立体声外放 + 内置麦克风 + 实体音量/电源键（含 `Power+Vol±` 硬件调光） |
| **传感器中枢** | ADSP SSC（`icm456xx` / `tcs3720` / `bu52053nvx` / `ak09919`） | 已完备 | **四向自动旋屏** + 屏下光感自动亮度 + **霍尔磁吸皮套合盖息屏/唤醒** + 3 轴地磁 |
| **电池、快充与时钟** | PMIC-GLINK + 双 `SC8547D` / `WAS4783` + PMK8550 RTC | 已完备 | **SuperVOOC v5 原厂快充**（默认 `opd-fastchg=61`，最高 67W 单调降流曲线 + 主机 fail-closed 护栏）+ **80% 充电上限滞回护电池** + 跨冷启硬件实时时钟 |
| **存储与双系统** | 512 GB UFS 4.0（LUN0） | 已完备 | `QD=16` GIC 中断并发（**`73,648 IOPS` / `1,079 MB/s`**）+ 306 GiB 持久 Data 卷 + **脱离电脑线无损双系统** |
| **后续路线图** | USB-C Host/DP、真深度休眠、USB-PD/PPS、主动笔、摄像头 | 规划中 | 详见 [FAQ 与路线图](docs/FAQ_AND_RECOVERY.md) |

---

## 仓库发布物清单

所有二进制发布件均附带完整 SHA-256 校验（见 [releases/SHA256SUMS.txt](releases/SHA256SUMS.txt)）：

| 路径 | 体积 | 说明 |
|---|---:|---|
| [`releases/opd2515-macos-27.3-boot.img.zst`](releases/opd2515-macos-27.3-boot.img.zst) | ~44.8 MiB | **完整 Header v0 RAMDisk 启动镜像（v0.2.4）**（解压后 `184 MiB`），含全程 120 Hz 零降帧深度降温与 `AdrenoMetal` Phase 3 图形栈减负、Wi-Fi WPSS 故障自愈 + WPA3 SAE + CoreLocation 定位 + RX BA REO/HE80、ROSV 共享空间与 CLT/.pkg 修复（#4）、USB-C Host/OTG 底座、PSCI CL5 深度休眠底座与 512 KiB `klog` 诊断环 |
| [`releases/efi/UniXNU.efi`](releases/efi/UniXNU.efi) | 109 KiB | 脱离电脑线纯 UFS 双系统引导器（带联机 RAMDisk 优先防回归补丁） |
| [`releases/efi/DarwinBoot.efi`](releases/efi/DarwinBoot.efi) | 50 KiB | **更新（v0.2.2）** DarwinBoot AArch64 EFI 驱动（新增 `0002` 纯 UFS 冷启自动初始化高通 UEFI USB 控制器） |
| [`releases/efi/unixnu.toml.template`](releases/efi/unixnu.toml.template) | 1.5 KiB | 双内核保底菜单模板（`Stable` + `Next / Canary`） |
| [`releases/companion/OPDTouchControl.app.tar.zst`](releases/companion/OPDTouchControl.app.tar.zst) | 853 KiB | **更新（v0.2.4）** 清透 Liquid Glass 控制中心 + 6 枚原生 ControlWidget + 独立硬件监控 + Apple HI 虚拟键盘 + **后台轻量黑匣子日志记录与脱敏诊断包导出 UI** + 旋屏窗口适配 + 双系统切换 App |
| [`releases/companion/opd-hw-check.tar.zst`](releases/companion/opd-hw-check.tar.zst) | 7.3 KiB | 零依赖硬件体检终端 CLI（`opd-hw-check --doctor` / `--json`，核验 13 子系统、49 路 TSENS 与 `smmu_err`） |
| [`releases/companion/OPDUnlock-kit.tar.zst`](releases/companion/OPDUnlock-kit.tar.zst) | 203 KiB | **更新（v0.2.2）** 8.8 寸大按钮 Liquid Glass PIN & 3×3 手势锁屏解锁插件（新增 `#+=` 二级符号层）+ 守护进程 + 1 秒紧急恢复脚本 |
| [`releases/companion/OPDPenBridge-kit.tar.zst`](releases/companion/OPDPenBridge-kit.tar.zst) | 30.7 KiB | OPPO Pencil 3 随行伴侣包（已签名 `OPDPenBridge.app` + LaunchAgent plist）：液态玻璃灵动岛 HUD、BLE 电量/磁吸态与双击侧键桥接 |
| `OPDInputMethod.app.tar.zst`（仅 GitHub Release Assets） | 39.1 MiB | **更新（v0.2.3）** 自包含 `InputMethodKit` + `librime` + 预编译 `rime-ice`（雾凇拼音）中文输入法（新增输入法菜单「显示/隐藏虚拟键盘」开关，与新版虚拟键盘 IPC 联动） |
| [`scripts/check_prereqs.sh`](scripts/check_prereqs.sh) | — | **100% 只读前置条件一键体检脚本**（核验宿主机工具、SHA-256、机型 `OPD2515`、解锁状态、GBL `canoe`、`p16 unixnu` 容量/`SHNGROOT`/`SHNGDATA` 就绪度） |
| [`scripts/build_shngroot.py`](scripts/build_shngroot.py) | — | **零依赖 `16.395 GiB SHNGROOT v2` 根系统镜像一键构建与哈希强校验脚本**（直接对接 Apple 官方 `26C5035r` IPSW，自动校验 6 项 `kernel.macho.vroot` 签名哈希） |
| [`scripts/extract_vendor_fw.sh`](scripts/extract_vendor_fw.sh) | — | **只读本机外置固件一键提取脚本**（从你自己的原厂 Android 提取 `vpu40_1v.mbn` 视频硬解固件并调用 [`pack_sensors_registry.py`](scripts/pack_sensors_registry.py) 打包含原厂校准的 `sensors_registry.bin`） |
| [`scripts/boot_macos.sh`](scripts/boot_macos.sh) | — | 一键校验 SHA-256 + 解压 + 检测 GBL Fastboot 就绪 + 纯内存 `fastboot boot` 脚本（支持首次建盘专用 `--init-data`，由 [`patch_bootimg_args.py`](scripts/patch_bootimg_args.py) 安全生成临时 `data-reset=1` 镜像） |
| [`scripts/extract_esp_kit.py`](scripts/extract_esp_kit.py) | — | 零依赖 Python 提取脚本：从启动镜像一键拆出脱线双系统 `UniXNU.efi` 与 FAT32 Payloads |
| [`scripts/prepare_esp_upgrade.py`](scripts/prepare_esp_upgrade.py) | — | **双槽位 ESP 安全升级准备脚本**（纯宿主机 0 写盘：拆出 `kernel-next/stable` 5 件套、生成 `SHA256SUMS` 并仅更新目标槽位的 `unixnu.toml` `args`） |
| [`scripts/usb_console.py`](scripts/usb_console.py) | — | USB-C CDC-ACM 串口日志监控与热调试工具 |
| [`AGENTS.md`](AGENTS.md) | — | AI Agent 专属安全操作规范（配合上方「一句话提示词」实现全自动只读体检、从零装机与安全引导） |

---

## 实机适配机型与引导前置条件

### 1. 实机已验证适配机型（请严格核对！）

| 核验维度 | 实机已验证真值 | 兼容性说明 |
|---|---|---|
| **设备名称 / 型号** | **OPPO Pad Mini（`OPD2515` / 内部代号 `OP6548L1` / `ivy`）** | **唯一完成全栈实机验证机型**，严禁在其他品牌或非 SM8845P 平板上盲目引导 |
| **处理器平台** | 高通骁龙 8 Gen 5（`SM8845P` / `alor` / `canoe`，8 核 Oryon） | 依赖实机 `canoe` 设备树与 SMMU 上下文布局 |
| **内存与存储规格** | **12 GB LPDDR5X + 512 GB UFS 4.0** | 其他存储/内存版本（如 256 GB / 16 GB）的 DDR 窗口或 LUN0 分区偏移可能存在差异，操作前请先只读核对 |
| **屏幕面板** | BOE XN254 8.8" `1680×2520 @ 60–144 Hz` OLED | 144Hz 切频、DCI-P3 与 DSI PHY v7.2 ULPS 针对该面板实测签收 |
| **实机基线固件** | `OPD2515_16.0.8.310(CN01)` | **官方 ColorOS 助手支持直接降级回退的版本**（实机正是由 ColorOS 17 降级至此版本完成 BL 解锁、GBL 部署与永久 KernelSU Root，详见 [降级解锁与 Root 教程](docs/UNLOCK_AND_ROOT_GUIDE.md)） |

> **重要须知：单靠 `184 MiB` 启动镜像无法直接开机！**  
> 本仓库发布的 `opd2515-macos-27.3-boot.img`（`184 MiB`）仅包含引导器、XNU 内核、硬件驱动、Turnip GPU 插件与空白 `306 GiB` Data 稀疏种子，**不含 Apple 版权所有的 `16.395 GiB` macOS 27.3 操作系统本体**。  
> **首次在全新 OPPO Pad Mini 上安装，必须先按 [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md) 完成 0→1 前置准备**（解锁 Root → 部署 GBL → 划出 `328 GiB` `p16 unixnu` → 用 `scripts/build_shngroot.py` 从 Apple 官方 `26C5035r` IPSW 构建并写入 `16.395 GiB SHNGROOT v2` → 用 `scripts/extract_vendor_fw.sh` 提取本机视频/传感器固件 → 首次运行一次 `bash scripts/boot_macos.sh --init-data` 初始化 `306 GiB SHNGDATA`）。

### 2. 引导前置条件清单

| 序号 | 前置条件 | 首次从零装机 (0→1) | 日常内存启动 (`fastboot boot`) | 脱线双系统 (`unixnu_esp`) |
|:-:|---|:-:|:-:|:-:|
| 1 | 宿主机已安装 `zstd`、`fastboot`、`python3`（装机与双系统还需 `adb`，macOS 装机另需 `blacktop/tap/ipsw`） | 必需 | 必需 | 必需 |
| 2 | 平板确认为 **OPPO Pad Mini (`OPD2515` 512 GB)**、**Bootloader 已解锁**且具备 Root（KernelSU/Magisk） | 必需 | 仅需已解锁 | 必需 |
| 3 | 已部署支持 AArch64 EFI 启动的 **GBL Fastboot（仅支持 GBL，不支持 Android 原厂 Fastboot，`fastboot getvar product` 须返回 `canoe`）** | 必需 | 必需 | 必需 |
| 4 | LUN0 `p16 unixnu`（`>= 327.01 GiB`，推荐 `328 GiB`）已通过 `scripts/build_shngroot.py` 写入 `16.395 GiB` macOS 27.3 (`26C5035r`) `SHNGROOT v2` 根系统盘 | 必需 | 必需 | 必需 |
| 5 | `p16` 中段 `306 GiB` `SHNGDATA` 已执行过一次 `bash scripts/boot_macos.sh --init-data` 完成持久化初始化 | 必需（仅首次） | 已完成 | 已完成 |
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

## 快速上手路径

### 阶段 0：全新 OPPO Pad Mini 从零安装（首次必读，只需做一次）

如果你的平板是刚解锁的新机（还没有 `p16 unixnu` 分区和 `16.4 GiB` macOS 系统盘），请先按完整 7 步教程操作（仓库已内置自动化构建与哈希校验脚本）：
**[docs/FIRST_TIME_INSTALL.md · 从零安装与 100% 可复现前置教程（0→1）](docs/FIRST_TIME_INSTALL.md)**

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
   - 本项目属于社区底层的硬件移植与前沿探索，不提供任何商业级稳定性承诺；尽管已实机通过长时间压测与 `smmu_err=0` 验收，仍可能在极端场景下出现偶发重启、应用兼容差异或耗电偏高（真深度休眠、快充协议与 USB-C Host 仍在持续演进中，长时间高负载请注意机身散热与电量，切勿将其用于关键任务或唯一主力数据盘）。
5. **知识产权与免责声明**：
   - 本仓库为独立技术研究与个人极客分享，与 **Apple Inc.**、**OPPO** 及 **Qualcomm** 均无任何官方关联、授权或背书。所有脚本、文档与引导件均按“现状（AS IS）”提供，不对任何直接或间接的设备损坏、数据丢失或收益损失承担责任。
