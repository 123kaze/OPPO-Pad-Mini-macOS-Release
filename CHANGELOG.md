# 版本更新日志 / Changelog

完整二进制发布包与 SHA-256 校验清单见 [GitHub Releases](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases) 与 [releases/SHA256SUMS.txt](releases/SHA256SUMS.txt)。  
从任意旧版本（`v0.1.0`–`v0.3.2`）升级均 100% 保留个人数据（512 GB 与 12+256 GB 机型通用，升级时**严禁**使用 `--init-data`），详细步骤见 **[docs/UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md)**。

---

## [`v0.4.0`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.4.0)（当前最新）

- **前后双摄像头 + 后置手电筒全链路落地（A5.1–A5.4）**（`8a205a3` / `3229fdb` / `33cd812` / `561d9f1` / `b226220`）：
  - **PM8550 后置闪光灯/手电筒**：支持 4 档调光、熄灭零漏电与 `OPDTouchControl` UI 一键开关；
  - **零固件双摄 RAW10 内核出流**：前摄 8 MP（`SC820CS`）与后摄 13 MP（`SC1320CS`）经 CSIPHY/CSID/TFE0 + SMMU 共享环稳定 30 fps 出流，消除 CSID/WM23 停顿并启用 4-slice 并行 ISP；
  - **原生 macOS 27.3 `CMIOExtension` 双摄 Provider**（`releases/companion/OPDCamera-kit.tar.zst`）：RAW10→NV12 + AWB + 四向旋正与 720p/480p BT.709 格式，免 `sudo` 用户域 `LaunchAgent` 冷启自动注册前后双摄，兼容 QuickTime Player 与浏览器 WebRTC，关流后自动归零断电。
- **原生双槽 OTA 系统更新系统（OTA M1–M4 + FDT-less Boot Guard）**（`1552fac` / `6181d09` / `a02dbfa` / `8570f5c` / `b58b254` / `36e2582` / `ddc4928` / `b6497c9`）：
  - **租约受控 `p17 unixnu_esp` 安全写窗口**：开机默认只读 `IOMedia`，仅在受超时租约保护的更新窗口内放行写入并自动回锁；
  - **Ed25519 签名 OTA 引擎与 Liquid Glass 系统更新界面**：新增 `opd-updater` / `opd-updaterd`（内嵌于新版 `OPDTouchControl.app`）与「系统更新」页签，支持在线查新、差异组件下载或拖入离线 `.opdpkg`/`.img` 写入 `macos-next` 试飞槽位，重启验证通过 `Opd2515BootGuard` 后一键晋升 `macos-stable`；
  - **FDT-less Boot Guard 兜底**：更新 `releases/efi/UniXNU.efi`（`115,712 B`，`UniXNU@4af0386`），为无 FDT 的 BDS 引导路径补齐 `qcom-sm8845` SPMI v8 Boot Guard 兜底。
