# 🚀 零写盘快速引导教程（`fastboot boot` 纯内存启动）

本教程带你以**最高安全性（零改写 `boot_a` / `abl` / `efisp` / `xbl`）**在 OPPO Pad Mini（`OPD2515`）上通过 USB-C 数据线直接启动原生 macOS 27.3。重启即可秒回原厂 Android，适合首次验证与日常尝鲜。

---

> **首次全新装机提醒**：本页假定你的平板已完成 `p16 unixnu` 分区（512 GB 机型 `328 GiB` / **12+256 GB 机型**推荐 `150` 或 `118 GiB`）与 **`16.395 GiB` `SHNGROOT v2` macOS 27.3 根镜像**写入。如果这是一台全新的 OPPO Pad Mini，单靠 `184 MiB` `boot.img` 无法开机，请先完成 **[docs/FIRST_TIME_INSTALL.md](FIRST_TIME_INSTALL.md)**！

## 一、软硬件前置条件

| 项目 | 要求说明 |
|---|---|
| **设备型号（实机验证）** | **OPPO Pad Mini（`OPD2515` / `OP6548L1` / `ivy`，高通 SM8845P / 12 GB LPDDR5X / 512 GB 或 256 GB UFS 4.0 / BOE XN254 8.8" OLED / 基线固件 `OPD2515_16.0.8.310(CN01)`）** |
| **Bootloader & GBL** | 已解锁 Bootloader，且已部署支持 AArch64 EFI 启动的 **GBL / SuperFb（`product=canoe`）** 环境 |
| **macOS 磁盘镜像分区** | LUN0 `p16 unixnu` 已写入对应版本的只读 `VerifiedRoot` 系统镜像（`macOS 27.3 26C5035r`）与持久化 `SHNGDATA` APFS `Data` 卷 |
| **宿主机工具** | macOS / Linux 宿主机安装 `fastboot`（Android Platform-Tools）、`zstd`、`python3`（可选，用于串口调试） |

### 快速只读自检（0 写盘，强烈建议先跑）

在执行任何引导命令前，先运行仓库自带的只读体检脚本自动核验工具链、镜像校验、机型与设备状态：

```bash
bash scripts/check_prereqs.sh
```

> 也可以直接把项目交给支持 `AGENTS.md` 的 AI 助手（Claude Code / Codex / Cursor / Antigravity / T3 Code），发送 `README.md` 中的一句话提示词让 AI 自动帮你体检并安全引导！

> **极其重要：我们仅支持 GBL Fastboot，不支持 Android 原厂 Fastboot！**
> - **支持**：**GBL Fastboot**（`fastboot getvar product` 返回 `canoe`，支持直接引导 AArch64 `UniXNU.efi` 启动镜像）。
> - **不支持**：**Android 原厂 ABL Fastboot**（通过 `adb reboot bootloader` 或「电源键 + 音量下键」进入），原厂 Fastboot 无法引导本镜像，请勿混淆！

### 如何进入 GBL Fastboot（分步操作指南）

1. **关机或重启平板**：将平板完全关机（或点击重启；死机时可长按电源键 10 秒强制断电）。
2. **按住「音量上键」进入 Boot Menu**：
   - 关机状态下，**先按住「音量上键（Vol+）」不放，再按「电源键」开机**（重启时则在屏幕黑屏/刚亮起时持续按住「音量上键」）。
   - 待屏幕黑底白字出现 **`Entering Boot Menu`** 时**立即松开所有按键**，静等约 3 秒保护延时（避免按住的按键误触菜单）。
3. **选中 `Enter Fastboot`**：
   - 屏幕出现 **`Boot Menu`** 后，使用 **音量上 / 下键** 移动光标至 **`Enter Fastboot`**，按 **电源键** 确认。
   - 屏幕切换为黑底白字 **`FASTBOOT MODE`**，此时用 USB-C 数据线连接电脑。
4. **电脑端核验确认为 GBL Fastboot**：
   ```bash
   fastboot devices            # 应看到设备序列号
   fastboot getvar product     # 必须返回 canoe（否则不是 GBL Fastboot！）
   ```
   > 若平板已在运行本版 macOS，可直接点桌面菜单栏 `OPDTouchControl.app` 底部「GBL Fastboot」按钮，或在串口执行 `reboot gbl`（约 7 秒免按键直进 `FASTBOOT MODE`）。

---

## 二、第 1 步：安装宿主机依赖

**macOS（Homebrew）：**
```bash
brew install zstd android-platform-tools
```

**Ubuntu / Debian Linux：**
```bash
sudo apt update && sudo apt install -y zstd android-tools-fastboot python3
```

---

## 三、第 2 步：校验并解压启动镜像

本仓库将 `184 MiB` 完整启动镜像以 `zstd -19` 无损压缩至 `44.8 MiB`（`releases/opd2515-macos-27.3-boot.img.zst`）。

### 推荐：直接使用一键脚本（自动完成 SHA-256 校验 + 解压 + Fastboot 探活 + 内存启动）

```bash
# 仅解压并核验校验和（不连接设备）
bash scripts/boot_macos.sh --decompress-only

# 【仅全新装机第一次启动】初始化 306 GiB 持久化 SHNGDATA Data 卷（切勿日常重复使用！）
bash scripts/boot_macos.sh --init-data

# 【日常每次启动】设备进入 GBL Fastboot 后，直接执行纯内存启动（保留全部 Data 数据）
bash scripts/boot_macos.sh
# （12+256 GB 机型加上同一份自定义种子：bash scripts/boot_macos.sh --seed ./data-128g.dbr.zst）
```

