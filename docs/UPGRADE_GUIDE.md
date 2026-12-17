# 从 v0.1.0 安全升级至 v0.2.0 完整指南

> **好消息：这是一次 100% 无损平滑升级！**  
> 本次 `v0.2.0` 的 `kernel.macho.vroot`（`51a95d311f3d`）与 `scratch-data.img`（`adc71c25f5f3`）以及 `UniXNU.efi` / `DarwinBoot.efi` 与 `v0.1.0` **逐字节一致**。你**不需要**重建 `16.395 GiB` macOS 根盘，**不需要**清空 `306 GiB` 个人数据卷，也**不需要**重提外置固件或改写 `BOOTENTRIES` / GPT / `sde88`。

---

## 一、升级兼容性对照表（`v0.1.0` → `v0.2.0`）

| 组件 | 是否需要更新 | 说明 |
|---|:-:|---|
| `16.395 GiB SHNGROOT v2` 系统根盘 | **无需改动** | `kernel.macho.vroot` SHA-256 与 `v0.1.0` 完全一致 |
| `306 GiB SHNGDATA` 持久化数据卷 | **无需改动** | **严禁**在升级时运行 `boot_macos.sh --init-data`（会清空 macOS 数据卷！） |
| 本机外置固件（`vpu40_1v.mbn` / `sensors_registry.bin`） | **无需改动** | `/Users/macos/Library/Firmware/` 原样保留即可 |
| `UniXNU.efi` / `DarwinBoot.efi` / `BOOTENTRIES` / `sde88` / GPT | **无需改动** | 引导器与引导菜单 0 字节变化，无需碰任何底层分区 |
| `OPDUnlock-kit.tar.zst`（锁屏插件） | **无需改动** | 与 `v0.1.0` 逐字节一致 |
| **启动镜像 / ESP 内核套件** | **必须更新** | 更新 `kernel.macho`、`.adt`、`.trustcache`、`.gpuaddon`（含 `NativeAdrenoMetal` + 231 条 `primelist`）及 `unixnu.toml` `args`（移除 `diag=1`，新增 `opd-fastchg=61`） |
| **`OPDTouchControl.app`（`v3.0`）** | **强烈建议更新** | 含重构液态玻璃控制中心、6 枚原生 ControlWidget、硬件监控主窗口、iPadOS 27 键盘/QuickType/分裂键盘/36 键桌面组合键及 `imuOrient` 闪退修复；沿用同一 `Developer ID Application` 签名（`NCZGHKR266`），保留辅助功能 TCC 授权 |
| **`opd-hw-check`（新增 CLI）** | **建议安装** | 零依赖终端体检工具（`opd-hw-check --doctor` / `--json`） |

> **关键提醒（脱线双系统用户必看）**：升级 `p17 unixnu_esp` 时，**不要只拷贝 `kernel.macho*` 而忽略 `unixnu.toml`**！`v0.2.0` 的内核启动参数移除了 `diag=1`（消除 120 Hz 日常掉帧开销）并新增了 `opd-fastchg=61`（默认启用 SuperVOOC v5 原厂快充）。请使用本仓库提供的 `scripts/prepare_esp_upgrade.py` 自动生成并仅更新目标槽位的 `args`。

---

## 二、第 0 步：更新仓库并校验新镜像（所有用户必做）

```bash
cd OPPO-Pad-Mini-macOS-Release
git pull --ff-only origin main

# 仅解压并核验 SHA-256（0 写盘）
bash scripts/boot_macos.sh --decompress-only
```

核对解压后 `releases/opd2515-macos-27.3-boot.img` 的 SHA-256 与 `releases/SHA256SUMS.txt` 一致（`84d0cad429dc2f679928041eb66876c2697f70a2372d279e026a606eec7d4b5e`）。

---

## 三、路线 A：仅使用联机 `fastboot boot` 纯内存启动的用户（零写盘）

