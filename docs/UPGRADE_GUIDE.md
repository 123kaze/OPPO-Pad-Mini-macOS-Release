# 从 v0.1.0–v0.2.5 安全升级至 v0.3.0 完整指南

> **好消息：这是一次 100% 无损平滑升级！**  
> 本次 `v0.3.0` 的 `kernel.macho.vroot`（`51a95d311f3d`）、`scratch-data.img`（`adc71c25f5f3`）与 `UniXNU.efi`（`765ef1b57ee5`）与所有旧版（`v0.1.0`–`v0.2.5`）**逐字节一致**。你**不需要**重建 `16.395 GiB` macOS 根盘，**不需要**清空 `306 GiB` 个人数据卷，也**不需要**重提外置固件或改写 `BOOTENTRIES` / GPT / `sde88`。  
> **但请特别注意（`v0.3.0` 重要变化）**：本次版本同时升级了 **`DarwinBoot.efi`**（每机独立硬件身份与 Apple ID）、**全部 5 个内核/GPU 组件**（新版 `kernel.macho` / `.adt` / `.gpuaddon` / `.trustcache`）以及 **`unixnu.toml` `args`**（新增 `armcpu-edge=1`、`gpuprobe=215`，并移除旧 `vmm-hide=` 以启用内核 16 进程 `PE_builtin_boot_args`）。脱线双系统用户升级时，请务必按下方步骤 B.3–B.4 使用 `scripts/prepare_esp_upgrade.py --existing-toml` 同步更新全部 5 个内核组件、**`DarwinBoot.efi`** 与 **`unixnu.toml`**！

---

## 一、升级兼容性对照表（`v0.1.0`–`v0.2.5` → `v0.3.0`）

| 组件 | 从 `v0.2.5` 升级 | 从 `v0.2.2`–`v0.2.4` 升级 | 从 `v0.1.0`–`v0.2.1` 升级 | 说明 |
|---|:-:|:-:|:-:|---|
| `16.395 GiB SHNGROOT v2` 系统根盘 | **无需改动** | **无需改动** | **无需改动** | `kernel.macho.vroot` SHA-256（`51a95d31…`）与所有旧版完全一致 |
| `306 GiB SHNGDATA` 持久化数据卷 | **无需改动** | **无需改动** | **无需改动** | **严禁**在升级时运行 `boot_macos.sh --init-data`（会清空 macOS 数据卷！） |
| 本机外置固件（`vpu40_1v.mbn` / `sensors_registry.bin`） | **无需改动** | **无需改动** | **无需改动** | `/Users/macos/Library/Firmware/` 原样保留即可 |
| `UniXNU.efi` / `BOOTENTRIES` / `sde88` / GPT | **无需改动** | **无需改动** | **无需改动** | 引导器本体与引导菜单 0 字节变化，无需碰任何底层分区 |
| **`DarwinBoot.efi`（脱线双系统）** | **必须更新** | **必须更新** | **必须更新** | `v0.3.0` 升级至 **`60,928 B`**（SHA-256 `5f0c2ef9…`）：自动派生并持久化每机独立 ECID / 序列号 / MLB / `ROM` / `mac-address-wifi0`（`EFI\UniXNU\IDENTITY.BIN`），是 Apple ID / iCloud 登录的必需前提 |
| **启动镜像 / ESP 全部 5 个内核组件** | **必须更新** | **必须更新** | **必须更新** | `v0.3.0` 全部更新 `kernel.macho`（`34737e2c…`）、`.adt`（`63797d4e…`）、`.gpuaddon`（`3f713bee…`）与 `.trustcache`（`f22fe6ab…`）：新增 Apple ID / App Store 登录（#16）、Wave 1–4B（Mesa `ir3` 7×/12×、4 槽并发 `MTLCodeGen` + 沙盒缓存、CPUSS/GPU LLCC v6、ARM64 AMP Edge 调度、物理 NTC 温控、UFS DDR QoS 护栏、Wi-Fi STA PS）、以及 `VtParavirt` 4 MiB / Iris 4 码率控帧 + `MTLViewport` 深度钳位（#15 + `AdrenoMetal#1`） |
| **`unixnu.toml` 启动参数 `args`** | **必须更新** | **必须更新** | **必须更新** | 新增 `armcpu-edge=1`、`gpuprobe=7 → 215`、**移除旧短版 `vmm-hide=`**（避免覆盖内核 16 进程 `PE_builtin_boot_args` 导致 Apple ID 登录失败）；`prepare_esp_upgrade.py --existing-toml` 会自动精准更新 |
| `OPDTouchControl.app` | **推荐更新** | **推荐更新** | **强烈建议更新** | `v0.3.0`（`873,902 B`，签名 `NCZGHKR266`）：虚拟键盘音频引擎改为按需启停，彻底消除空载 `coreaudiod` 驻留与 ADSP 功耗 |
| `opd-colorspace`（Display P3 守护进程） | **已装则无需改动** | **已装则无需改动 / 建议安装** | **强烈建议安装** | 仓库内置 `tools/tablet/install-opd-colorspace.sh`：冷开机自动绑定 `Display P3.icc`，消除 `WindowServer` `ColorSync/pow()` 软解空转 |
| `OPDUnlock-kit.tar.zst`（锁屏插件） | **无需改动** | **无需改动** | **建议更新** | 与 `v0.2.2`–`v0.2.5` 逐字节一致 |
| `OPDInputMethod.app.tar.zst`（GitHub Release） | **无需改动** | **无需改动**（`v0.2.2` 可按需更新） | **可选安装** | 与 `v0.2.3`–`v0.2.5` 逐字节一致（`39.1 MiB`，仅托管在 GitHub Release Assets） |
| `opd-hw-check`（CLI） | **无需改动** | **无需改动** | `v0.1.0` 建议安装 | 与 `v0.2.0`–`v0.2.5` 逐字节一致 |
| `OPDPenBridge-kit.tar.zst` | **无需改动** | **无需改动** | **可选安装** | 仅 `OPPO Pencil 3` 用户需要；与 `v0.2.1`–`v0.2.5` 逐字节一致 |