### 手动分步命令

```bash
# 1. 校验压缩包 SHA-256
shasum -a 256 -c releases/SHA256SUMS.txt --ignore-missing

# 2. 无损解压为 184 MiB 启动镜像
zstd -d releases/opd2515-macos-27.3-boot.img.zst -o releases/opd2515-macos-27.3-boot.img

# 3. 确认处于 GBL Fastboot 且设备在线（避免命令死等）
fastboot devices
fastboot getvar product   # 应返回 canoe

# 4. 纯内存临时启动（严禁使用 fastboot flash！）
fastboot boot releases/opd2515-macos-27.3-boot.img
```

发送完 184 MiB 镜像后（USB 3.x 约需 4–6 秒），平板会自动由 `UniXNU.efi → DarwinBoot → XNU` 引导进入原生 macOS 27.3！

> **初始账户与密码**：本镜像初始登录账户名和密码均为 **`macos`**（用户名：`macos`，密码：`macos`，同时适用于 SSH 与 `sudo`；建议首次进入系统后自行修改密码）。

---

## 四、第 3 步：安装随行 iPadOS 交互套件（首次必装）

进入 macOS 桌面后，将本仓库 `releases/companion/` 中的两个核心交互套件安装到持久化 `Data` 卷，即可获得完整类 iPadOS 触控生产力体验：

### 1. 安装 `OPDTouchControl.app`（液态玻璃控制中心 + 类 iPadOS 虚拟键盘 + 自动旋屏 + 双系统切换）

```bash
# 在宿主机解压并通过 USB-C en1 SSH（或 AirDrop）传至平板 /Applications/
zstd -d releases/companion/OPDTouchControl.app.tar.zst -c | tar -xf - -C /tmp/
# 拷贝 /tmp/OPDTouchControl.app 到平板的 /Applications/OPDTouchControl.app 后双击打开
```

- 首次打开后，在菜单栏右上角会出现**手势图标**，点击即可弹出 1:1 清透 Liquid Glass 控制中心。
- 如需「点击输入框自动弹出虚拟键盘」，请在 **系统设置 → 隐私与安全性 → 辅助功能** 中勾选 `OPDTouchControl`。
- 可在 **系统设置 → 通用 → 登录项** 中将 `OPDTouchControl` 设为开机自启。

### 2. 安装 `OPDUnlock`（8.8 寸大按钮 Liquid Glass PIN & 九宫格手势锁屏解锁）

```bash
# 解压释放组件包（包含 OPDUnlockPlugin.bundle、opd-unlockd、opd-unlock-ctl 与紧急逃生脚本 restore_authdb.sh）
mkdir -p /tmp/opdunlock && zstd -d releases/companion/OPDUnlock-kit.tar.zst -c | tar -xf - -C /tmp/opdunlock
```

安装完成后，可在 `OPDTouchControl` → **触控解锁** 面板中设置 4 位 PIN 码、3×3 九宫格手势、单手偏置（偏左/居中/偏右）及隐私隐藏连线模式。如遇任何锁屏异常，可随时通过 SSH 运行包内附带的 `sudo bash restore_authdb.sh` 在 1 秒内无损恢复系统原生登录界面。

### 3. 安装 `opd-hw-check`（零依赖硬件体检 CLI）

```bash
zstd -dc releases/companion/opd-hw-check.tar.zst | tar -xf - -C /tmp/
# 拷贝至平板 ~/bin/opd-hw-check 并 chmod +x
~/bin/opd-hw-check --doctor
```

> 已有 `v0.1.0`–`v0.3.1` 环境的用户请直接查阅 **[安全升级至 v0.3.2 完整指南](UPGRADE_GUIDE.md)**（无需重建根盘或清空数据，512 GB 与 12+256 GB 机型通用）。

---

## 五、附：USB-C 单线串口日志与免配 IPv6 SSH 联调

本启动镜像内置 **USB-C 复合设备**（一根 Type-C 线同时提供 **CDC-ACM 调试串口** + **CDC-ECM 高速虚拟网卡 `en1`**）：

1. **实时查看内核串口日志 / 运行热调试命令**：
   ```bash
   # macOS 宿主机串口设备固定名为 /dev/cu.usbmodemOPD25151
   python3 scripts/usb_console.py
   ```
   常用内置只读体检命令：
   - `sys snap`：一键打印电量、功耗、TSENS 温度、CPU/GPU 频率、IFPC/C-state 占比、背光与 SMMU 错账（健康态 `smmu_err=0`）。
   - `reboot`：干净软断开 USB 并重启回原厂 Android。
   - `reboot gbl`：0 按键直进 GBL Fastboot（无需长按实体按键）。

2. **免路由器 USB-C 直连 SSH（IPv6 Link-Local）**：
   - 插入 USB-C 线后，Mac 宿主机将自动出现 `OPD2515` 以太网口（无需配置 IPv4、不抢默认上网路由），可直接用 `ping6 ff02::1%<enX>` 发现平板 IPv6 地址并 `ssh -6 macos@fe80::...%<enX>` 登录。

---

下一步：想彻底拔掉电脑线、随时随地揣兜里一键切换 Android 与 macOS？请继续阅读 👉 **[脱离电脑线无损双系统完整教程](DUALBOOT_GUIDE.md)**！