1. 让平板进入 **GBL Fastboot**（如正在运行 macOS，直接点 `OPDTouchControl` 底部 **「GBL Fastboot」** 或串口发 `reboot gbl`；关机态按「音量上键 + 电源键」→ `Entering Boot Menu` 松手等 3 秒 → `Enter Fastboot`）。
2. 执行只读体检并直接纯内存启动（**切勿加 `--init-data`！**）：
   ```bash
   bash scripts/check_prereqs.sh
   bash scripts/boot_macos.sh
   ```
3. 进入桌面后，继续执行下方 **[第五节：更新随行套件](#五更新随行套件opdtouchcontrolapp--opd-hw-check)** 即可完成全部升级！

---

## 四、路线 B：已部署 `p17 unixnu_esp` 脱线双系统的用户（双槽位安全升级）

> **三条安全铁律**：
> 1. 严禁触碰 `boot_a`、`boot_b`、`abl_*`、`xbl_*`、`sde88`（`efisp`）、`persist`、GPT 与 `p16 unixnu`。
> 2. **先 RAM 试跑 → 再备份 `unixnu_esp` → 先写 `next` 槽位验通 → 最后再升格 `stable`**，任何一步翻车都能 1 秒退回旧版 `Stable`。
> 3. 全程只在已挂载的 `/dev/block/by-name/unixnu_esp`（`sda17`）文件系统内替换文件，不改分区表、不重格式化。

### B.1 零写盘 RAM 试跑（强烈建议，30 秒验证兼容性）

得益于 `UniXNU.efi` 的 RAMDisk 优先补丁，直接从 GBL Fastboot 执行 `bash scripts/boot_macos.sh` 即可在不修改 `p17 unixnu_esp` 的前提下试跑 `v0.2.0`：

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
  dd if=/dev/block/by-name/unixnu_esp of=/data/local/tmp/unixnu_esp-v0.1.0.img bs=4M conv=fsync
  mkdir -p /data/local/tmp/esp_mnt
  mount -t vfat -o ro /dev/block/by-name/unixnu_esp /data/local/tmp/esp_mnt
  cp /data/local/tmp/esp_mnt/EFI/UniXNU/unixnu.toml /data/local/tmp/unixnu.toml.orig
  umount /data/local/tmp/esp_mnt
'
adb pull /data/local/tmp/unixnu_esp-v0.1.0.img esp-backup/
adb pull /data/local/tmp/unixnu.toml.orig esp-backup/
shasum -a 256 esp-backup/unixnu_esp-v0.1.0.img esp-backup/unixnu.toml.orig > esp-backup/SHA256SUMS.txt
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
- 生成 `esp-stage/next/unixnu.toml`，**仅修改 `id = "macos-next"` 的 `args`**，并在终端打印启动参数 diff（预期 `removed: diag=1`、`added: opd-fastchg=61`），`macos-stable` 保持 100% 不变。

### B.4 写入 `next` 槽位并校验 SHA-256

```bash
adb shell 'rm -rf /data/local/tmp/opd_next && mkdir -p /data/local/tmp/opd_next'
adb push esp-stage/next/Payloads /data/local/tmp/opd_next/
adb push esp-stage/next/unixnu.toml /data/local/tmp/opd_next/unixnu.toml

adb shell su -c '
  set -e
  mkdir -p /data/local/tmp/esp_mnt
  mount -t vfat -o rw /dev/block/by-name/unixnu_esp /data/local/tmp/esp_mnt
  DST=/data/local/tmp/esp_mnt/EFI/UniXNU

  for f in kernel-next.macho kernel-next.macho.adt kernel-next.macho.vroot kernel-next.macho.trustcache kernel-next.macho.gpuaddon; do
    cp "/data/local/tmp/opd_next/Payloads/$f" "$DST/Payloads/$f.tmp"
    mv -f "$DST/Payloads/$f.tmp" "$DST/Payloads/$f"
  done

  (cd "$DST/Payloads" && sha256sum -c /data/local/tmp/opd_next/Payloads/SHA256SUMS-next.txt)

  cp /data/local/tmp/opd_next/unixnu.toml "$DST/unixnu.toml.tmp"
  mv -f "$DST/unixnu.toml.tmp" "$DST/unixnu.toml"

  sync
  umount /data/local/tmp/esp_mnt
  echo "NEXT_SLOT_OK"
'
```

确认终端打印 `NEXT_SLOT_OK` 且 5 个文件全部 `OK`！

### B.5 拔线验证 `next` 槽位启动

1. 拔掉 USB-C 线，重启平板并在开机时按住 **音量上键（Vol+）** → 在 SuperFb 菜单选择 **`macOS 27.3`**。
2. 在 UniXNU 3 秒菜单内用音量键选中 **`OPPO Pad Mini (OPD2515) - macOS 27.3 (Next / Canary)`** 按电源键启动。
3. 进入桌面后，先完成下方 **[第五节](#五更新随行套件opdtouchcontrolapp--opd-hw-check)** 与 **[第六节：升级后验收](#六升级后验收清单)**。

### B.6 确认无误后，将 `v0.2.0` 升格至默认 `stable` 槽位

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

  (cd "$DST/Payloads" && sha256sum -c /data/local/tmp/SHA256SUMS-stable.txt)

  cp /data/local/tmp/unixnu.toml.stable "$DST/unixnu.toml.tmp"
  mv -f "$DST/unixnu.toml.tmp" "$DST/unixnu.toml"

  sync
  umount /data/local/tmp/esp_mnt
  echo "STABLE_SLOT_OK"
'
```

至此，`stable` 与 `next` 双槽位均已同步至 `v0.2.0`，平时直接按电源键即可脱线启动最新版 macOS！

---

## 五、更新随行套件（`OPDTouchControl.app` + `opd-hw-check`）

进入 `v0.2.0` macOS 桌面后，通过 Wi-Fi SSH 或 USB-C `en1` IPv6 SSH 在宿主机执行：

```bash
TABLET="macos@<TABLET_IP>"   # 或 USB-C IPv6：macos@fe80::...%enX

# 1. 解压新版 OPDTouchControl.app (v3.0) 与 opd-hw-check
rm -rf /tmp/opd-v020 && mkdir -p /tmp/opd-v020
zstd -dc releases/companion/OPDTouchControl.app.tar.zst | tar -xf - -C /tmp/opd-v020
zstd -dc releases/companion/opd-hw-check.tar.zst | tar -xf - -C /tmp/opd-v020

# 2. 推送至平板临时目录
scp -r /tmp/opd-v020/OPDTouchControl.app "$TABLET:/tmp/OPDTouchControl.app.new"
scp /tmp/opd-v020/opd-hw-check "$TABLET:/tmp/opd-hw-check.new"

# 3. 原子替换并重启控制中心（沿用同一 Developer ID 签名，保留辅助功能 TCC 授权）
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

> 提示：你也可以在菜单栏点击 `OPDTouchControl` 图标 → 打开 **硬件监控 / 设置** 独立窗口，或在系统控制中心编辑界面添加 6 枚原生控制磁贴（触控模式 / 虚拟键盘 / 方向锁定 / 自动旋转 / 自动亮度 / 80% 护电池）。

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

- **仅写入了 `next` 槽位（`stable` 未动）**：开机按住音量上键 → `macOS 27.3` → 直接等待 3 秒或选中 **`macOS 27.3 (Stable)`** 即可秒回 `v0.1.0`。
- **已升格 `stable` 后想回退 `v0.1.0`**：回到原厂 Android（Root ADB），恢复 B.2 中备份的 `esp-backup/unixnu_esp-v0.1.0.img`：
  ```bash
  adb push esp-backup/unixnu_esp-v0.1.0.img /data/local/tmp/
  adb shell su -c '
    set -e
    dd if=/data/local/tmp/unixnu_esp-v0.1.0.img of=/dev/block/by-name/unixnu_esp bs=4M conv=fsync
    blockdev --flushbufs /dev/block/by-name/unixnu_esp
    echo "ROLLBACK_OK"
  '
  ```
  全程不动 `userdata`、`SHNGROOT` 与 `SHNGDATA`，1 分钟完整复原！
