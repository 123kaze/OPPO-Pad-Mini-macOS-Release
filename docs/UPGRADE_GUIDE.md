# 从 v0.1.0–v0.3.2 安全升级至 v0.4.0 完整指南

> **好消息：这是一次 100% 无损平滑升级（512 GB 与 12+256 GB 机型通用）！**  
> 本次 `v0.4.0` 的 `kernel.macho.vroot`（`51a95d311f3d`）与 `scratch-data.img`（`adc71c25f5f3`）与所有旧版（`v0.1.0`–`v0.3.2`）**逐字节一致**；`DarwinBoot.efi`（`5f0c2ef9…`）也与 `v0.3.0`–`v0.3.2` 完全一致。你**不需要**重建 `16.395 GiB` macOS 根盘，**不需要**清空 `SHNGDATA` 个人数据卷（无论 512 GB 的 `306 GiB` 还是 **256 GB 的 `96/128 GiB` 自定义种子**），也**不需要**重提外置固件或改写 `BOOTENTRIES` / GPT / `sde88`。  
> **本次 `v0.4.0` 重点变化（必须同步更新全部 5 个内核组件！）**：`v0.4.0` 同时更新了 `kernel.macho`、`kernel.macho.adt`（117 px 原生圆角与菜单栏 fixups）、**`kernel.macho.gpuaddon`**（`AdrenoMetal` `IOSurfaceGetSeed` 防闪烁 + 照片 `BGR10_XR` 回退）与 **`kernel.macho.trustcache`**（含 `OPDCamera` 双摄静态信任模块与新版 `NativeAdrenoMetal` 签名）。升级 `p17 unixnu_esp` 时**务必同步替换全部 5 个 `kernel-*.macho*` 文件**（切勿只替换 `kernel.macho`！）。  
> **双槽位 Boot Guard & FDT-less 兜底（推荐同步更新 `UniXNU.efi`）**：`v0.4.0` 更新了 `releases/efi/UniXNU.efi`（`115,712 B`，SHA-256 `45c277c7…`），在无 FDT 的 BDS 引导路径下也可正常驱动 PMK8550 `sdam@7100@0xb8` 双槽位自动回退。不更新旧版 `UniXNU.efi` 仍可正常启动，但推荐按步骤 B.3–B.4 一并更新。  
> **合规免电脑双槽 OTA（`opd-updater v2.0`）**：升级并安装新版 `OPDTouchControl.app`（内置 `opd-updater v2.0` 与 `ota_local_build.py`）后，支持 **3 种 100% 开源合规的双槽升级模式**（均由 Ed25519 签名、`p17` 写租约与 `BootGuard` 自动回退保护，GitHub Releases 绝不分发 Apple/高通闭源二进制或 GPLv2 链接内核）：
> 1. **开源组件极速在线 OTA（`oss_only`）**：3 秒在线更新纯开源 `UniXNU.efi`、`DarwinBoot.efi` 与 `OPDTouchControl` / `OPDCamera` / `OPDPenBridge` / `OPDUnlock` 等随行套件（无需编译器、不触碰内核）；
> 2. **免外接电脑 · 平板本机增量编译双槽 OTA（`source_build`）**：在平板终端执行一次 `sudo opd-updater init-builder`（克隆 `UniXNU`、从 Apple 官方 CDN HTTP Range 直拉并校验 26C5035r `KernelCache`、导入你本机提取的固件），之后直接在 **「OPPO Pad 控制中心 → 系统更新」** 点一键更新——平板自动下载几 MB 的已验签纯开源源码包，用 8 核 Oryon 在本机增量编译并执行纯 Python `XnuPrelink`，自动写入 `p17` `macos-next` 槽位并经 `BootGuard` 重启试飞；
> 3. **本地离线拖入升级（`local_bootimg`）**：把自己在 Mac 上用 `build_and_audit.sh` 编译出的 `boot.img` / `.img.zst` 直接拖入 **「OPPO Pad 控制中心 → 系统更新」** 即可完成双槽试飞与晋升，无需切回 Android！

---

## 一、升级兼容性对照表（`v0.1.0`–`v0.3.2` → `v0.4.0`）