- **原生 117 px 四角圆角、自适应菜单栏与鼠标四角防越界**（[#18](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/18) by [@NEORUAA](https://github.com/NEORUAA)）：
  - 启用 `artwork-device-subtype = 1986`、`has-round-cornered-mac-display = 1` 与 CoreUI/SkyLight/MenuBarAgent/AppKit `text_fixups`（32/32），屏蔽 `part=9` 灵动岛避免黑边裁剪与触控比例偏移；
  - 四方向旋转与各 HiDPI 挡位下物理圆角恒定 **117 px**（`58.71 pt @ 2x`），竖屏菜单栏 `62 pt` 对齐顶部挖孔、横屏 `40 pt` + 左右对称 `±31 pt` 边距（外接直角屏保持 `30 pt`），修复 ATLM 鼠标四角防越界让光标顺物理圆角滑动。
- **「照片」应用启动闪退与 iCloud 同步卡住修复**（[#19](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/19) & [`AdrenoMetal#2`](https://github.com/GuangYiDing/AdrenoMetal/pull/2) by [@hikkiflove](https://github.com/hikkiflove)）：
  - 移植 `AppleKeyStoreState#4` 的 macOS 系统钥匙串句柄 `-6` 分类识别（selector 17/35），修复 `dasd` 初始 Class C 状态缺失导致「照片」长期停留在「与 iCloud 同步」的问题；
  - 在 `AdrenoMetal`（`d7451d4`）针对 `com.apple.Photos` 的 `MTKView.setColorPixelFormat:` 将不支持的 `BGR10_XR (554)` 回退为 `BGRA8Unorm (80)`，根治启动「照片」立即抛出 `CAMetalLayerInvalid` 闪退。
- **GPU / 视频显示与 Wi-Fi 关键稳定性修复**：
  - **QuickTime High 画质 3 帧闪烁根治**（`82a5d49` / `AdrenoMetal@cc2c1aa`）：GPU 写入 `IOSurface` 完成时自动递增 `IOSurfaceGetSeed()`，彻底消除 WindowServer YCbCr 缓存复用旧帧导致的反复闪烁；
  - **Wi-Fi 2.4 GHz HE20 防 WPSS 崩溃**（`2d6d338`）：2.4 GHz HE20 改用 `MODE_11AX_HE20_2G (21)` 避免固件断言；
  - **`gbl_root_canoe` 独立 Fork 迁移**（`ff23b58`）：`efisp` 补丁迁入 `GuangYiDing/gbl_root_canoe`（`opd2515` 分支）。

---

## [`v0.3.2`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.3.2)

- **对齐原厂策略的 USB-C OTG 运行时开关与首次引导**（`9e4013f`）：
  - 冷启默认关闭（零启动写入，插电脑自动保持 USB-C CDC-ACM 串口与 `en1` 虚拟网卡即插即用）；
  - 在 `OPDTouchControl.app` 菜单栏弹窗、「电源与系统」设置页及首次安装引导新增一键 **USB-C OTG** 开关（默认 USB 2.0 稳定模式 + 受保护 5V 反向供电，外接键鼠/扩展坞不限时长，无外设闲置 10 分钟自动关闭，可选登录后自动恢复与实验性 USB 3.x）。
- **脱线双系统体验优化与双槽位 Boot Guard**（`ac7f174` + `UniXNU@b44d34c`，Closes [#5](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/5)）：
  - `unixnu.toml.template` 补齐 `[ui] scale = 4`，`1680×2520` 竖屏一屏完整显示全部 4–5 个启动项不再截断；`scripts/prepare_esp_upgrade.py` 新增 `--set-ui-scale 4`；
  - 新增 **`0x3e` 0 按键单次切回原厂 Android**（`efisp` `0001` 补丁 `sfb-oneshot=0x3d,0x3e` + 内核 `0036` 补丁 `reboot android` / `kern.opd2515_reboot_gbl=2` + `OPDTouchControl` 提示文案），配合新版 `BDS.efi` 时不改动已保存的 BDS 默认启动项；
  - 新增基于 PMK8550 `sdam@7100@0xb8..0xbb` 的 **双槽位 Boot Guard 自动回退**（`UniXNU.efi` 连续 2 次未进入桌面自动回退 `macos-stable` + 内核 `Opd2515BootGuard` 预 `WindowServer` 看门狗 + `prepare_esp_upgrade.py --enable-boot-guard`，旧版 `UniXNU.efi` 保持 100% 向后兼容）。
- **12+256 GB 机型一等文档支持与公开文档对齐**：
  - 全套装机/升级/双系统指南（`FIRST_TIME_INSTALL.md`、`UPGRADE_GUIDE.md`、`DUALBOOT_GUIDE.md`、`BOOT_GUIDE.md`）补齐 **12+256 GB** 与 512 GB 并列方案，并补充 `0x3d` GBL Fastboot 极速更新 `p17 unixnu_esp` 快车道；
  - `docs/FAQ_AND_RECOVERY.md` 路线图表同步对齐当前实测真值（USB-C OTG UI、PD-PPS/Fixed 快充、息屏 `539 mW` ULPS 基线）。

---

## [`v0.3.1`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.3.1)

- **虚拟触控板指针抖动与悬停漂移根治**（`de3989f`）：修复 GT9966 HBP 质心硬阈值阶跃（5×5 连续软底噪权重）、收紧 1-Euro 滤波静止截止频点（`alpha_d=0.25`、`minAlpha=72/256`）并新增纯整型 Q8 二维速度自适应滑动锚点稳定器，实机 E3 A/B 验收单指/三指悬停多余漂移 `-100%` 且快慢滑响应 0 滞后。
- **OPD 系列首次安装引导与 Liquid Glass 统一图标**（`6993d2e` / `9fd2c04` / `8cef608`）：新增 Apple Setup Assistant 风格 Liquid Glass 首次安装引导（矢量连笔 `hello / 你好` 书写动效、7 屏横竖屏无接缝适配、套件真图标徽章与设置重播入口），并为 `OPDTouchControl` / `OPDMark` / `OPDPenBridge` / `OPDInputMethod` 统一换装 macOS HIG Liquid Glass 图标。
- **`OPDTouchControl` 侧边栏流畅度根治与虚拟键盘体验优化**（`6dc5ec1` / `d07df3d` / `eea8d62`）：控制中心重构为纯 AppKit `NSSplitViewController` + 静态 `NSToolbar`，根治 `OPDFocusMonitor` 后台线程进程内 AX 短路引发的 `_MovableLock` 死锁与闪退（95 连点 0 卡死 0 崩溃），并取消停靠虚拟键盘自动调整/抬升活跃窗口行为。

---

## [`v0.3.0`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.3.0)

- **Apple ID / iCloud / App Store 登录与每机独立硬件身份**（[#16](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/16) + `DarwinBoot#1`）：`DarwinBoot.efi` 按本机硬件自动生成并持久化独立 ECID / 序列号 / MLB / `ROM` / `mac-address-wifi0`（`EFI\UniXNU\IDENTITY.BIN`），内建 16 进程 `vmm-hide`（`PE_builtin_boot_args`）+ `appstoreagent` 跨容器补丁 + `en0` 主网卡与每机独立蓝牙 MAC。
- **GPU / Metal / 内存 / 调度全栈性能大跃升（Wave 1–4B）**：Mesa `ir3` 循环 `fmad` 保融合（FP32 算力 **7×** / FP16 **12×**）、`AdrenoMetal` 4 槽并发 `MTLCodeGen` 与 Apple 沙盒原生着色器缓存、**4.5 MiB CPUSS + GPU/HTW LLCC v6 缓存激活**、**ARM64 AMP Edge 异构调度器**（Prime 3.80 GHz vs Perf 3.32 GHz）、物理 NTC 壳温双段温控与 CPU/DDR 解耦调频（含 UFS 4.0 Gear 5 DDR QoS 数据完整性护栏）、Wi-Fi STA PS 与键盘音频按需启停。
- **远控与硬件视频编码修复**（[#15](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/15) + `AdrenoMetal#1`）：`VtParavirt` 队列扩容至 `4 MiB` + 防死锁反压、接通 Iris 4 码率/GOP/FPS/强制关键帧控制，以及 `MTLViewport` 深度 `[0, 1]` 钳位，彻底修复网易 UU 远程等远控/录屏黑屏与 `-12894` 编码掉帧；新增 `tools/tablet/OPDMark` 无人值守全栈基准认证应用。

---

## [`v0.2.5`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.2.5)

- 原生 macOS 控制中心 / 系统设置 OLED 亮度滑块（[#8](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/8)）；
- 息屏面板真休眠（`0x28/0x10` + 5-lane DSI ULPS）与锁屏节流、修复快速按电源键秒醒零闪屏（[#9](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/9)）；
- 第三方 **USB-PD PPS 双电荷泵直充 + Fixed 9V/12V 回退**（[#14](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/14)）。

---

## [`v0.2.4`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.2.4)

- **120 Hz 全栈深度降温**：AGX RT-NC 零 `dc civac`、0.3 ms GMU IFPC、触控 SPI 智能休眠、`AdrenoMetal` `IOSurface` 缓存与 Display P3 持久化守护进程；
- **Wi-Fi 全面增强**：WPSS 崩溃自恢复（#10）、WPA3 SAE H2E（#7）、CoreLocation 定位（#13）、RX Block Ack REO & HE80（#12）；
- **ROSV 共享空间 + `/Library/Apple` 自动迁移**（#4，支持 `xcode-select --install` / `.pkg`）；
- `512 KiB klog` 黑匣子与 `scripts/collect_logs.py` 一键诊断；USB-C Host/OTG 5V 与 PSCI CL5 深睡底座（默认关闭）。

---

## `v0.2.0` – `v0.2.3`

- **SuperVOOC v5 原厂快充**（最高 67W）与 80% 护电池上限；
- **OPPO Pencil 3 主动笔**（HID + 磁吸无线充 + 灵动岛 HUD）；
- 自包含 **Rime `rime-ice` 中文输入法**（`OPDInputMethod.app`）；
- `OPDTouchControl` v3.0（iPadOS 27 虚拟键盘 / 6 ControlWidget / 13 子系统硬件监控）；
- 纯 UFS 冷启自动初始化高通 UEFI USB 控制器（`DarwinBoot.efi`）。