> **关键提醒（脱线双系统用户必看）**：
> - 升级 `p17 unixnu_esp` 时，**务必同时替换 `EFI/UniXNU/Drivers/DarwinBoot.efi` 并用 `prepare_esp_upgrade.py --existing-toml` 更新 `unixnu.toml`**（仅换内核而不移除旧 `unixnu.toml` 里的 `vmm-hide=` 会导致 Apple ID 16 进程隐藏列表被旧命令行覆盖，下方步骤 B.3–B.4 已包含完整命令）。
> - 首次使用 `v0.3.0` `DarwinBoot.efi` 引导时，会自动在现有 `EFI\UniXNU\` 目录下生成 64 字节的 `IDENTITY.BIN`（不会覆盖已有文件，也不会触碰 `efisp`），之后每次重启均保持同一套本机独立硬件身份。
> - **存量旧 Data 分区修复 `xcode-select --install` / `.pkg` 安装（Issue #4，含 `0030` 补丁的内核）**：因 SIP 开启时 `rootless.conf` 会阻止用户态替换 `/Library/Apple` 软链，包含 `0030` 的内核会在早期启动（`native_owner_macos_data_prepare`）中**自动、幂等地**将旧版 `/System/Volumes/Data/Library/Apple` 软链拆分为与新版 Data seed 一致的目录布局（`Extensions` / `LaunchAgents` / `LaunchDaemons` / `Receipts` 实体化为真实目录，总计约 `2.2 MiB`，避免 `kernelmanagerd` 因 `Extensions` 为软链报 `ENOTDIR`；`InstallerSandboxes` 为可写实体目录；其余大体积只读目录 `Library` / `usr` / `CoreServices` / `PrivateFrameworks` 仍保持软链指向只读模板）。升级进桌面后可执行 `bash tools/tablet/opd-materialize-library-apple.sh --check` 确认返回 `OK`（如需在关闭 SIP / 恢复环境下离线完整实体化副本，亦可运行 `sudo bash tools/tablet/opd-materialize-library-apple.sh`）。

---

## 二、第 0 步：更新仓库并校验新镜像（所有用户必做）

```bash
cd OPPO-Pad-Mini-macOS-Release
git pull --ff-only origin main