| 组件 | 从 `v0.3.0`–`v0.3.2` 升级 | 从 `v0.2.2`–`v0.2.5` 升级 | 从 `v0.1.0`–`v0.2.1` 升级 | 说明 |
|---|:-:|:-:|:-:|---|
| `16.395 GiB SHNGROOT v2` 系统根盘 | **无需改动** | **无需改动** | **无需改动** | `kernel.macho.vroot` SHA-256（`51a95d31…`）与所有旧版完全一致 |
| `SHNGDATA` 持久化数据卷（512 GB `306 GiB` / 256 GB `96–150 GiB`） | **无需改动** | **无需改动** | **无需改动** | **严禁**在升级时运行 `boot_macos.sh --init-data`（会清空 macOS 数据卷！）；256 GB 机型继续保留原有自定义 `scratch-data.img`（`prepare_esp_upgrade.py` 不会覆盖它） |
| 本机外置固件（`vpu40_1v.mbn` / `sensors_registry.bin`） | **无需改动** | **无需改动** | **无需改动** | `/Users/macos/Library/Firmware/` 原样保留即可 |
| `BOOTENTRIES` / `sde88` / GPT | **无需改动** | **无需改动** | **无需改动** | 底层分区表与启动菜单 0 字节变化，无需碰任何底层分区 |
| `UniXNU.efi`（脱线双系统） | **推荐更新**（启用 FDT-less Boot Guard） | **推荐更新** | **推荐更新** | `v0.4.0`（`115,712 B`，SHA-256 `45c277c7…`）：补齐 FDT-less BDS 启动路径的 PMK8550 Boot Guard 兜底；保留旧版 `UniXNU.efi` 仍可正常启动 |
| **`DarwinBoot.efi`（脱线双系统）** | **无需改动** | **必须更新** | **必须更新** | 与 `v0.3.0`–`v0.3.2` 逐字节一致（`60,928 B`，SHA-256 `5f0c2ef9…`）：自动派生并持久化每机独立硬件身份（`EFI\UniXNU\IDENTITY.BIN`） |
| **启动镜像 / ESP 内核组件** | **必须更新（全部 5 文件）** | **必须更新（全部 5 文件）** | **必须更新（全部 5 文件）** | `v0.4.0` 同时更新 `kernel.macho`（`2ffa1e71…`）、`.adt`（`45f43aac…`）、`.gpuaddon`（`e80d84ba…`）与 `.trustcache`（`74d8f0df…`）：含双摄/手电筒、OTA p17 租约、117 px 圆角与菜单栏、系统钥匙串 `-6` 与 `AdrenoMetal` 照片/视频修复 |
| **`unixnu.toml` 启动参数 `args`** | **按需更新**（补 `[ui] scale = 4` / Boot Guard） | **必须更新** | **必须更新** | 内核 `args` 与 `v0.3.0`–`v0.3.2` 逐字节一致；推荐使用 `prepare_esp_upgrade.py --existing-toml --set-ui-scale 4 --enable-boot-guard` 自动补齐竖屏缩放与 Boot Guard |
| `OPDTouchControl.app` | **强烈推荐更新** | **强烈推荐更新** | **强烈推荐更新** | `v0.4.0`（`2.95 MiB`，签名 `NCZGHKR266`）：新增 **Liquid Glass「系统更新」双槽 OTA 页签（内嵌 `opd-updater`）** 与 **后置手电筒开关**，保留原有 TCC 授权 |
| `OPDCamera-kit.tar.zst`（前后双摄） | **推荐安装** | **推荐安装** | **推荐安装** | **`v0.4.0` 新增**（`30 KiB`，免 `sudo` 用户域 `install.sh`）：原生 macOS 27.3 `CMIOExtension` 前后双摄 Provider（CDHash `881878b2…` 已预置在 `v0.4.0` `.trustcache` 中） |
| `opd-colorspace`（Display P3 守护进程） | **已装则无需改动** | **已装则无需改动 / 建议安装** | **强烈建议安装** | 仓库内置 `tools/tablet/install-opd-colorspace.sh`：冷开机自动绑定 `Display P3.icc`，消除 `WindowServer` `ColorSync/pow()` 软解空转 |
| `OPDUnlock-kit.tar.zst`（锁屏插件） | **无需改动** | **无需改动** | **建议更新** | 与 `v0.2.2`–`v0.3.2` 逐字节一致 |
| `OPDInputMethod.app.tar.zst`（GitHub Release） | **已装 `v0.3.1+` 则无需改动** | **按需更新** | **可选安装** | 与 `v0.3.1` 一致（`40.4 MiB`，仅托管在 GitHub Release Assets，含统一 Liquid Glass 图标） |
| `opd-hw-check`（CLI） | **无需改动** | **无需改动** | `v0.1.0` 建议安装 | 与 `v0.2.0`–`v0.3.2` 逐字节一致 |
| `OPDPenBridge-kit.tar.zst` | **已装 `v0.3.1+` 则无需改动** | **按需更新** | **可选安装** | 与 `v0.3.1` 一致（`1.3 MiB`，仅 `OPPO Pencil 3` 用户需要，含统一 Liquid Glass 图标） |

