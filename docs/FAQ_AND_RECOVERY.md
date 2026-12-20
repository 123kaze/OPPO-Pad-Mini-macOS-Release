# 🛡️ 安全红线、已知限制、路线图与紧急恢复手册

---

## 一、绝对不可触碰的安全红线

1. **绝不盲刷底层引导分区**：严禁对 `boot_a`、`abl_*`、`xbl_*`、`efisp`（`sde88`）、`persist` 执行 `fastboot flash` / `erase` / `format`。日常测试一律使用 `fastboot boot`（纯内存临时启动）。
2. **双系统 `unixnu_esp` 严禁设为 `EF00`**：在 LUN0（`sda`）上新建的 `p17 unixnu_esp` 必须为 **`0700` Microsoft Basic Data**，绝不可使用 `EF00`，否则会劫持 LUN4 原厂 `efisp`。
3. **保留原厂救砖通道**：永远保持 `/mnt/vendor/persist/efisp/ABL_normal.efi` 与按键进 GBL Fastboot 完整可用。

---

## 二、已知限制与后续进化路线图

虽然这台 8.8 寸掌上 macOS 已经具备极高的日常移动生产力可用度，但以下硬件能力仍在持续打磨推进中（按优先级排序）：

| 模块 | 当前状态 | 说明与规划 |
|---|---|---|
| **USB-C Host (xHCI) & DisplayPort 外接屏** | 🟡 USB-C OTG 已可一键启用 / 🚧 DP 外接屏规划中 | 对齐原厂 ColorOS 策略：冷启保持默认关闭（插电脑提供复合串口 + `en1` 高速直连网卡），在 **OPPO Pad 控制中心**（菜单栏弹窗或「电源与系统」设置页）一键开启 **USB-C OTG 连接** 即可外接键鼠、U 盘与扩展坞（支持无源 5V 反向供电、活动使用不限时、无外设闲置 10 分钟自动关闭，可选登录后自动启用与 USB 3.x 实验模式）；4K DP Alt-Mode 外接屏仍在后续规划中 |
| **真深度休眠（`CL5/SS3` `< 800 mW`）与 DDR 动态调频** | 🚧 调优中 | 当前 DSI ULPS 息屏短时最低 `539 mW`、断充持续真息屏基线约 `2028 mW`；后续将解锁 PSCI `CL5/SS3` 与安全 DDR 降频进一步拉长合盖待机续航 |
| **SuperVOOC v5 / PD-PPS 快充协议** | ✅ SuperVOOC 已完备 / 🚧 PD 规划中 | `v0.2.0` 已打通原厂 **SuperVOOC v5 67W 快充**（`WAS4783` + 双并联 `SC8547D`，默认 `opd-fastchg=61`，带主机 fail-closed 护栏与原厂单调降流曲线，并与 **80% 充电上限滞回护电池** 联动）；第三方标准 USB-PD/PPS 快充仍在后续规划中 |
| **主动手写笔与磁吸无线笔充** | ✅ 已完备 | `v0.2.1` 已打通 **OPPO Pencil 3** 原生 Stylus HID（Goodix GT9966 压感/倾斜/手掌防误触 + 150 ms 笔优先 + 16× 亚像素 + 双模式单击镜像）与 **`MT5806@0x2b` 磁吸无线笔充**（100% 停充 / 80% 回充），配套 `OPDPenBridge-kit.tar.zst`（液态玻璃灵动岛 HUD + BLE 电量/双击侧键） |
| **前后摄像头（13MP + 8MP）与闪光灯** | 🚧 待开始 | 计划后续先接入前置 8MP 视频会议与后置手电筒 |
| **原生 AirPods 深度弹窗 / 企业级 802.1X Wi-Fi** | 🚧 持续完善 | 通用蓝牙耳机（A2DP AAC + HFP 16 kHz mSBC 通话麦）已完备；WPA2/WPA3-Personal 与 Tier-1「所有人」AirDrop 已完备 |

> 注：经实机设备树与拆机核验，OPPO Pad Mini 硬件本体**不配备**振动马达、蜂窝基带、TF 卡槽、指纹传感器或 NFC，因此不在适配范围内。