# 仅解压并核验 SHA-256（0 写盘）
bash scripts/boot_macos.sh --decompress-only
```

核对解压后 `releases/opd2515-macos-27.3-boot.img` 的 SHA-256 与 `releases/SHA256SUMS.txt` 一致（`3c91e928a8d45eac5f6a10cfe3ebfb782bcb8b583c984b256605f784f4cf8b4a`）。

---

## 三、路线 A：仅使用联机 `fastboot boot` 纯内存启动的用户（零写盘）

1. 让平板进入 **GBL Fastboot**（如正在运行 macOS，直接点 `OPDTouchControl` 底部 **「GBL Fastboot」** 或串口发 `reboot gbl`；关机态按「音量上键 + 电源键」→ `Entering Boot Menu` 松手等 3 秒 → `Enter Fastboot`）。
2. 执行只读体检并直接纯内存启动（**切勿加 `--init-data`！**）：
   ```bash
   bash scripts/check_prereqs.sh
   bash scripts/boot_macos.sh
   ```
3. 进入桌面后，继续执行下方 **[第五节：更新随行套件](#五更新随行套件opdtouchcontrolapp--opdunlock--可选-opdinputmethod)** 即可完成全部升级！

---

## 四、路线 B：已部署 `p17 unixnu_esp` 脱线双系统的用户（双槽位安全升级）

> **三条安全铁律**：
> 1. 严禁触碰 `boot_a`、`boot_b`、`abl_*`、`xbl_*`、`sde88`（`efisp`）、`persist`、GPT 与 `p16 unixnu`。
> 2. **先 RAM 试跑 → 再备份 `unixnu_esp` → 先写 `next` 槽位验通 → 最后再升格 `stable`**，任何一步翻车都能 1 秒退回旧版 `Stable`。
> 3. 全程只在已挂载的 `/dev/block/by-name/unixnu_esp`（`sda17`）文件系统内替换文件，不改分区表、不重格式化。

### B.1 零写盘 RAM 试跑（强烈建议，30 秒验证兼容性）

得益于 `UniXNU.efi` 的 RAMDisk 优先补丁，直接从 GBL Fastboot 执行 `bash scripts/boot_macos.sh` 即可在不修改 `p17 unixnu_esp` 的前提下试跑 `v0.3.0`：

```bash
bash scripts/boot_macos.sh
```

确认能正常进入 macOS 桌面、触控/Wi-Fi 正常后，点击苹果菜单 **「重新启动…」** 回到原厂 Android。

### B.2 备份当前 `p17 unixnu_esp`（在原厂 Android Root ADB 下执行）

```bash
mkdir -p esp-backup

# 1. 只读核验分区符号链接与容量（应指向 /dev/block/sda17，536870912 B）
adb shell su -c '
  readlink -f /dev/block/by-name/unixnu_esp
  blockdev --getsize64 /dev/block/by-name/unixnu_esp
'

# 2. 整分区备份（512 MiB）并导出当前 unixnu.toml
adb shell su -c '
  dd if=/dev/block/by-name/unixnu_esp of=/data/local/tmp/unixnu_esp-backup.img bs=4M conv=fsync
  mkdir -p /data/local/tmp/esp_mnt
  mount -t vfat -o ro /dev/block/by-name/unixnu_esp /data/local/tmp/esp_mnt
  cp /data/local/tmp/esp_mnt/EFI/UniXNU/unixnu.toml /data/local/tmp/unixnu.toml.orig
  umount /data/local/tmp/esp_mnt
'
adb pull /data/local/tmp/unixnu_esp-backup.img esp-backup/
adb pull /data/local/tmp/unixnu.toml.orig esp-backup/
shasum -a 256 esp-backup/unixnu_esp-backup.img esp-backup/unixnu.toml.orig > esp-backup/SHA256SUMS.txt
```

### B.3 在宿主机准备 `next` 试飞槽位（保持 `stable` 原封不动）

```bash
python3 scripts/prepare_esp_upgrade.py releases/opd2515-macos-27.3-boot.img \
  --slot next \
  --existing-toml esp-backup/unixnu.toml.orig \
  --out esp-stage/next