> **关键提醒（脱线双系统用户必看）**：
> - 升级 `p17 unixnu_esp` 时，**务必同时替换 `EFI/UniXNU/Drivers/DarwinBoot.efi` 并用 `prepare_esp_upgrade.py --existing-toml` 更新 `unixnu.toml`**（仅换内核而不移除旧 `unixnu.toml` 里的 `vmm-hide=` 会导致 Apple ID 16 进程隐藏列表被旧命令行覆盖，下方步骤 B.3–B.4 已包含完整命令）。
> - 首次使用 `v0.3.0` `DarwinBoot.efi` 引导时，会自动在现有 `EFI\UniXNU\` 目录下生成 64 字节的 `IDENTITY.BIN`（不会覆盖已有文件，也不会触碰 `efisp`），之后每次重启均保持同一套本机独立硬件身份。
> - **存量旧 Data 分区修复 `xcode-select --install` / `.pkg` 安装（Issue #4，含 `0030` 补丁的内核）**：因 SIP 开启时 `rootless.conf` 会阻止用户态替换 `/Library/Apple` 软链，包含 `0030` 的内核会在早期启动（`native_owner_macos_data_prepare`）中**自动、幂等地**将旧版 `/System/Volumes/Data/Library/Apple` 软链拆分为与新版 Data seed 一致的目录布局（`Extensions` / `LaunchAgents` / `LaunchDaemons` / `Receipts` 实体化为真实目录，总计约 `2.2 MiB`，避免 `kernelmanagerd` 因 `Extensions` 为软链报 `ENOTDIR`；`InstallerSandboxes` 为可写实体目录；其余大体积只读目录 `Library` / `usr` / `CoreServices` / `PrivateFrameworks` 仍保持软链指向只读模板）。升级进桌面后可执行 `bash tools/tablet/opd-materialize-library-apple.sh --check` 确认返回 `OK`（如需在关闭 SIP / 恢复环境下离线完整实体化副本，亦可运行 `sudo bash tools/tablet/opd-materialize-library-apple.sh`）。

---

## 二、第 0 步：更新仓库并在本地构建新镜像（所有用户必做）

```bash
cd OPPO-Pad-Mini-macOS-Release
git pull --ff-only origin main

# 校验仓库内开源 EFI 与随行套件 SHA-256
(cd releases && shasum -a 256 -c SHA256SUMS.txt)

