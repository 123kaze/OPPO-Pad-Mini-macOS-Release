# 💽 脱离电脑线无损双系统完整教程（Android ↔ macOS）

完成本教程后，你的 OPPO Pad Mini 将彻底告别电脑数据线：
- **平时按电源键直接启动默认系统**（自动记住你上次选择的 Android 或 macOS）；
- **开机按住「音量上键」1 秒**弹出 SuperFb 引导菜单，自由切换 **`macOS 27.3`** 与 **`Normal Boot`（原厂 Android）**；
- **内置双内核保底槽位（`Stable` + `Next / Canary`）**：未来升级新内核测试翻车也能秒切回 `Stable`，永不失联（已部署双系统的用户升级至 `v0.2.0` 请直接查看 **[从 v0.1.0 安全升级指南](UPGRADE_GUIDE.md)**）；
- **零破坏原厂系统**：全程 **0 字节改写** `boot_a`、`abl_*`、`xbl_*`、`sde88`（`efisp`）与 Android `userdata`！

---

## ⚠️ 动手前必读：三条生死红线

1. **【极其关键】`p17 unixnu_esp` 绝对不能设为 `EF00`（EFI System Partition），必须设为 `0700`（Microsoft Basic Data）！**
   - **原因**：SuperFb / GBL 启动时会按 LUN0 → LUN4 顺序扫描第一个类型为 `EF00` 的分区作为 `efisp` 配置存储区。如果在 LUN0（`sda`）上新建一个 `EF00` 分区，会抢占 LUN4 原厂 `efisp`（`sde88`），导致引导菜单与 `sfb-oneshot` 错乱！
   - **正解**：将 `p17 unixnu_esp` 设为 **`0700` Microsoft Basic Data（`EBD0A0A2-B9E5-4433-87C0-68B6B72699C7`）+ FAT32（4096 B 扇区）**。UEFI `SimpleFileSystemProtocol` 原生挂载所有 FAT32 分区，而 SuperFb 只认 `EF00`，二者 100% 物理隔离！
2. **严禁改写原厂 `sde88`（`efisp` 块设备）**：`BOOTENTRIES` 位于 `/mnt/vendor/persist/efisp/`，只需往该目录拷入 `UniXNU.efi` 并追加一行菜单即可，保持 `Normal Boot:ABL_normal.efi` 默认项不变。
3. **改盘前必须完成只读备份**：务必先通过 Root ADB 备份 LUN0/LUN4 主备 GPT 扇区与原始 `BOOTENTRIES` 至电脑本地，保留 1 分钟 100% 还原能力。

---

## 一、无损分区布局参考（LUN0 `/dev/block/sda`，4096 B 扇区）

| 分区号 | 分区名 | LBA 范围 / 容量 | GPT 类型 | 说明 |
|---|---|---|---|---|
| `p1..p15` | 原厂分区 / `userdata` | **原样不变（0 字节改动）** | 原样不变 | 原厂 Android 系统与全部数据 0 风险 |
| `p16` | `unixnu` | 收缩尾部 `512 MiB`（`328.0 → 327.5 GiB`） | 原样不变 | 仅回收尾部未分配余量，距 `306 GiB SHNGDATA` 仍有 `1.49 GiB` 安全保护带 |
| **`p17`（新增）** | **`unixnu_esp`** | 尾部 **`512.00 MiB`**（1 MiB 对齐） | **`0700` Microsoft Basic Data** | 4096 B 扇区 FAT32，存放双内核套件与 `DarwinBoot.efi` |

> **空间精算**：单套内核套件（`kernel.macho` + `.gpuaddon` + `.trustcache` + `.adt` + `.vroot`）约 `145.8 MiB`，双槽位（`kernel-stable` + `kernel-next`）+ 共享 `scratch-data.img`（`18.99 MiB`，`PersistOverlay` 必需不可省略）合计约 **`310.7 MiB`**，`512 MiB` 分区余量充裕。

---

## 二、第 1 步：全量只读备份（在原厂 Android Root ADB 下执行）

```bash
mkdir -p backup-dualboot
adb shell su -c '
  dd if=/dev/block/sda of=/data/local/tmp/sda-gpt-primary.bin bs=4096 count=6
  LAST_LBA=$(($(blockdev --getsize64 /dev/block/sda) / 4096))
  dd if=/dev/block/sda of=/data/local/tmp/sda-gpt-backup.bin bs=4096 skip=$((LAST_LBA - 5)) count=5
  dd if=/dev/block/sde88 of=/data/local/tmp/efisp-sde88.bin bs=4096
  cp /mnt/vendor/persist/efisp/BOOTENTRIES /data/local/tmp/BOOTENTRIES.orig
'
adb pull /data/local/tmp/sda-gpt-primary.bin backup-dualboot/
adb pull /data/local/tmp/sda-gpt-backup.bin  backup-dualboot/
adb pull /data/local/tmp/efisp-sde88.bin     backup-dualboot/
adb pull /data/local/tmp/BOOTENTRIES.orig    backup-dualboot/
shasum -a 256 backup-dualboot/* > backup-dualboot/SHA256SUMS.txt
```

请确认 `backup-dualboot/` 四个文件全部非空并妥善保存！

---

## 三、第 2 步：在电脑端一键解包双系统 ESP 文件树

本仓库提供了零依赖脚本 `scripts/extract_esp_kit.py`，可直接从 `opd2515-macos-27.3-boot.img` 中拆出全部双系统所需文件：

```bash
# 1. 确保已解压启动镜像
bash scripts/boot_macos.sh --decompress-only

# 2. 提取 UniXNU.efi 与 FAT32 payload-ramdisk.fat32.img（如已安装 mtools 会自动展开 ::/EFI）
python3 scripts/extract_esp_kit.py releases/opd2515-macos-27.3-boot.img --out esp-stage
```