```

脚本会：
- 从新镜像解出 5 个内核组件并重命名为 `kernel-next.macho{,.adt,.vroot,.trustcache,.gpuaddon}`；
- 生成 `esp-stage/next/Payloads/SHA256SUMS-next.txt`；
- 生成 `esp-stage/next/unixnu.toml`，**仅修改 `id = "macos-next"` 的 `args`**，并在终端打印启动参数 diff（从 `v0.2.5` 升级时预期 `added: armcpu-edge=1, gpuprobe=215`、`removed: gpuprobe=7, vmm-hide=...`），`macos-stable` 保持 100% 不变。

### B.4 写入 `next` 槽位与 `DarwinBoot.efi` 并校验 SHA-256

```bash
adb shell 'rm -rf /data/local/tmp/opd_next && mkdir -p /data/local/tmp/opd_next'
adb push esp-stage/next/Payloads /data/local/tmp/opd_next/
adb push esp-stage/next/unixnu.toml /data/local/tmp/opd_next/unixnu.toml
adb push releases/efi/DarwinBoot.efi /data/local/tmp/opd_next/DarwinBoot.efi

adb shell su -c '
  set -e
  mkdir -p /data/local/tmp/esp_mnt
  mount -t vfat -o rw /dev/block/by-name/unixnu_esp /data/local/tmp/esp_mnt
  DST=/data/local/tmp/esp_mnt/EFI/UniXNU

  for f in kernel-next.macho kernel-next.macho.adt kernel-next.macho.vroot kernel-next.macho.trustcache kernel-next.macho.gpuaddon; do
    cp "/data/local/tmp/opd_next/Payloads/$f" "$DST/Payloads/$f.tmp"
    mv -f "$DST/Payloads/$f.tmp" "$DST/Payloads/$f"
  done

  (cd "$DST/Payloads" && grep -v '^#' /data/local/tmp/opd_next/Payloads/SHA256SUMS-next.txt | sha256sum -c -)

  mkdir -p "$DST/Drivers"
  cp /data/local/tmp/opd_next/DarwinBoot.efi "$DST/Drivers/DarwinBoot.efi.tmp"
  mv -f "$DST/Drivers/DarwinBoot.efi.tmp" "$DST/Drivers/DarwinBoot.efi"
  echo "5f0c2ef968cb5da36d1df37b2b3af312f4a5ff843f5b640d9d94029354a56d61  $DST/Drivers/DarwinBoot.efi" | sha256sum -c -

  cp /data/local/tmp/opd_next/unixnu.toml "$DST/unixnu.toml.tmp"
  mv -f "$DST/unixnu.toml.tmp" "$DST/unixnu.toml"

  sync
  umount /data/local/tmp/esp_mnt
  echo "NEXT_SLOT_OK"
'
```

确认终端打印 `NEXT_SLOT_OK` 且 5 个内核组件与 `DarwinBoot.efi` 全部 `OK`！

### B.5 拔线验证 `next` 槽位启动

1. 拔掉 USB-C 线，重启平板并在开机时按住 **音量上键（Vol+）** → 在 SuperFb 菜单选择 **`macOS 27.3`**。
2. 在 UniXNU 3 秒菜单内用音量键选中 **`OPPO Pad Mini (OPD2515) - macOS 27.3 (Next / Canary)`** 按电源键启动。
3. 进入桌面后，先完成下方 **[第五节](#五更新随行套件opdtouchcontrolapp--opdunlock--可选-opdinputmethod)** 与 **[第六节：升级后验收](#六升级后验收清单)**。

### B.6 确认无误后，将 `v0.3.0` 升格至默认 `stable` 槽位

确认 `next` 槽位日常使用稳定后，重启回原厂 Android（Root ADB），执行：

```bash
# 1. 导出当前 unixnu.toml 并仅更新 macos-stable 的 args
adb shell su -c '
  mkdir -p /data/local/tmp/esp_mnt
  mount -t vfat -o ro /dev/block/by-name/unixnu_esp /data/local/tmp/esp_mnt
  cp /data/local/tmp/esp_mnt/EFI/UniXNU/unixnu.toml /data/local/tmp/unixnu.toml.next
  umount /data/local/tmp/esp_mnt
'
adb pull /data/local/tmp/unixnu.toml.next esp-backup/

python3 scripts/prepare_esp_upgrade.py releases/opd2515-macos-27.3-boot.img \
  --slot stable --promote-stable \
  --existing-toml esp-backup/unixnu.toml.next \
  --out esp-stage/stable

# 2. 将已验证的 kernel-next* 同步到 kernel-stable* 并更新 unixnu.toml
adb push esp-stage/stable/Payloads/SHA256SUMS-stable.txt /data/local/tmp/SHA256SUMS-stable.txt
adb push esp-stage/stable/unixnu.toml /data/local/tmp/unixnu.toml.stable