# 按 docs/BUILD_FROM_SOURCE.md 在本地增量编译新版启动镜像（输出 out/opd2515-stage6b.img）
bash scripts/build_and_audit.sh
```

> 本地构建完成后，可将 `out/opd2515-stage6b.img` 直接用于下方 RAM 试跑、`prepare_esp_upgrade.py` 或拖入 `OPDTouchControl → 系统更新` 离线双槽升级。

---

## 三、路线 A：仅使用联机 `fastboot boot` 纯内存启动的用户（零写盘）

1. 让平板进入 **GBL Fastboot**（如正在运行 macOS，直接点 `OPDTouchControl` 底部 **「GBL Fastboot」** 或串口发 `reboot gbl`；关机态按「音量上键 + 电源键」→ `Entering Boot Menu` 松手等 3 秒 → `Enter Fastboot`）。
2. 执行只读体检并直接纯内存启动（**切勿加 `--init-data`！**）：
   ```bash
   # 512 GB 机型（默认 306 GiB 种子）
   bash scripts/check_prereqs.sh
   bash scripts/boot_macos.sh

   # 12+256 GB 机型（务必继续传入装机时的同一份自定义种子，例如 data-128g.dbr.zst / data-96g.dbr.zst）
   bash scripts/check_prereqs.sh --seed ./data-128g.dbr.zst
   bash scripts/boot_macos.sh --seed ./data-128g.dbr.zst
   ```
3. 进入桌面后，继续执行下方 **[第五节：更新随行套件](#五更新随行套件opdtouchcontrolapp--opdunlock--可选-opdinputmethod)** 即可完成全部升级！

---

## 四、路线 B：已部署 `p17 unixnu_esp` 脱线双系统的用户（双槽位安全升级）

> **三条安全铁律**：
> 1. 严禁触碰 `boot_a`、`boot_b`、`abl_*`、`xbl_*`、`sde88`（`efisp`）、`persist`、GPT 与 `p16 unixnu`。
> 2. **先 RAM 试跑 → 再备份 `unixnu_esp` → 先写 `next` 槽位验通 → 最后再升格 `stable`**，任何一步翻车都能 1 秒退回旧版 `Stable`。
> 3. 全程只在已挂载的 `/dev/block/by-name/unixnu_esp`（`sda17`）文件系统内替换文件，不改分区表、不重格式化。

### B.1 零写盘 RAM 试跑（强烈建议，30 秒验证兼容性）

得益于 `UniXNU.efi` 的 RAMDisk 优先补丁，直接从 GBL Fastboot 执行 `bash scripts/boot_macos.sh` 即可在不修改 `p17 unixnu_esp` 的前提下试跑 `v0.4.0`：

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
# 推荐顺带加上 --set-ui-scale 4 与 --enable-boot-guard：
# 为竖屏 1680x2520 补齐 `[ui] scale = 4` 并开启双槽位 Boot Guard 自动回退配置
python3 scripts/prepare_esp_upgrade.py out/opd2515-stage6b.img \
  --slot next \
  --existing-toml esp-backup/unixnu.toml.orig \
  --set-ui-scale 4 \
  --enable-boot-guard \
  --out esp-stage/next
```

> **256 GB 机型提示**：`prepare_esp_upgrade.py` 仅更新 5 个 `kernel-next.macho*` 文件与 `unixnu.toml`，**不会覆盖**你 `p17` 上原有的 256 GB 自定义 `Payloads/scratch-data.img`，全程与 512 GB 完全一致！

脚本会：
- 从新镜像解出 5 个内核组件并重命名为 `kernel-next.macho{,.adt,.vroot,.trustcache,.gpuaddon}`；
- 生成 `esp-stage/next/Payloads/SHA256SUMS-next.txt`；
- 生成 `esp-stage/next/unixnu.toml`，**仅修改 `id = "macos-next"` 的 `args`**，并在终端打印启动参数 diff（从 `v0.2.5` 升级时预期 `added: armcpu-edge=1, gpuprobe=215`、`removed: gpuprobe=7, vmm-hide=...`），`macos-stable` 保持 100% 不变。

### B.4 写入 `next` 槽位、`DarwinBoot.efi`（及可选 `UniXNU.efi`）并校验 SHA-256