---

## 三、常见问答（FAQ）

### Q0：单靠仓库里的 `184 MiB` `opd2515-macos-27.3-boot.img` 就能直接启动 macOS 吗？
- **不能！** `184 MiB` 镜像只包含 `UniXNU.efi`、`DarwinBoot.efi`、XNU 内核、OPD2515 硬件驱动、Turnip GPU 插件与 `19 MiB` 空白 `306 GiB` Data 稀疏种子，**不含** Apple 版权所有的 `16.395 GiB` macOS 27.3 操作系统本体。
- 新机器必须先按 **[docs/FIRST_TIME_INSTALL.md](FIRST_TIME_INSTALL.md)** 用本仓库的 `scripts/build_shngroot.py` 从 Apple 官方 `26C5035r` IPSW 构建并校验 `16.395 GiB SHNGROOT v2` 写入 `p16 unixnu`，再用 `scripts/extract_vendor_fw.sh` 提取本机 `vpu40_1v.mbn` + `sensors_registry.bin`，并首次用 `bash scripts/boot_macos.sh --init-data` 初始化 `306 GiB SHNGDATA` 持久层。

### Q1：执行 `fastboot boot` 时一直卡在 `< waiting for any device >` 或报不支持？
- 本项目**仅支持 GBL Fastboot**，**不支持** Android 原厂 Fastboot（不要用 `adb reboot bootloader` 或「电源键 + 音量下键」）。
- 正确进入 GBL Fastboot 步骤：① 先关机；② **先按住「音量上键（Vol+）」不放，再按「电源键」开机**，看到 **`Entering Boot Menu`** 立刻松手等待 3 秒；③ 在 **`Boot Menu`** 中用音量键选 **`Enter Fastboot`** 按电源键确认；④ 待屏幕显示 **`FASTBOOT MODE`** 后再连接电脑。
- 更换一根支持数据的 USB-C 线（避免纯充电线），并先执行 `fastboot devices` 与 `fastboot getvar product`（必须输出 `canoe`）。

### Q2：屏幕卡死或需要强制重启进入 GBL Fastboot 怎么办？
- **优先软重启（如果串口或 SSH 在线）**：
  - USB-C 串口输入 `reboot gbl`（约 7 秒 0 按键直进 GBL Fastboot），或输入 `reboot` 回到原厂 Android。
  - SSH 下可执行 `sysctl -w kern.opd2515_reboot_gbl=1`（直进 GBL）或 `=2`（回原厂 Android）。
- **物理按键兜底**：长按 **电源键 10 秒**强制断电，然后按住 **音量上键（Vol+）不放 + 按电源键开机** → 看到 **`Entering Boot Menu`** 松手等 3 秒 → 选 **`Enter Fastboot`** 按电源键进入 **`FASTBOOT MODE`**。

### Q3：如何切换显示缩放倍率或强制恢复 144 Hz / 横竖屏？
- 在原生 **系统设置 → 显示器** 中可直接选择 **`144 / 120 / 90 / 60 Hertz`** 与分辨率、`0°/90°/180°/270°` 旋转。
- 也可在菜单栏点击 `OPDTouchControl.app` 一键切换自动旋转、方向锁定与手动旋转。

### Q4：如果 `OPDUnlock` 触控锁屏遇到异常无法解锁怎么办？
- 在锁屏界面底部始终保留 **「使用系统密码」** 按钮，可一键退回 macOS 原生密码输入。
- 若需彻底恢复系统默认登录机制，通过 USB-C `en1` 或 Wi-Fi SSH 登录平板后执行：
  ```bash
  sudo bash /path/to/restore_authdb.sh
  ```
  1 秒内即可恢复 macOS 原生 `authorizationdb`。

### Q5：如何确认系统所有硬件均处于零错误健康态？
- 通过 USB-C 串口运行 `sys snap`，检查末尾 **`smmu_err=0`**、`cb3_fsr=0x400`、`cb0_fsr=0x0` 即代表全系统 SMMU 与显示/存储/GPU 零异常运行。