adb shell su -c '
  set -e
  mkdir -p /data/local/tmp/esp_mnt
  mount -t vfat -o rw /dev/block/by-name/unixnu_esp /data/local/tmp/esp_mnt
  DST=/data/local/tmp/esp_mnt/EFI/UniXNU

  for suf in "" .adt .vroot .trustcache .gpuaddon; do
    cp "$DST/Payloads/kernel-next.macho$suf" "$DST/Payloads/kernel-stable.macho$suf.tmp"
    mv -f "$DST/Payloads/kernel-stable.macho$suf.tmp" "$DST/Payloads/kernel-stable.macho$suf"
  done

  (cd "$DST/Payloads" && grep -v '^#' /data/local/tmp/SHA256SUMS-stable.txt | sha256sum -c -)

  cp /data/local/tmp/unixnu.toml.stable "$DST/unixnu.toml.tmp"
  mv -f "$DST/unixnu.toml.tmp" "$DST/unixnu.toml"

  sync
  umount /data/local/tmp/esp_mnt
  echo "STABLE_SLOT_OK"
'
```

至此，`stable` 与 `next` 双槽位均已同步至 `v0.3.0`，平时直接按电源键即可脱线启动最新版 macOS！

---

## 五、更新随行套件（`OPDTouchControl.app` + `opd-colorspace` + 可选套件）

进入 `v0.3.0` macOS 桌面后，通过 Wi-Fi SSH 或 USB-C `en1` IPv6 SSH 在宿主机执行（推荐更新 `OPDTouchControl.app` 以启用按需键盘音频引擎）：

```bash
TABLET="macos@<TABLET_IP>"   # 或 USB-C IPv6：macos@fe80::...%enX

# 1. 解压新版 OPDTouchControl.app（沿用 Developer ID 签名 NCZGHKR266 保留 TCC 授权）
rm -rf /tmp/opd-v022 && mkdir -p /tmp/opd-v022
zstd -dc releases/companion/OPDTouchControl.app.tar.zst | tar -xf - -C /tmp/opd-v022

# 若从 v0.1.0 跨版升级，一并解压 opd-hw-check：
zstd -dc releases/companion/opd-hw-check.tar.zst | tar -xf - -C /tmp/opd-v022

# 2. 推送至平板临时目录
scp -r /tmp/opd-v022/OPDTouchControl.app "$TABLET:/tmp/OPDTouchControl.app.new"
scp /tmp/opd-v022/opd-hw-check "$TABLET:/tmp/opd-hw-check.new"

# 3. 原子替换并重启控制中心
ssh "$TABLET" '
  set -e
  pkill -x OPDTouchControl 2>/dev/null || true
  sleep 0.5
  rm -rf /Applications/OPDTouchControl.app.old
  [ -d /Applications/OPDTouchControl.app ] && mv /Applications/OPDTouchControl.app /Applications/OPDTouchControl.app.old
  mv /tmp/OPDTouchControl.app.new /Applications/OPDTouchControl.app
  rm -rf /Applications/OPDTouchControl.app.old

  mkdir -p "$HOME/bin"
  mv -f /tmp/opd-hw-check.new "$HOME/bin/opd-hw-check"
  chmod +x "$HOME/bin/opd-hw-check"

  open -a /Applications/OPDTouchControl.app
  echo "COMPANION_UPGRADE_OK"
'
```

> 提示：如需 `LoginWindow` 锁屏交接自动弹起（U13），同步将仓库内的 `tools/tablet/OPDTouchControl/org.unixnu.opd-touch-ui.plist` 更新到平板（已新增 `LoginWindow` 会话类型）。

### 强烈建议安装：`opd-colorspace`（冷开机 Display P3 色彩空间持久化，大幅降低 120 Hz 发热）

`v0.2.4` 新增 root `LaunchDaemon` 持久化脚本，冷开机自动为内建屏幕绑定原生 `Display P3.icc`，彻底消除 `WindowServer` 软解色彩空间空转（120 Hz 日常重负载实测 `-495 mW` mean / `-807 mW` med）。在 Mac 宿主机一行即可编译并部署至平板：

```bash
bash tools/tablet/install-opd-colorspace.sh --deploy --host "$TABLET"
# 部署后验证（预期 did=1 cs_name=kCGColorSpaceDisplayP3）：
ssh "$TABLET" '/usr/local/bin/opd-colorspace status'
```

### 更新 `OPDUnlock`（新增 `#+=` 二级符号层）