若未安装 `mtools`，在 macOS 宿主机可直接挂载 `esp-stage/payload-ramdisk.fat32.img`：
```bash
hdiutil attach esp-stage/payload-ramdisk.fat32.img
```

按以下标准目录结构整理到你待写入 `p17 unixnu_esp` 的 FAT32 根目录（双槽位 `kernel-stable` 与 `kernel-next` 首次部署可放同一份已验稳内核）：

```text
/EFI/
├── BOOT/
│   └── BOOTAA64.EFI              (= releases/efi/UniXNU.efi)
└── UniXNU/
    ├── UniXNU.efi                (= releases/efi/UniXNU.efi)
    ├── unixnu.toml               (基于 releases/efi/unixnu.toml.template，填入 payload 中的 kernel_args)
    ├── Drivers/
    │   └── DarwinBoot.efi        (= releases/efi/DarwinBoot.efi)
    └── Payloads/
        ├── kernel-stable.macho   (及同名 .adt / .vroot / .trustcache / .gpuaddon)
        ├── kernel-next.macho     (及同名 .adt / .vroot / .trustcache / .gpuaddon)
        └── scratch-data.img      (18.99 MiB，PersistOverlay 必须保留)
```

---

## 四、第 3 步：创建 `p17 unixnu_esp`（`0700` FAT32）并写入双内核

1. 在原厂 Android（Root）下用 `sgdisk` 确认 `p16 unixnu` 末尾至少有 `> 2.0 GiB` 未使用保护余量，无损收缩 `p16` 末尾 `512 MiB`（`131,072` 个 4096 B 扇区），并在紧随其后的空间新建 `p17`：
   - 分区名：`unixnu_esp`
   - 类型代码：**`0700`（Microsoft Basic Data，严禁 `EF00`！）**
   - 执行 `sgdisk --verify /dev/block/sda` 确认输出 `No problems found`。
2. 格式化 `/dev/block/sda17` 为 **4096 B 扇区 FAT32**（`mkfs.fat -F 32 -S 4096 -n UNIXNU_ESP`），并将上一步整理好的 `/EFI/` 完整目录拷入（建议拷完后核对关键文件 SHA-256 一致性并 `sync`）。

---

## 五、第 4 步：零改写 `sde88`，接入 SuperFb 开机引导菜单

在原厂 Android（Root ADB）下，将 `releases/efi/UniXNU.efi` 推入 `/mnt/vendor/persist/efisp/`，并在 `BOOTENTRIES` 追加 `macOS 27.3` 启动项：

```bash
adb push releases/efi/UniXNU.efi /data/local/tmp/UniXNU.efi
adb shell su -c '
  cp /data/local/tmp/UniXNU.efi /mnt/vendor/persist/efisp/UniXNU.efi
  grep -q "macOS 27.3:UniXNU.efi" /mnt/vendor/persist/efisp/BOOTENTRIES || \
    printf "\nmacOS 27.3:UniXNU.efi\n" >> /mnt/vendor/persist/efisp/BOOTENTRIES
  cat /mnt/vendor/persist/efisp/BOOTENTRIES
  sync
'
```

预期 `/mnt/vendor/persist/efisp/BOOTENTRIES` 内容类似：
```text
Normal Boot:ABL_normal.efi
%Android Tools:tools\ENTRIES
macOS 27.3:UniXNU.efi
```

---

## 六、日常脱线双系统使用方式

- **拔线冷开机切换系统**：不插 USB 线，关机状态下**按电源键开机并同时按住「音量上键」约 1 秒**，进入 SuperFb **Boot Menu**，用音量键选择 **`macOS 27.3`** 或 **`Normal Boot`（Android）** 按电源键启动（SuperFb 会自动记住上次选择作为下次直接按电源键的默认系统）。
- **macOS 原生关机 / 重启 / 一键切系统**：
  - 支持直接点左上角苹果菜单 **「重新启动…」/「关机…」**（已打通 XNU `PE_halt_restart` → PSCI `SYSTEM_RESET/SYSTEM_OFF`）；
  - 或在桌面菜单栏打开 **`OPDTouchControl.app`**，点击底部清透液态玻璃胶囊 **「重启 / 切系统」** 或 **「GBL Fastboot」**（均带二次确认弹窗）。
- **联机开发不冲突**：已内置 RAMDisk 优先补丁——连接电脑执行 `fastboot boot` 时，会自动优先启动内存镜像，不影响磁盘上的 `p17 unixnu_esp`。

---

## 七、1 分钟 100% 无损回滚方案

任何时候想彻底恢复回部署双系统之前的原厂 GPT 与引导菜单，在原厂 Android（Root ADB）下执行：

```bash
adb push backup-dualboot/sda-gpt-primary.bin /data/local/tmp/
adb push backup-dualboot/sda-gpt-backup.bin  /data/local/tmp/
adb push backup-dualboot/BOOTENTRIES.orig    /data/local/tmp/

adb shell su -c '
  dd if=/data/local/tmp/sda-gpt-primary.bin of=/dev/block/sda bs=4096 seek=0 conv=fsync
  LAST_LBA=$(($(blockdev --getsize64 /dev/block/sda) / 4096))
  dd if=/data/local/tmp/sda-gpt-backup.bin  of=/dev/block/sda bs=4096 seek=$((LAST_LBA - 5)) conv=fsync
  cp /data/local/tmp/BOOTENTRIES.orig /mnt/vendor/persist/efisp/BOOTENTRIES
  rm -f /mnt/vendor/persist/efisp/UniXNU.efi
  sync
'
adb reboot
```

全程不动 `userdata` 与 `SHNGDATA` 数据区，1 分钟原样还原！