```bash
adb shell 'rm -rf /data/local/tmp/opd_next && mkdir -p /data/local/tmp/opd_next'
adb push esp-stage/next/Payloads /data/local/tmp/opd_next/
adb push esp-stage/next/unixnu.toml /data/local/tmp/opd_next/unixnu.toml
adb push releases/efi/DarwinBoot.efi /data/local/tmp/opd_next/DarwinBoot.efi
# 可选（启用双槽位 Boot Guard 自动回退时一并推送新版 UniXNU.efi）：
adb push releases/efi/UniXNU.efi /data/local/tmp/opd_next/UniXNU.efi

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

  # 可选：同步更新 UniXNU.efi（启用双槽位 Boot Guard）
  if [ -f /data/local/tmp/opd_next/UniXNU.efi ]; then
    cp /data/local/tmp/opd_next/UniXNU.efi "$DST/UniXNU.efi.tmp"
    mv -f "$DST/UniXNU.efi.tmp" "$DST/UniXNU.efi"
    cp /data/local/tmp/opd_next/UniXNU.efi "/data/local/tmp/esp_mnt/EFI/BOOT/BOOTAA64.EFI.tmp"
    mv -f "/data/local/tmp/esp_mnt/EFI/BOOT/BOOTAA64.EFI.tmp" "/data/local/tmp/esp_mnt/EFI/BOOT/BOOTAA64.EFI"
    echo "45c277c7aaefe253273a6cb5253708f0c23d339f5904f0482bed9e177afeec8e  $DST/UniXNU.efi" | sha256sum -c -
  fi

  cp /data/local/tmp/opd_next/unixnu.toml "$DST/unixnu.toml.tmp"
  mv -f "$DST/unixnu.toml.tmp" "$DST/unixnu.toml"

  sync
  umount /data/local/tmp/esp_mnt

  # 可选：若启用了双槽位 Boot Guard，也同步更新 SuperFb 入口的 /mnt/vendor/persist/efisp/UniXNU.efi
  if [ -f /data/local/tmp/opd_next/UniXNU.efi ] && [ -f /mnt/vendor/persist/efisp/UniXNU.efi ]; then
    cp /mnt/vendor/persist/efisp/UniXNU.efi /mnt/vendor/persist/efisp/UniXNU.efi.bak
    cp /data/local/tmp/opd_next/UniXNU.efi /mnt/vendor/persist/efisp/UniXNU.efi.tmp
    chmod 666 /mnt/vendor/persist/efisp/UniXNU.efi.tmp
    mv -f /mnt/vendor/persist/efisp/UniXNU.efi.tmp /mnt/vendor/persist/efisp/UniXNU.efi
    echo "45c277c7aaefe253273a6cb5253708f0c23d339f5904f0482bed9e177afeec8e  /mnt/vendor/persist/efisp/UniXNU.efi" | sha256sum -c -
  fi
  sync
  echo "NEXT_SLOT_OK"
'
```

确认终端打印 `NEXT_SLOT_OK` 且 5 个内核组件与 `DarwinBoot.efi` 全部 `OK`！

### B.5 拔线验证 `next` 槽位启动