```bash
rm -rf /tmp/opd-unlock && mkdir -p /tmp/opd-unlock
zstd -dc releases/companion/OPDUnlock-kit.tar.zst | tar -xf - -C /tmp/opd-unlock
scp -r /tmp/opd-unlock/OPDUnlockPlugin.bundle /tmp/opd-unlock/opd-unlockd /tmp/opd-unlock/opd-unlock-ctl "$TABLET:/tmp/"

ssh -t "$TABLET" '
  set -e
  sudo rm -rf /Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle
  sudo mv /tmp/OPDUnlockPlugin.bundle /Library/Security/SecurityAgentPlugins/
  sudo chown -R root:wheel /Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle
  sudo chmod -R 755 /Library/Security/SecurityAgentPlugins/OPDUnlockPlugin.bundle
  sudo mv -f /tmp/opd-unlock-ctl /usr/local/bin/opd-unlock-ctl
  sudo chmod 755 /usr/local/bin/opd-unlock-ctl
  sudo mkdir -p "/Library/Application Support/org.unixnu.OPDUnlock"
  sudo mv -f /tmp/opd-unlockd "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd"
  sudo chmod 755 "/Library/Application Support/org.unixnu.OPDUnlock/opd-unlockd"
  sudo launchctl kickstart -k system/org.unixnu.opd-unlockd 2>/dev/null || true
  echo "UNLOCK_UPGRADE_OK"
'
```

### 可选：安装 `OPDInputMethod`（`librime` + 预编译雾凇拼音 `rime-ice`）

> 从 GitHub Release `v0.3.0` Assets 下载 **`OPDInputMethod.app.tar.zst`**（`39.1 MiB`，SHA-256 `bab4f62afee0c2d587e004dca2331088fe74c996404a171c45aa77b291b2b1fa`，与 `v0.2.3`–`v0.2.5` 一致）：

```bash
rm -rf /tmp/opd-ime && mkdir -p /tmp/opd-ime
zstd -dc OPDInputMethod.app.tar.zst | tar -xf - -C /tmp/opd-ime
scp -r /tmp/opd-ime/OPDInputMethod.app "$TABLET:/tmp/OPDInputMethod.app.new"

ssh "$TABLET" '
  set -e
  pkill -x OPDInputMethod 2>/dev/null || true
  sleep 0.3
  mkdir -p "$HOME/Library/Input Methods"
  rm -rf "$HOME/Library/Input Methods/OPDInputMethod.app"
  mv /tmp/OPDInputMethod.app.new "$HOME/Library/Input Methods/OPDInputMethod.app"
  echo "IME_INSTALL_OK"
'
```

安装后注销或重启一次，在 **系统设置 → 键盘 → 输入法** 中添加 **「OPD 拼音（雾凇）」**，即可与新版 `OPDTouchControl` 虚拟键盘的顶部候选栏零延迟联动。

### 可选：安装 `OPDPenBridge`（OPPO Pencil 3 伴侣 HUD）

```bash
TABLET="macos@<TABLET_IP>"   # 或 USB-C IPv6：macos@fe80::...%enX
rm -rf /tmp/opd-pen && mkdir -p /tmp/opd-pen
zstd -dc releases/companion/OPDPenBridge-kit.tar.zst | tar -xf - -C /tmp/opd-pen
scp -r /tmp/opd-pen/OPDPenBridge.app "$TABLET:/tmp/OPDPenBridge.app.new"
scp /tmp/opd-pen/org.unixnu.opd-pen-bridge.plist "$TABLET:/tmp/org.unixnu.opd-pen-bridge.plist"

ssh "$TABLET" '
  set -e
  launchctl bootout "gui/$(id -u)/org.unixnu.opd-pen-bridge" 2>/dev/null || true
  pkill -f OPDPenBridge 2>/dev/null || true
  sleep 0.3
  rm -rf /Applications/OPDPenBridge.app
  mv /tmp/OPDPenBridge.app.new /Applications/OPDPenBridge.app
  mkdir -p "$HOME/Library/LaunchAgents"
  mv -f /tmp/org.unixnu.opd-pen-bridge.plist "$HOME/Library/LaunchAgents/"
  launchctl bootstrap "gui/$(id -u)" "$HOME/Library/LaunchAgents/org.unixnu.opd-pen-bridge.plist"
  echo "PEN_BRIDGE_OK"
'
```

