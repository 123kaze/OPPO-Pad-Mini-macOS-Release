# 版本更新日志 / Changelog

纯开源 EFI 引导器、随行套件及 SHA-256 校验清单见 [GitHub Releases](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases) 与 [releases/SHA256SUMS.txt](releases/SHA256SUMS.txt)（本仓库不分发闭源预编译 `boot.img` / `kernel.macho`，详见 [docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md)）。  
全新用户 0→1 装机见 **[docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)**；从任意旧版本（`v0.1.0`–`v0.4.0`）升级均 100% 保留个人数据（512 GB 与 12+256 GB 机型通用，升级时**严禁**使用 `--init-data`），详细步骤见 **[docs/UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md)**。

---

## [`v0.5.2`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.5.2)（当前最新）

- **系统稳定性与应用兼容性提升**：
  - **修复 Go 类程序偶发闪退与部分软件无法安装**：解决 Go 语言程序在内存紧张时偶发崩溃的问题（[#51](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/51) & [`UniXNU#1`](https://github.com/GuangYiDing/UniXNU/pull/1) by [@NEORUAA](https://github.com/NEORUAA)），并修复飞连等安装包因系统 CPU 频率信息返回 0 而拒绝安装的问题（[#66](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/66) by [@deepcoldy](https://github.com/deepcoldy)）；
  - **图形显示与内置硬盘识别改善**：修复部分 Flutter 应用显示异常（[`AdrenoMetal#7`](https://github.com/GuangYiDing/AdrenoMetal/pull/7) by [@kogekiplay](https://github.com/kogekiplay)）、提升网页/跨平台应用图形加速兼容性并解决截屏或录屏时偶发残帧花屏的问题（[`AdrenoMetal#8`](https://github.com/GuangYiDing/AdrenoMetal/pull/8) / [`AdrenoMetal#9`](https://github.com/GuangYiDing/AdrenoMetal/pull/9) by [@NEORUAA](https://github.com/NEORUAA)），同时让平板内置存储被正确识别为内置硬盘而非外接磁盘（[`RamBlock#1`](https://github.com/GuangYiDing/RamBlock/pull/1) by [@kogekiplay](https://github.com/kogekiplay)）；
  - **锁屏系统设置修复**：修复「系统设置 → 锁屏」无法正常读取密码宽限期配置的问题（[#46](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/46) by [@kogekiplay](https://github.com/kogekiplay)）。
- **锁屏省电、自动亮度与温控调频优化**：
  - **修复锁屏后台异常耗电与解锁卡死**（[#69](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/69)，Fixes [#48](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/48)）：解决锁屏后后台音频服务异常占用 CPU 引发的发热掉电，并在锁屏/解锁期间保持原有 HiDPI 清晰度、防止解锁卡死（请同步更新新版 `OPDUnlock` 随行包）；
  - **修复室内自动亮度异常飙高**（[#49](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/49) by [@459217974](https://github.com/459217974)）：修正光线传感器误读色温导致的亮度飙升，开启自动亮度后室内观感恢复自然；
  - **校准调频与温控采样**（[#43](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/43) by [@longdaydream40](https://github.com/longdaydream40)）：修正功耗、温控响应周期与核心频率检测，日常使用更平顺。
- **Wi-Fi、苹果个人热点与 ColorOS 16.0.10.500 全面适配**：
  - **更稳的 Wi-Fi 选网与 iPhone 5 GHz 个人热点支持**：减少多路由器环境下的误连和邻道干扰（[#65](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/65) by [@kogekiplay](https://github.com/kogekiplay)、[#70](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/70) / [#53](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/53)），修复连接 iPhone 5 GHz 个人热点（Instant Hotspot）并完善苹果生态接力基础支持；
  - **原生适配 ColorOS `16.0.10.500` 及 A/B 双槽位**：开机自动识别安卓当前活动槽位并加载匹配的无线/音频固件，蓝牙加载失败时自动尝试备用固件格式（[#47](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/47) by [@459217974](https://github.com/459217974)），并兼容多版本原厂固件校验（[#42](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/42) by [@Aminark](https://github.com/Aminark)），升级或降级 ColorOS 后开箱即用。
- **系统更新（OTA）与一键报障体验完善**：
  - **修复自编译 / GitHub Actions 用户无法在线 OTA 升级的问题**（[#71](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/71)，Fixes [#64](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/64) & [#76](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/76)）：系统更新改按系统盘实际内容校验，不再因本机独立签名不同而拦截升级，并修复平板本机编译升级缓存失效问题（[#45](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/45) by [@Aminark](https://github.com/Aminark)），同步发布新版 `OPDTouchControl.app`（内置更新服务 `v2.0.1`）；
  - **隐私脱敏与工具体验加固**（[#41](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/41) / [#44](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/44) by [@Aminark](https://github.com/Aminark)）：增强一键报障导出日志时的自动脱敏检查，改进系统根盘构建前的格式校验提示。

---

## [`v0.5.1`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.5.1)

- **图形栈兼容性与内核稳定性全面加固**：
  - **`AdrenoMetal` PRs #3–#6 + `MTLArgumentEncoder` 全量合入**（`dbf710f` + `UniXNU@d040838` / `AdrenoMetal@3259f3a`，致谢 [@NEORUAA](https://github.com/NEORUAA)、[@hikkiflove](https://github.com/hikkiflove)）：补齐 depth/stencil attachment feedback 读取（`0099`）、被拒 CommandBuffer 的 `MTLSharedEvent` 信号推进（防管线卡死）、pre-2.3 `MTLB` 无扩展头兼容（`0100`）、ImageIO 函数级 `MTLArgumentEncoder` 与设备描述符 / `gpuResourceID` 一致性实现；
  - **根治 `AGXBoView` 生命周期引发的 `pmap_assert_free` 内核 Panic**（`64cf077`）：将 `AGXBoView` backing 内存与 `device_close` 强绑定并增加 4096 并发线程压测护栏（Gate C `agx_bo_hold_host_test`）；
  - **早期 Panic 诊断增强**（`8a7abb4`，XNU 补丁 `0039`）：在早期内核 Panic 时输出 `pid`/`comm`、16 层回溯栈与 `pmap_assert_free` 虚拟地址，大幅缩短崩溃定位周期；
  - **视频硬编解码 `VtHost` 能力声明补全**（`3a6fb3f`）：在 `VtHost esup` 中广播 `ProfileLevel` 与编码器属性，并新增 `VtWire` 编解码主机单测。
- **原生 AirDrop 发现根治与构建身份可观测性**：
  - **原生 AirDrop 全栈发现修复**（`3bf3c72` + `71cde4c`，Closes [#25](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/25)）：联动修复 Wi-Fi AWDL `vdev 1` BSS `PEER_CREATE` 过滤与时序、蓝牙 BLE MultiAdv、Sharing 层及 macOS 27.3 NECP 独立 `SIGNING_IDENTIFIER`（无 `APP_ID`）策略评估（XNU 补丁 `0040`），恢复平板与 iPhone/iPad/Mac 原生双向隔空投送发现；
  - **构建指纹与镜像防混淆守卫**（`1bacad3`）：新增脏工作区感知 `build_id`（`<git8>-<dirty8|clean>`）、`.meta.json` 旁路清单与串口 `[opd-id]` / `kern.opd2515.build_info` 身份透出。
- **随行套件、一键报障诊断与隐私脱敏修复**：
  - **`OPDPenBridge` Pencil 3 Pro 高压感修复**（[#29](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/29) by [@Aminark](https://github.com/Aminark)，`88988d3`）：解除 4095 压感截断，完整保留 Pencil 3 Pro 高阶压感输出；
  - **T0→T1 复现录制、全量崩溃现场保全与 AI 一键报障/自动分诊**（`6b7def0` / `33b0e73`）：升级 `OPDTouchControl.app` 内置诊断录制与导出中心，保留完整崩溃/Panic/卡顿现场、降噪日志与进程快照，新增 `scripts/report_issue.py` 与 `.github/workflows/issue-triage.yml` 自动分诊；
  - **`OPDLogSanitizer` 隐私脱敏全面修复**（[#31](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/31) by [@Aminark](https://github.com/Aminark) & [#39](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/39) by [@dadada98hu](https://github.com/dadada98hu)，`0ac6a21` / `78d4436`）：补齐 SSH 端点、跨平台 Home 路径、压缩 IPv6 与 MAC 地址正则静默漏脱敏问题，并纳入 Gate C `log_sanitizer_swift_test` 回归守护；
  - **`OPDCamera` 套件路径修复**（[#36](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/36) by [@longdaydream40](https://github.com/longdaydream40)，`ee6cb56`）：修复 `prepare_runtime_inputs.py` 在 `OPDCamera-kit.tar.zst` 中定位二进制的路径问题。
- **跨平台装机工具链、ESP 安全升级与开源协作工程化**：
  - **跨平台 `SHNGROOT` 构建器与私有个人 CI**（`661d96a` / `f97856b` / `dcca3a9` / `86e54eb`）：新增跨平台 `scripts/build_shngroot.py` 与仅限私有仓库手动触发的 `.github/workflows/private-personal-build.yml`；
  - **ESP `unixnu.toml` 升格合法性修复**（[#30](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/30) by [@Aminark](https://github.com/Aminark)，`a16b6f5`）：修复 `prepare_esp_upgrade.py` 写入升级选项时的 TOML 语法破坏风险；
  - **工程化工作流与文档同步**（`c12d4e5` / `476658e` / `1eebcf4` / `ec04969` / `4c1574c` / `5287874` / `c0f7d3e`）：开源化 Agent Skills、声明式串口探针、PR 卫生门禁、`docs/DEV_WORKFLOW.md`、`docs/LESSONS_LEARNED.md` 及无 TWRP Root Android GPT 写入与降级解锁 Q&A。

---

## [`v0.5.0`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.5.0)

- **USB-C DisplayPort Alt-Mode 原生外接双屏、有源 PD 扩展坞与 DP/USB-C 数字音频（A1.3 / A1.4 / A6.1 / A6.2）**（`c177278` / `387e4f2` / `86ad1cd` + `UniXNU@ec9c337`）：
  - **外接双屏（A1.4）与 DP 音频（A6.2）**：完整打通 QMP DP PHY / DPU DP Controller / AUX 通道，支持 USB-C 直连外接显示器或扩展坞原生双屏输出及 DP 数字音频回传；
  - **有源 PD/DP 扩展坞自动 Host（A1.3）**：接入自供电 PD/DP UFP 扩展坞时自动进入 USB Host 模式且不开启 5V OTG 反向升压，支持边充边用；
  - **USB-C 数字音频（A6.1）**：在 `UniXNU@ec9c337` 预链接 `AppleUSBAudio`，支持 USB-C 数字耳机/声卡即插即用；
  - **热拔稳定性与圆角补丁扩容**：根治拔掉 DP 线时的 CB3 SMMU 故障与离开 xHCI 时的 teardown Panic，新增 `0038-opd2515-text-fixup-max-64.patch` 将内核 `text_fixups` 上限扩至 64。
- **虚拟键盘呼出与打字延迟全面根治（K1–K5）**（`1eb8c78` / `6ff33f8` / `6a2b7dd`）：
  - 移除悬浮虚拟键盘全宽重度 `.glassEffect`、将 `AVAudioEngine` 移出 `@MainActor` 并加退避重试、改用 `CALayer` 零重绘高亮、全缓存 CoreText 指标与 SF Symbols；
  - 新增 K5.4 划键轨迹与游标 HUD 渲染防回退门禁（消除 `quickPathLayer` 双翻转与重复重绘），大幅降低打字 CPU 占用与呼出延迟。
- **100% 开源合规整改（[#26](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/26)）**（`e897fb2`）：
  - 恢复标准 `BSD-2-Clause-Patent` 根 `LICENSE`，补全 `NOTICE`、`THIRD_PARTY_NOTICES.md`、`LICENSES/` 与 54 个派生源文件的版权/SPDX 头；
  - 彻底清理仓库 Git 历史与 GitHub Releases 中的所有预编译 `boot.img` / `kernel.macho` / `.opdpkg` / `data-*.dbr` 等闭源/组合二进制，新增 `tests/test_license_compliance.py` 机械守卫。
- **100% 开源合规双槽 OTA v2.0（`oss_only` + 免电脑 `source_build`）**（`8c80d41`）：
  - 新增 `scripts/ota_local_build.py`（锁定 Apple 官方 CDN `26C5035r` `KernelCache` HTTP Range 拉取与校验）与 `scripts/build_ota_manifest.py` v2（`--mode oss-only` 与 `--mode source-build`）；
  - 升级 `OPDUpdater v2.0` 与 `OPDTouchControl.app`：支持 3 秒在线更新纯开源 EFI/随行套件、**平板本机 8 核 Oryon 免电脑增量编译 + 纯 Python `XnuPrelink` 双槽更新**，以及拖入本地编译 `boot.img` 离线更新。
- **新增 / 存量用户全链路构建工具与教程升级**：
  - 新增 `scripts/prepare_runtime_inputs.py`（+ Gate C 单测）：存量用户 3 秒从自己 `p17` 备份导入并校验 `.gpuaddon`/`.trustcache`/`scratch-data.img`（免编 Mesa/Rust，自动适配 512 GB/256 GB）；新用户一键构建 Data 种子、编译 `BlueTool` 并组装 `NativeAdrenoMetal` 与 Apple 官方 `TrustCache`；
  - 全面重写 `docs/BUILD_FROM_SOURCE.md`、`docs/FIRST_TIME_INSTALL.md` 与 `docs/UPGRADE_GUIDE.md`。

---

## [`v0.4.0`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.4.0)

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