1. 拔掉 USB-C 线，重启平板并在开机时按住 **音量上键（Vol+）** → 在 SuperFb 菜单选择 **`macOS 27.3`**。
2. 在 UniXNU 3 秒菜单内用音量键选中 **`OPPO Pad Mini (OPD2515) - macOS 27.3 (Next / Canary)`** 按电源键启动。
3. 进入桌面后，先完成下方 **[第五节](#五更新随行套件opdtouchcontrolapp--opdunlock--可选-opdinputmethod)** 与 **[第六节：升级后验收](#六升级后验收清单)**。

### B.6 确认无误后，将 `v0.4.0` 升格至默认 `stable` 槽位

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

python3 scripts/prepare_esp_upgrade.py out/opd2515-stage6b.img \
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

至此，`stable` 与 `next` 双槽位均已同步至 `v0.4.0`，平时直接按电源键即可脱线启动最新版 macOS！

### B.8 （`v0.4.0` 新增）原生双槽 OTA 升级（免切 Android / 免电脑线）

升至 `v0.4.0` 并更新新版 `OPDTouchControl.app` 后，后续版本更新可直接在 macOS 桌面完成：
1. 打开 **OPPO Pad 控制中心（`OPDTouchControl`）→「系统更新」**（或在终端执行 `sudo opd-updater stage-next --release <tag>` / `--local opd2515-<tag>.opdpkg`）；
2. `opd-updaterd` 自动校验 Ed25519 签名与 4 项安全门禁，仅按差异下载变更组件，并在短时租约保护下写入 `p17` `macos-next` 槽位后立即回锁只读；
3. 重启自动试飞 `macos-next`（连续 2 次未进桌面则由 `UniXNU.efi` Boot Guard 自动回退 `macos-stable`）；
4. 进桌面稳定后点击 **「晋升至 Stable」**（或 `sudo opd-updater promote-stable`）即可完成双槽同步。

### B.7 （进阶快车道）0 切 Android：经 `0x3d` GBL Fastboot 极速更新 `p17 unixnu_esp`

如果你已经完成过一次 `esp-backup/unixnu_esp-backup.img`（`512 MiB`）整分区备份，并已在 macOS 桌面配好 `0x3d` 0 按键进入 GBL Fastboot，后续升级无需反复切回 Android 挂载 `vfat`——可以直接在宿主机修改本地 `512 MiB` FAT32 镜像副本（保留其中的 `IDENTITY.BIN` 与 256 GB 机型的自定义 `scratch-data.img`），再通过 GBL Fastboot 一条命令更新 `unixnu_esp`（仅耗时约 11 秒）：

> [!CAUTION]
> **严守红线**：下方 `fastboot flash` 的目标分区名**只允许是 `unixnu_esp`（LUN0 `p17`）**！**严禁**对 `efisp`、`boot_a`、`abl_*`、`xbl_*`、`persist` 或 `unixnu` 执行 `fastboot flash`！执行前务必先确认 `fastboot getvar product` 为 `canoe` 且 `fsck_msdos -n` 零错误。

```bash
# 1. 在 macOS 宿主机复制一份本地备份，挂载并更新 next 槽位（保留原 IDENTITY.BIN 与 scratch-data.img）
cp esp-backup/unixnu_esp-backup.img esp-stage/unixnu_esp-next.img
# （用 mtools mcopy 或 hdiutil attach 将 esp-stage/next/Payloads/*、DarwinBoot.efi 与 unixnu.toml 拷入镜像并安全卸载）
fsck_msdos -n esp-stage/unixnu_esp-next.img

# 2. 在平板 macOS 点 OPDTouchControl「GBL Fastboot」（或串口 reboot gbl）免按键进入 FASTBOOT MODE
fastboot getvar product   # 必须返回 canoe！
fastboot flash unixnu_esp esp-stage/unixnu_esp-next.img
fastboot reboot
```

---

## 五、更新随行套件（`OPDTouchControl.app` + `opd-colorspace` + 可选套件）

进入 `v0.4.0` macOS 桌面后，通过 Wi-Fi SSH 或 USB-C `en1` IPv6 SSH 在宿主机执行（强烈推荐更新 `OPDTouchControl.app` 以获得「系统更新」双槽 OTA 页签、后置手电筒、USB-C OTG 一键控制与首次安装引导，并安装 `OPDCamera-kit.tar.zst` 启用前后双摄）：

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

### 推荐安装：`OPDCamera`（`v0.4.0` 新增，原生前后双摄像头 `CMIOExtension`，免 `sudo`）

`v0.4.0` 已在内核信任缓存（`kernel.macho.trustcache`）中预置 `OPDCamera.systemextension` 签名，无需重编或关闭 SIP，直接执行用户域安装脚本即可在 QuickTime Player / 浏览器 WebRTC 中原生调用前后双摄：

```bash
rm -rf /tmp/opd-cam && mkdir -p /tmp/opd-cam
zstd -dc releases/companion/OPDCamera-kit.tar.zst | tar -xf - -C /tmp/opd-cam
scp -r /tmp/opd-cam "$TABLET:/tmp/opd-cam"
ssh "$TABLET" 'bash /tmp/opd-cam/install.sh && rm -rf /tmp/opd-cam'
# 安装后验证（应列出 OPD2515 SC1320CS 13MP 与 OPD2515 SC820CS 8MP）：
ssh "$TABLET" 'system_profiler SPCameraDataType'
```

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

> 从 GitHub Release `v0.3.1` Assets 下载 **`OPDInputMethod.app.tar.zst`**（`40.4 MiB`，SHA-256 `57b594cf191b25d15386d070bbf429c77c7890dbe50ba2f8a0774250ddc6c297`，新增 Liquid Glass 图标）：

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