> 可选（防止首次连接手写笔时 macOS 弹出「键盘设置助理」）：在平板终端执行 `sudo defaults write /Library/Preferences/com.apple.keyboardtype.plist keyboardtype -dict-add "1408-210-0" -int 40`。

---

## 六、升级后验收清单

在平板终端或 SSH 中运行：

```bash
# 1. 一键硬件健康体检（预期 Result: HEALTHY，49/49 TSENS，13/13 子系统，smmu_err=0）
~/bin/opd-hw-check --doctor

# 2. 核验新内核遥测与 3 档 fb_perf 默认值（预期 0，关闭时不产生额外采样开销）
sysctl kern.opd2515.fb_perf

# 3. 核验内核启动参数（应包含 opd-fastchg=61 且不含 diag=1）
sysctl -n kern.bootargs | tr ' ' '\n' | grep -E '^(diag=|opd-fastchg=|opd-stage7=)'

# 4. 核验 v0.3.0 每机身份、AMP Edge 调度、原生亮度、跨容器 ROSV 与 512 KiB klog 环
ioreg -rd1 -c IOPlatformExpertDevice | grep -E "IOPlatformSerialNumber|IOPlatformUUID"
ioreg -r -p IODeviceTree -n chosen -l | grep -E "darwinboot-identity-source|mac-address-wifi0"
ioreg -r -c Opd2515Backlight -l | grep -E "Opd2515Backlight|backlight-control|rawBrightness"
sysctl -n kern.bootargs | tr ' ' '\n' | grep -E '^(armcpu-edge=|gpuprobe=|vmm-hide=)'
df -h / /System/Volumes/Data
bash tools/tablet/opd-materialize-library-apple.sh --check
sysctl kern.opd2515.build_info
sysctl vm.compressor.swap_high_pct
osascript -e '1+1'

# 5. 核验 Display P3 持久化（如已安装 opd-colorspace）与无线笔充驱动就绪
/usr/local/bin/opd-colorspace status 2>/dev/null || true
sysctl kern.opd2515_penchg_status

# 6. （脱线双系统）核验纯 UFS 直接冷启后，插上 USB-C 线宿主机可自动枚举 `/dev/cu.usbmodemOPD25151` 与 ECM 网卡
```

（可选）若已连接 USB-C 串口，也可运行 `python3 scripts/usb_console.py` 输入 `sys health` 核验 `fault_mask=0x0 smmu_err=0`。

---

## 七、（可选）预热系统级 Metal Shader Cache（大幅加速应用首开与图片加载）

`v0.2.0` 已内嵌 231 条 `NativeAdrenoMetal.primelist` 并修复系统级 `ir3` 缓存权限（`0755/0644`）。建议升级后插着电、空闲时在平板终端运行一次预热（支持随时 `Ctrl+C` 中断并在下次从断点续跑）：

```bash
sudo "/Applications/Shader Cache.app/Contents/MacOS/ShaderCacheWorker" --run
```

核心桌面库（`QuartzCore` / `CoreImage` / `Metal` / `MPS*`）预热完成后，`CIContext` 首次冷渲染 JPEG 耗时可由 `222.4 ms` 降至 `21.9 ms`（`-90.1%`），`MTLCreateSystemDefaultDevice()` 由 `151.8 ms` 降至 `80.9 ms`。

---

## 八、快速无损回滚方案

- **仅写入了 `next` 槽位（`stable` 未动）**：开机按住音量上键 → `macOS 27.3` → 直接等待 3 秒或选中 **`macOS 27.3 (Stable)`** 即可秒回旧版。
- **已升格 `stable` 后想回退旧版**：回到原厂 Android（Root ADB），恢复 B.2 中备份的 `esp-backup/unixnu_esp-backup.img`：
  ```bash
  adb push esp-backup/unixnu_esp-backup.img /data/local/tmp/
  adb shell su -c '
    set -e
    dd if=/data/local/tmp/unixnu_esp-backup.img of=/dev/block/by-name/unixnu_esp bs=4M conv=fsync
    blockdev --flushbufs /dev/block/by-name/unixnu_esp
    echo "ROLLBACK_OK"
  '
  ```
  全程不动 `userdata`、`SHNGROOT` 与 `SHNGDATA`，1 分钟完整复原！
