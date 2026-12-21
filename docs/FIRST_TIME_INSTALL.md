# 新增用户从零安装完整教程（0→1：全新 OPPO Pad Mini → 原生 macOS 27.3）

> **动手前先读清合规与分工（非常重要）**：  
> 为严格遵守开源许可证与版权合规规范，本仓库与 GitHub Releases **不分发**预编译 `boot.img` / `kernel.macho` / `.trustcache` / `Data` 种子，也不分发任何高通/OPPO 私有固件或 Apple OS 二进制。  
> 全新装机的所有核心文件均由你在 **Apple Silicon Mac** 上通过本仓库自动化脚本**本地生成并逐项校验 SHA-256**：
> - **系统根盘（`16.395 GiB SHNGROOT v2`）+ Data 种子 + 官方 `TrustCache`**：直接从 **Apple 官方 CDN**（`UniversalMac_27.3_26C5035r_Restore.ipsw`）按需拉取并校验；
> - **硬件固件（7 个文件）**：从**你自己的已 Root OPPO Pad Mini** 只读提取；
> - **内核、GPU 插件与随行套件**：从本仓库纯开源代码本地构建（或使用仓库附带的纯开源 EFI 与随行套件）。

> [!CAUTION]
> **高危预警：数据备份与存储空间划拨（512 GB / 256 GB 双容量对照）**
> - **请务必提前将平板内所有重要个人资料（照片、聊天记录、文档、应用数据等）完整备份到外部电脑或云盘！**
> - 本教程会从 Android `userdata`（`p15`）尾部划出独立空间给 macOS（`p16 unixnu`）：
>   - **12+512 GB 机型（推荐 `306 GiB` Data 种子）**：划出 **`328.00 GiB`** 给 `p16 unixnu`，Android `userdata` 从约 `457.6 GiB` 收缩至约 **`129.59 GiB`**（请确保 Android 当前已用空间 `< 80 GiB`）；
>   - **12+256 GB 机型（社区已实机验证 `HEALTHY`）**：推荐划出 **`150.00 GiB`**（配本地生成的 `128 GiB` 种子，Android 剩 `~69 GiB`）或 **`118.00 GiB`**（配本地生成的 `96 GiB` 种子，Android 剩 `~101 GiB`），请确保 Android 当前已用空间显著小于剩余配额。
> - **数据丢失风险**：① 第 1 步降级/解锁 Bootloader 与部署 GBL 会触发格式化 Data 清空本机数据；② 第 2 步在线收缩 F2FS 与改写 LUN0 GPT 分区表属于底层写盘操作，一旦过程中断电、参数填错或异常中断，均可能导致 `userdata` 无法挂载或数据彻底丢失。**未经完整备份请勿操作！**

---

## 全流程总览（0→1 只需做一次）

```text
[1] 降级至 16.0.8.310 → 部署 GBL (product=canoe) → 解锁 BL + KernelSU 永久 Root
      ↓
[2] 备份 LUN0 GPT → 无损缩小 Android userdata (p15) → 划出 p16 unixnu
      （512 GB 划 328 GiB / 256 GB 推荐划 150 或 118 GiB）
      ↓
[3] 运行 scripts/build_shngroot.py 从 Apple 官方 26C5035r IPSW 构建并校验 16.395 GiB SHNGROOT v2
      → 写入 /dev/block/by-name/unixnu 前端并回读校验
      （同时自动把解密后的 OS DMG 缓存至 .shngroot-cache/26C5035r/，供第 5 步直接复用，不重复下载！）
      ↓
[4] 运行 scripts/extract_vendor_fw.sh --for-build 从本机原厂 Android 只读提取 7 个固件
      （5 个构建期 GPU/Wi-Fi BDF + 2 个运行期视频硬解/IMU 校准）
      ↓
[5] 在 Apple Silicon Mac 上本地构建启动镜像 out/opd2515-stage6b.img
      （setup_build.sh → prepare_runtime_inputs.py 生成 Data 种子/GPU 插件/TrustCache → build_and_audit.sh）
      ↓
[6] 只读体检 check_prereqs.sh → 进 GBL Fastboot 执行【仅此一次】 boot_macos.sh --init-data
      初始化持久化 SHNGDATA APFS Data 卷并首次进入原生 macOS 27.3 桌面
      ↓
[7] 拷贝运行期固件与开源随行套件（OPDTouchControl / OPDCamera / OPDUnlock / opd-colorspace）
      → 继续按 docs/DUALBOOT_GUIDE.md 部署脱离电脑线双系统（此后可用平板本机双槽 OTA 升级！）
```

---

## 机型、固件与宿主机硬要求

| 项目 | 要求 |
|---|---|
| **机型** | **OPPO Pad Mini（`OPD2515` / `OP6548L1`，骁龙 8 Gen 5 `SM8845P`）**，仅限已实机验证机型 |
| **存储规格** | **12+512 GB**（推荐 `306 GiB` Data 种子，`p16 = 328 GiB`）与 **12+256 GB**（社区已实机验证 `HEALTHY`，推荐 `128 GiB` 种子 + `p16 = 150 GiB` 或 `96 GiB` 种子 + `p16 = 118 GiB`）均原生支持；`8+256 GB` 属实验性支持，详见文末 **[附录](#附录256-gb-存储与-8-gb-运存配置说明)** |
| **参考基线固件** | `OPD2515_16.0.8.310(CN01)`（项目实机基准版本；注：官方 ColorOS 助手在线降级通道受 OPPO 服务端策略影响可能已收紧或关闭，现状排查与完整降级/解锁/GBL/Root 教程见 **[docs/UNLOCK_AND_ROOT_GUIDE.md](UNLOCK_AND_ROOT_GUIDE.md)**）；另建议保持在 `_a` 槽位以与蓝牙固件分区 `bluetooth_a` 一致 |
| **宿主机环境** | - **有 Apple Silicon Mac（macOS 15+ + Xcode）**：全部 7 步可在本地一次走完（建议预留 **≥ 55 GiB** 临时空间）。<br>- **只有 Windows / Linux（没有物理 Mac）**：第 1、2、3、4、6、7 步（含直接从 Apple CDN 下载 IPSW 并本地生成 **`16.395 GiB SHNGROOT v2`**）均已支持 **Windows / Linux 原生运行**（只需 Python 3.11+ 与 `blacktop/ipsw`）；仅第 5 步生成约 **`184 MiB`** 的 `out/opd2515-stage6b.img` 需要一次性借助个人私有 GitHub Actions `macos-26` Runner（见仓库内置 [`.github/workflows/private-personal-build.yml`](../.github/workflows/private-personal-build.yml)）、按小时云 Mac 或朋友的 Mac——详见下方 **[没有物理 Mac 的 0→1 装机方案](#没有物理-mac-的-01-装机方案windows--linux-用户必读)**！装完双系统后，平板自己就是一台 ARM64e macOS 电脑，后续升级再也不需要 Mac。 |

先在 Mac 宿主机安装基础依赖并克隆仓库：

```bash
brew install python@3.12 llvm lld zstd mtools dtc cmake unifdef android-platform-tools blacktop/tap/ipsw bison glslang shaderc spirv-tools meson ninja
# 如需从零编译 NativeAdrenoMetal，另需 Rust 1.98.0 + rust-src：
# rustup toolchain install 1.98.0 --profile minimal --component rust-src
# 确保终端使用 Python >= 3.11（macOS 自带 /usr/bin/python3 为 3.9）
export PATH="/opt/homebrew/opt/python@3.12/bin:/opt/homebrew/opt/llvm/bin:$PATH"

git clone https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release.git
cd OPPO-Pad-Mini-macOS-Release
```

---

## 第 1 步：降级至 `16.0.8.310(CN01)`、部署 GBL、解锁 BL 与获取永久 Root

> **完整实机验证教程**：如果你的 OPPO Pad Mini 还在高版本 ColorOS 17（如 `17.0.1.201` / `17.0.0.104`）且未解锁 BL、未 Root，请先查阅现状说明并按手册完成：  
> **[docs/UNLOCK_AND_ROOT_GUIDE.md · 降级至 16.0.8.310 → GBL 部署 → 解锁 BL → KernelSU 3.3.0 LKM 永久 Root](UNLOCK_AND_ROOT_GUIDE.md)**

进入第 2 步前，必须同时通过以下 3 项验收：
1. `adb shell getprop ro.product.model` 含 `OPD2515`；
2. `adb shell getprop ro.boot.flash.locked` 返回 `0` 且 `adb shell su -c id` 返回 `uid=0(root)`；
3. 关机后按住「音量上键（Vol+）」+「电源键」→ 看到 **`Entering Boot Menu`** 立即松手等 3 秒 → 选 **`Enter Fastboot`** 按电源键 → 显示 **`FASTBOOT MODE`**，电脑端确认：
   ```bash
   fastboot devices
   fastboot getvar product    # 必须返回 canoe！（严禁使用原厂 Android ABL Fastboot）
   ```
验证通过后正常重启回原厂 Android，继续第 2 步。

---

## 第 2 步：备份 GPT、无损缩小 `userdata` 并划出 `p16 unixnu`

> [!WARNING]
> **高危改盘步骤**：请先核对本机真实容量 `adb shell df -h /data` 与 `adb shell su -c "blockdev --getsize64 /dev/block/sda /dev/block/by-name/userdata"`，确保电量 `>= 50%`、数据线稳固、个人资料已备份！

**512 GB 与 12+256 GB 推荐分区方案对照**（均已为后续脱线双系统预留 `512 MiB` `p17 unixnu_esp` 余量）：

| 机型规格 | 本地生成 Data 种子 (`--gib`) | `p15 userdata`（Android 剩余） | **`p16 unixnu`（macOS 分区）** | `unixnu` 严格下限 |
|---|---:|---:|---:|---:|
| **12+512 GB（推荐）** | `306 GiB` | `~129.59 GiB` | **`328.00 GiB`** | `327.01 GiB` |
| **12+256 GB · macOS 优先（推荐）** | `128 GiB` | `~69 GiB` | **`150.00 GiB`** | `149.004 GiB` |
| **12+256 GB · 均衡双系统** | `96 GiB` | `~101 GiB` | **`118.00 GiB`** | `117.003 GiB` |
| **12+256 GB · 轻量尝鲜** | `64 GiB` | `~133 GiB` | **`86.00 GiB`** | `85.002 GiB` |

> 512 GB 实机参考 LBA（4096 B 扇区）：`p15 userdata` `4,379,372 .. 38,350,591`（`129.59 GiB`）、`p16 unixnu` `38,350,592 .. 124,333,823`（`328.00 GiB`）。256 GB 机型请以本机 `sgdisk` / `gpt.py` 读出的实际末 LBA 为准，按 `1 MiB` 对齐。

### 2.1 强制全量备份原始 GPT（原厂 Android Root ADB 下执行）

```bash
mkdir -p backup-gpt-orig
adb shell su -c '
  dd if=/dev/block/sda of=/data/local/tmp/sda-gpt-primary.orig bs=4096 count=6
  LAST_LBA=$(($(blockdev --getsize64 /dev/block/sda) / 4096))
  dd if=/dev/block/sda of=/data/local/tmp/sda-gpt-backup.orig bs=4096 skip=$((LAST_LBA - 5)) count=5
  blockdev --getsize64 /dev/block/sda
  blockdev --getsize64 /dev/block/by-name/userdata
'
adb pull /data/local/tmp/sda-gpt-primary.orig backup-gpt-orig/
adb pull /data/local/tmp/sda-gpt-backup.orig  backup-gpt-orig/
shasum -a 256 backup-gpt-orig/* > backup-gpt-orig/SHA256SUMS.txt
```

### 2.2 缩小 `userdata` 并创建 `p16 unixnu`（原厂 Root Android 直接提交，无需 TWRP）

> [!IMPORTANT]
> **OPD2515 无 TWRP 说明**：OPD2515 目前无适配 TWRP，因此上游 [UniXNU `scripts/dual_sys/`](https://github.com/UniXNU/UniXNU/tree/main/scripts/dual_sys) 中的 `partition.py` 与 `twrp.sh`（强校验 `ro.twrp.version`、`sys.boot_completed != 1` 与 `umount /data`）**无法直接运行**。  
> OPD2515 实际全程在**已 Root 的原厂 Android（ColorOS 16，`adb shell su`）**下完成：
> 1. 宿主机调用上游 `gpt.py` 离线计算新分区边界并生成 `gpt-primary.after` / `gpt-backup.after`（保持 MBR、`p1..p14` 及 `p15` 原起始 LBA、Type GUID `A03A`、Unique GUID 与属性逐字节不变）；
> 2. 在原厂 Android Root 下对已挂载的 `/data` 在线运行 `f2fs-shrink shrink`，将 F2FS 内存上限与双份 superblock 锁定在新的 `p15` 边界内；
> 3. 直接在原厂 Android Root 下按「先写备份 GPT 并回读 `cmp` → 再写主 GPT 并回读 `cmp` → 立即重启」提交到 `/dev/block/sda`（主/备 GPT 位于全部分区之外，**切勿**强行 `umount /data` 或执行 `partprobe` / `blockdev --rereadpt`）。  
> 全新空机同样推荐此流程，避免手工 `sgdisk -d 15` 重建误改 `userdata` 原 Type GUID / Unique GUID。

#### 2.2.1 宿主机离线规划并生成新 GPT（纯只读，0 写盘）

使用第 2.1 步拉取的 `backup-gpt-orig/sda-gpt-{primary,backup}.orig` 与上游 `gpt.py`（若已执行 `setup_build.sh`，位于 `work/UniXNU/scripts/dual_sys/gpt.py`；否则可单独从 UniXNU 仓库获取 `gpt.py` 与 `f2fs-shrink.c`）：

```bash
python3 - <<'PY'
import pathlib, sys

sys.path.insert(0, "work/UniXNU/scripts/dual_sys")  # 如未跑 setup_build.sh，改为本地 gpt.py 所在目录
from gpt import GPT, size_bytes

TOTAL_BYTES = 509272391680  # 替换为 2.1 输出的 blockdev --getsize64 /dev/block/sda（256 GB 机型不同！）
SIZE_GIB    = "328"         # 512 GB 用 "328"；256 GB 改为 "150"、"118" 或 "86"

sector = 4096
total_lba = TOTAL_BYTES // sector
primary = pathlib.Path("backup-gpt-orig/sda-gpt-primary.orig").read_bytes()
backup  = pathlib.Path("backup-gpt-orig/sda-gpt-backup.orig").read_bytes()

g = GPT(primary, backup, sector, total_lba)
new_p, new_b, layout = g.split(size_bytes(SIZE_GIB), userdata_index=15)

pathlib.Path("backup-gpt-orig/gpt-primary.after").write_bytes(new_p)
pathlib.Path("backup-gpt-orig/gpt-backup.after").write_bytes(new_b)

print("OLD_BYTES     =", layout["old_userdata_bytes"])
print("NEW_BYTES     =", layout["new_userdata_bytes"])
print("LIMIT_BLOCKS  =", layout["new_userdata_bytes"] // 4096)
print("UNIXNU_BYTES  =", layout["unixnu_bytes"])
print("UNIXNU_LBA    =", layout["unixnu_start"], "..", layout["unixnu_end"])
print("BACKUP_LBA    =", g.total - 1 - g.h["blocks"])
print("PRIMARY_BLKS  =", 2 + g.h["blocks"], "BACKUP_BLKS =", 1 + g.h["blocks"])
PY
```

记下终端输出的 **`OLD_BYTES`**、**`LIMIT_BLOCKS`** 与 **`BACKUP_LBA`**。

#### 2.2.2 在原厂 Android（Root）下在线收缩 F2FS 并复核边界

1. 静态编译 ARM64 Linux 版 `f2fs-shrink`（Android NDK 示例：`aarch64-linux-android34-clang -O2 -static -o f2fs-shrink f2fs-shrink.c`，或 Linux 下 `aarch64-linux-musl-gcc -O2 -static`），推入平板并探测当前状态：
   ```bash
   adb push f2fs-shrink /data/local/tmp/f2fs-shrink
   adb shell su -c 'chmod 700 /data/local/tmp/f2fs-shrink && /data/local/tmp/f2fs-shrink probe /dev/block/by-name/userdata'
   ```
   确认返回的 `partition_bytes` 与上一步 `OLD_BYTES` 完全一致，并记下 `blocks`（即 `OLD_BLOCKS`）。
2. 执行在线缩容（过程可能耗时数分钟，期间保持亮屏供电、勿操作其他大读写应用）：
   ```bash
   # 将 OLD_BYTES / OLD_BLOCKS / LIMIT_BLOCKS 替换为实际数值
   adb shell su -c '/data/local/tmp/f2fs-shrink shrink /dev/block/by-name/userdata <OLD_BYTES> <OLD_BLOCKS> <LIMIT_BLOCKS>'
   ```
3. **写 GPT 前强制边界门禁**（哪怕是之前已单独完成 F2FS 缩容的用户，也必须执行本核验）：
   ```bash
   adb shell su -c '/data/local/tmp/f2fs-shrink probe /dev/block/by-name/userdata'
   ```
   **必须严格满足：`probe` 输出的新 `blocks <= LIMIT_BLOCKS`（即 `blocks * 4096 <= NEW_BYTES`）！** 若大于 `LIMIT_BLOCKS`，严禁继续写 GPT，请以正确的 `LIMIT_BLOCKS` 重新执行缩容。

#### 2.2.3 在原厂 Android（Root）下按「先备后主 + 逐字节回读」提交 GPT 并立即重启

```bash
# 1. 推入新 GPT 并双端核对 SHA-256
adb push backup-gpt-orig/gpt-primary.after /data/local/tmp/
adb push backup-gpt-orig/gpt-backup.after  /data/local/tmp/
shasum -a 256 backup-gpt-orig/gpt-primary.after backup-gpt-orig/gpt-backup.after
adb shell su -c 'sha256sum /data/local/tmp/gpt-primary.after /data/local/tmp/gpt-backup.after'
```

确认宿主机与平板 SHA-256 逐字一致后，提交主/备 GPT（将 `BACKUP_LBA` 替换为 2.2.1 输出的实际值；512 GB 通常为 `124334075`，256 GB 不同，**切勿照抄**）：

```bash
adb shell su -c '
set -eu
BACKUP_LBA=124334075   # 替换为 2.2.1 打印的 BACKUP_LBA

# 1. 再次确认当前磁盘 GPT 与 2.1 原始备份逐字节一致
dd if=/dev/block/sda of=/data/local/tmp/p.cur bs=4096 count=6 2>/dev/null
dd if=/dev/block/sda of=/data/local/tmp/b.cur bs=4096 skip=$BACKUP_LBA count=5 2>/dev/null
cmp /data/local/tmp/p.cur /data/local/tmp/sda-gpt-primary.orig
cmp /data/local/tmp/b.cur /data/local/tmp/sda-gpt-backup.orig

sync

# 2. 先写备份 GPT 并回读逐字节比对
dd if=/data/local/tmp/gpt-backup.after of=/dev/block/sda bs=4096 seek=$BACKUP_LBA conv=notrunc
sync
dd if=/dev/block/sda of=/data/local/tmp/b.chk bs=4096 skip=$BACKUP_LBA count=5 2>/dev/null
cmp /data/local/tmp/b.chk /data/local/tmp/gpt-backup.after

# 3. 再写主 GPT 并回读逐字节比对
dd if=/data/local/tmp/gpt-primary.after of=/dev/block/sda bs=4096 seek=0 conv=notrunc
sync
dd if=/dev/block/sda of=/data/local/tmp/p.chk bs=4096 count=6 2>/dev/null
cmp /data/local/tmp/p.chk /data/local/tmp/gpt-primary.after

echo "GPT_COMMIT_AND_READBACK_OK"
'

# 看到 GPT_COMMIT_AND_READBACK_OK 后立刻重启生效（切勿执行 umount /data 或 partprobe）
adb reboot
```

> 若任一 `cmp` 报错，**不要重启**，可用 `backup-gpt-orig/sda-gpt-{backup,primary}.orig` 按同样偏移 `dd` 还原后再排查原因。

#### 2.2.4 重启回 ColorOS 后验收

平板正常进入原厂 Android 桌面后执行只读核验：

```bash
adb shell su -c '
  ls -l /dev/block/by-name/unixnu
  blockdev --getsize64 /dev/block/by-name/userdata /dev/block/by-name/unixnu
  sgdisk --verify /dev/block/sda
  /data/local/tmp/f2fs-shrink probe /dev/block/by-name/userdata
'
```

预期：`sgdisk --verify` 返回 `No problems found`，`/dev/block/by-name/unixnu` 指向 `/dev/block/sda16` 且容量等于 `UNIXNU_BYTES`，`f2fs-shrink probe` 的 `partition_bytes` 等于 `NEW_BYTES` 且 `blocks * 4096 <= partition_bytes`。

---

## 第 3 步：从 Apple 官方 IPSW 构建并写入 `16.395 GiB` `SHNGROOT v2` 根镜像

> **Apple 官方 IPSW 确切版本与直链（Windows / Linux / macOS 通用，下载无需 Mac！）**：
> - **文件名**：`UniversalMac_27.3_26C5035r_Restore.ipsw`
> - **Apple 官方 CDN 直链**：`https://updates.cdn-apple.com/2026FallSeed/53df7654-4865-4259-8dae-30177b76f104/UniversalMac_27.3_26C5035r_Restore.ipsw`
> - **提示**：本脚本默认通过 HTTP Range **按需拉取**所需成员，无需手动提前下载整包；若网络环境适合用下载器（IDM/`aria2c`）提前下载整包到本地，也可以用 `--ipsw /path/to/UniversalMac_27.3_26C5035r_Restore.ipsw` 直接离线构建。

本仓库内置零第三方 Python 依赖、**支持 macOS / Linux / Windows 跨平台**的确定性构建校验脚本 `scripts/build_shngroot.py`：
- 直接通过 HTTP Range 从 Apple 官方 CDN 拉取 `UniversalMac_27.3_26C5035r_Restore.ipsw` 的 3 个核心镜像（`OS` `13.50 GiB`、`Cryptex1,SystemOS` `2.72 GiB`、`Cryptex1,AppOS` `52 MiB`），在 macOS 上优先调用 `/usr/bin/aea`、在 **Windows / Linux 上自动调用跨平台 `blacktop/ipsw`（`ipsw fw aea`）** 解密，同时生成 4 KiB 块 SHA-256 校验表；
- **逐项强制比对 6 项 SHA-256**，与 OPD2515 内核 `kernel.macho.vroot` 策略 100% 匹配才落盘；
- 同时会自动把解密后的 `OS` DMG 保存在 `.shngroot-cache/26C5035r/`，第 5 步在 Mac 本地生成 Data 种子时直接复用，**无需重复下载**！（磁盘紧张时可加 `--delete-aea` 在解密后自动删除 `.aea` 压缩包。）

### 3.1 构建并校验 `shngroot-opd2515-26C5035r.img`

```bash
# 安装 ipsw（仅需安装一次）：
# - macOS  : brew install blacktop/tap/ipsw
# - Windows: scoop install ipsw  （或从 https://github.com/blacktop/ipsw/releases 下载 Windows zip 放入 PATH）
# - Linux  : 从 https://github.com/blacktop/ipsw/releases 下载 Linux tar.gz 放入 PATH

# （可选）先 5 秒快速检查宿主机工具与 Apple 官方 IPSW 清单
python3 scripts/build_shngroot.py --check-only

# 构建 16.395 GiB SHNGROOT v2 镜像（如已有本地 IPSW 可加 --ipsw /path/to/file.ipsw）
python3 scripts/build_shngroot.py --out ./shngroot-opd2515-26C5035r.img --delete-aea
```

看到 `ALL 6 ENTRIES MATCH OPD2515 kernel.macho.vroot PINS 100%!` 即构建成功。

### 3.2 流式写入 `/dev/block/by-name/unixnu` 并回读校验

> 仅写入新建的 `unixnu` 分区前端 `16.4 GiB`，严禁触碰 `boot_a` / `userdata` / `efisp`！

```bash
# 1. 再次核对目标分区确实是 unixnu 且容量达标
adb shell su -c 'ls -l /dev/block/by-name/unixnu && blockdev --getsize64 /dev/block/by-name/unixnu'

# 2. 流式写入 unixnu 分区（offset 0，USB 3.x 约 1–3 分钟，不占 Android 空间）
adb exec-in "su -c 'dd of=/dev/block/by-name/unixnu bs=4194304 conv=fsync'" < ./shngroot-opd2515-26C5035r.img

# 3. 回读前 4096 字节 manifest，核对与 shngroot-opd2515-26C5035r.json 中 manifest_sha256 完全一致
adb exec-out "su -c 'dd if=/dev/block/by-name/unixnu bs=4096 count=1 2>/dev/null'" | shasum -a 256
```

（若旧版 `adb` 不支持 `exec-in`，可先 `adb push` 到 `/data/local/tmp/` 再 `dd` 写入并删除临时文件。）

---

## 第 4 步：从本机原厂 Android 只读提取 7 个专有固件

在原厂 Android（Root ADB）下执行一条只读命令：

```bash
bash scripts/extract_vendor_fw.sh --for-build
```

输出位置（均已 `.gitignore`，绝不上传 Git）：
- `inputs/gpu-firmware/{gen80900_gmu.bin,gen80900_sqe.fw,gen80900_zap.mbn}`（构建期）
- `inputs/wifi-bdf/{bdwlan.elf,regdb.bin}`（构建期）
- `vendor-fw-out/{vpu40_1v.mbn,sensors_registry.bin}`（运行期：Iris 4 视频硬解 + ADSP 本机 IMU 自动旋屏）

---

## 第 5 步：在 Mac 上本地构建启动镜像 `out/opd2515-stage6b.img`

完整详细排错说明见 **[docs/BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md)**，全新用户按以下 5 条命令顺序执行即可：

```bash
# 1. 拉取 OPD2515 UniXNU Fork (ec9c337) 并初始化子模块与 unixnu.local.toml
bash scripts/setup_build.sh

# 2. 生成内核配置并拉取锁定上游源码（确保 python3 >= 3.11）
(cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig && ./unixnu fetch)

# 3. 基于第 3 步已缓存的 OS DMG 生成持久化 Data 种子（512 GB 用 306；256 GB 改为 128 或 96）
python3 scripts/prepare_runtime_inputs.py build-data-seed --gib 306

# 4. 构建 NativeAdrenoMetal + BlueTool + AutoLogin 并从 Apple CDN 拉取官方 TrustCache
#    （需已安装 Rust nightly + rust-src；会自动把 OPDCamera 信任签名一并编入）
python3 scripts/prepare_runtime_inputs.py build-gpu-and-trust --build-plugin

# 5. 自检就绪度并一键编译、打包、四重门禁审计 -> 生成 out/opd2515-stage6b.img
python3 scripts/prepare_runtime_inputs.py check
bash scripts/build_and_audit.sh
```

> **256 GB 机型小贴士**：当你上面第 3 条传入 `--gib 128`（或 `96`）时，`prepare_runtime_inputs.py` 已自动把 `work/UniXNU/unixnu.local.toml` 的 `data_ramdisk` 指向 `data-128g.dbr`（或 `data-96g.dbr`），因此编译出来的 `out/opd2515-stage6b.img` **原生内置的就是你选定的容量种子**，后续启动无需再额外传 `--seed`！

---

## 第 6 步：只读体检并执行「首次初始化引导」（`--init-data`）

### 6.1 在原厂 Android（Root ADB）下运行只读体检

```bash
# 512 GB 机型（306 GiB Data 卷）
bash scripts/check_prereqs.sh

# 12+256 GB 机型（将 128 替换为你第 5 步选用的 GiB 数）
bash scripts/check_prereqs.sh --data-gib 128
```

预期看到：
- `[PASS]` 机型 `OPD2515`、Bootloader 已解锁、GBL `BOOTENTRIES` 就绪；
- `[PASS]` `unixnu` 容量达标、前端 `SHNGROOT` 魔数命中；
- `[WARN]` `unixnu` 中段 `SHNGDATA` 尚未初始化（全新机器的正常提示）。

### 6.2 首次进入 GBL Fastboot 并初始化持久化 `SHNGDATA`（仅需执行一次！）

> **非常关键**：日常启动默认不带 `data-reset=1` 以防误清数据；**全新机器第一次启动必须加 `--init-data` 引导一次**，将 Data 种子写入 `p16 unixnu` 中段持久化存储。

1. 进入 **GBL Fastboot**（`fastboot getvar product` 返回 `canoe`）。
2. 执行首次初始化启动命令：
   ```bash
   bash scripts/boot_macos.sh --init-data
   ```
   按提示输入 `INIT-DATA` 确认。脚本会基于本地构建的 `out/opd2515-stage6b.img` 在临时目录生成带 `data-reset=1` 的一次性镜像并执行 `fastboot boot`（绝不修改原镜像）。
3. 约 20–30 秒后，平板自动亮屏进入 **原生 macOS 27.3 桌面**（初始账户与密码均为 **`macos`**），同时 `p16 unixnu` 中段持久化 `SHNGDATA` APFS Data 卷已建盘落盘！

> **从第二次启动开始，绝对不要再加 `--init-data`！** 以后每次联机启动只需执行普通的 `bash scripts/boot_macos.sh`，你的所有 macOS 文件、App 和设置都会跨重启永久保留。

---

## 第 7 步：部署外置固件与开源随行交互套件

进入 macOS 27.3 桌面后，通过 USB-C 单线复合网卡 `en1`（IPv6 Link-Local）或连上 Wi-Fi 后的 SSH 登录平板（用户名 `macos`，密码 `macos`）：

### 7.1 拷贝第 4 步提取的运行期固件（开启视频硬解 + 自动旋屏 + 供未来平板本机 OTA 使用）

```bash
TABLET="macos@<TABLET_IP>"   # 或 USB-C en1 IPv6 地址（加 -6）

# 1. 拷贝运行期固件（Iris 4 硬解 + ADSP 自动旋屏）
ssh "$TABLET" "mkdir -p /Users/macos/Library/Firmware"
scp vendor-fw-out/vpu40_1v.mbn vendor-fw-out/sensors_registry.bin \
    "$TABLET:/Users/macos/Library/Firmware/"

# （可选，推荐）把构建期 5 个固件也顺手存到平板，后续启用免电脑双槽 OTA 时直接就绪
scp inputs/gpu-firmware/gen80900_* inputs/wifi-bdf/bdwlan.elf inputs/wifi-bdf/regdb.bin \
    "$TABLET:/Users/macos/Library/Firmware/"
```

### 7.2 安装开源随行套件（`OPDTouchControl` + `OPDCamera` + `OPDUnlock` + `opd-colorspace`）

```bash
# 1. OPDTouchControl.app（液态玻璃控制中心 + 虚拟键盘 + 硬件监控 + 合规双槽 OTA 系统更新）
rm -rf /tmp/opd-companion && mkdir -p /tmp/opd-companion
zstd -dc releases/companion/OPDTouchControl.app.tar.zst | tar -xf - -C /tmp/opd-companion
zstd -dc releases/companion/opd-hw-check.tar.zst | tar -xf - -C /tmp/opd-companion
scp -r /tmp/opd-companion/OPDTouchControl.app "$TABLET:/Applications/"
ssh "$TABLET" 'mkdir -p "$HOME/bin"'
scp /tmp/opd-companion/opd-hw-check "$TABLET:/Users/macos/bin/opd-hw-check"
ssh "$TABLET" 'chmod +x "$HOME/bin/opd-hw-check" && open -a /Applications/OPDTouchControl.app'

# 2. OPDCamera（原生前后双摄 CMIOExtension，免 sudo）
rm -rf /tmp/opd-cam && mkdir -p /tmp/opd-cam
zstd -dc releases/companion/OPDCamera-kit.tar.zst | tar -xf - -C /tmp/opd-cam
scp -r /tmp/opd-cam "$TABLET:/tmp/opd-cam"
ssh "$TABLET" 'bash /tmp/opd-cam/install.sh && rm -rf /tmp/opd-cam'

# 3. Display P3 持久化守护进程（大幅降低 120 Hz WindowServer 发热）
bash tools/tablet/install-opd-colorspace.sh --deploy --host "$TABLET"

# 4. （可选）OPDUnlock（大按钮 PIN & 3×3 九宫格手势锁屏）
rm -rf /tmp/opd-unlock && mkdir -p /tmp/opd-unlock
zstd -dc releases/companion/OPDUnlock-kit.tar.zst | tar -xf - -C /tmp/opd-unlock
scp -r /tmp/opd-unlock "$TABLET:/tmp/opd-unlock"
# 按 /tmp/opd-unlock 内说明安装（支持 1 秒回滚脚本 restore_authdb.sh）
```

> 可选套件：OPPO Pencil 3 用户可安装 `releases/companion/OPDPenBridge-kit.tar.zst`；需要 Rime 雾凇拼音输入法可在本地运行 `bash tools/tablet/OPDInputMethod/build_and_install.sh`。

重启一次（使用普通 `bash scripts/boot_macos.sh`，**不带 `--init-data`**）后，在平板终端运行 `~/bin/opd-hw-check --doctor`，预期返回 `Result: HEALTHY`！

---

## 下一步：拔掉电脑线，升级为脱线无损双系统 + 平板本机 OTA

确认上述全部功能运行稳定后：
1. 按 **[docs/DUALBOOT_GUIDE.md](DUALBOOT_GUIDE.md)**（约 5 分钟）从 `p16` 尾部收缩 `512 MiB` 建 `p17 unixnu_esp`，实现拔掉电脑线随时切换 Android ↔ macOS；
2. 脱线双系统就绪后，可在平板终端执行一次 `sudo opd-updater init-builder --fw-dir /Users/macos/Library/Firmware`，未来版本更新即可直接在平板 **「OPPO Pad 控制中心 → 系统更新」** 中完成**免电脑本机增量编译双槽 OTA**！

---

## 没有物理 Mac 的 0→1 装机方案（Windows / Linux 用户必读）

如果你手头只有 **Windows 或 Linux 电脑**，同样可以 100% 合规完成 0→1 装机——核心思路是**「16.4 GiB 根盘在自己本地完成 + 只在云端 macOS 一次性编译 ~184 MiB 的 `out/opd2515-stage6b.img`」**，全程只需借用一次云端 macOS，装完双系统后平板本身就是 ARM64e macOS 电脑，之后再也不需要 Mac！

### 步骤总览（Windows / Linux 宿主机）

1. **在自己本地 Windows / Linux 完成第 1、2、3、4 步**：
   - 第 1、2 步：降级解锁 Root、部署 GBL、分出 `p16 unixnu`。
   - 第 3 步：安装跨平台 `blacktop/ipsw` 与 Python 3.11+，直接运行：
     ```bash
     python3 scripts/build_shngroot.py --out ./shngroot-opd2515-26C5035r.img --delete-aea
     ```
     校验通过后直接用 `adb` 写入平板 `/dev/block/by-name/unixnu`（**16.4 GiB 大文件全程不走云端！**）。
   - 第 4 步：执行 `bash scripts/extract_vendor_fw.sh --for-build`（Windows 可用 Git Bash / WSL），把本机提取的 5 个构建期固件打包（仅 ~150 KiB）：
     ```bash
     tar -czf opd2515-my-fw.tar.gz inputs/gpu-firmware inputs/wifi-bdf
     ```
2. **一次性获取属于自己的 `out/opd2515-stage6b.img`（二选一）**：
   - **方式 A（推荐）：在自己的 GitHub 私有仓库跑内置 `macos-26` Actions Workflow**
     1. 打开 [github.com/new/import](https://github.com/new/import)，填入 `https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release.git`，**可见性务必选择 `Private`（私有）**（注意：GitHub 不允许把公开仓直接 Fork 为私有仓，必须用 Import 或裸克隆推送到新建的 Private 仓库）。
     2. 进入你的**私有仓库** → **Releases → Draft a new release** → Tag 填 `my-device-fw` → 上传刚才打包的 `opd2515-my-fw.tar.gz`（~150 KiB）→ 点击 **Publish release**（私有仓库内仅你自己可见；也可以改用仓库 Secret `OPD2515_FIRMWARE_URL` 提供私有下载链接）。
     3. 打开 **Actions → `Private Personal Build (macOS Boot Image)` → Run workflow**：
        - `data_gib`：512 GB 选 `306`，256 GB 选 `128` 或 `96`；
        - `firmware_release_tag`：填 `my-device-fw`；
        - `user_account`：默认 `macos:macos`（可自定义）。
     4. 等待约 25–40 分钟编译完成（工作流会自动只拉 OS DMG 建 Data 种子并立刻释放 13.5 GiB 空间，绝不构建 16.4 GiB `SHNGROOT`），在运行结果页下载私有 Artifact **`opd2515-personal-boot-img-<N>g`**（仅 ~90–110 MiB，保留 3 天；**仅供个人自有设备使用，严禁公开分发**）。
     5. 解压并核对校验和后放回本地 `out/`：
        ```bash
        zstd -d opd2515-stage6b.img.zst -o out/opd2515-stage6b.img
        sha256sum -c SHA256SUMS.txt
        ```
   - **方式 B：按小时租用云端 Apple Silicon Mac（或借朋友的 Mac 一次性构建）**
     - 将 `opd2515-my-fw.tar.gz` 传到云 Mac 解压回 `inputs/`，执行：
       ```bash
       bash scripts/setup_build.sh
       (cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig && ./unixnu fetch)
       python3 scripts/build_shngroot.py --extract-os-dmg-only --delete-aea
       python3 scripts/prepare_runtime_inputs.py build-data-seed --gib 306
       rm -rf .shngroot-cache/26C5035r/*.dmg*
       python3 scripts/prepare_runtime_inputs.py build-gpu-and-trust --build-plugin
       bash scripts/build_and_audit.sh
       ```
     - 只把生成的 `out/opd2515-stage6b.img`（压缩后 ~100 MiB）传回本地 Windows/Linux 即可。
3. **回到本地 Windows / Linux 完成第 6、7 步**：
   - 进 GBL Fastboot 执行首次 `bash scripts/boot_macos.sh --init-data`（Windows 可直接执行 `fastboot boot` 配合 `scripts/patch_bootimg_args.py` 生成的临时初始化镜像），进入 macOS 27.3 桌面。
   - 按 **[docs/DUALBOOT_GUIDE.md](DUALBOOT_GUIDE.md)** 部署脱线双系统，并在平板终端运行一次 `sudo opd-updater init-builder --fw-dir /Users/macos/Library/Firmware`——**此后所有升级都在平板本机完成，彻底无需 Mac！**

---

## 附录：256 GB 存储与 8 GB 运存配置说明

> [!NOTE]
> **实机验证状态**：`12 GB + 512 GB`（`OPD2515`）由作者全量实机签收；**`12 GB + 256 GB`（`OPD2515`）已由社区实机验证通过**（GitHub Issue #5，`opd-hw-check --doctor` 全绿 `HEALTHY`、无损双系统与升级全部正常）；`8 GB + 256 GB` 属社区实验性支持，欢迎反馈实机日志。

### A.1 256 GB 机型容量公式与档位

内核不硬编码 `306 GiB`，而是按 `p16 unixnu` 实际大小动态计算 Data 窗口；唯一硬性约束是：

```text
unixnu_min = 20 GiB (前部 SHNGROOT 护栏)
           + (1 + ceil(pages / 32768) + pages) × 4096 B   (SHNGDATA 头 + 位图 + 数据页)
           + 1 GiB  (尾部护栏)
```

256 GB OPD2515 的 LUN0（`/dev/block/sda`）约 `~235.9 GiB`，扣除原厂 `p1..p14`（约 `16.71 GiB`）后 `userdata` 约 **`~219 GiB`**（实际请以 `blockdev --getsize64 /dev/block/by-name/userdata` 为准）：

| 档位 | `build-data-seed --gib` | `unixnu` 严格下限 | 推荐 `p16 unixnu`（含 `512 MiB` ESP 余量） | 预计 Android 剩余 |
| :--- | :---: | :---: | :---: | :---: |
| 轻量尝鲜 | `64` | `85.002 GiB` | **`86 GiB`** | `~133 GiB` |
| 均衡双系统 | `96` | `117.003 GiB` | **`118 GiB`** | `~101 GiB` |
| **macOS 优先（推荐）** | **`128`** | **`149.004 GiB`** | **`150 GiB`** | **`~69 GiB`** |
| 重度 macOS | `150` | `171.005 GiB` | **`172 GiB`** | `~47 GiB` |

> [!IMPORTANT]
> `SHNGDATA` 头绑定了种子的**逻辑大小与 SHA-256**。选定档位并首次 `--init-data` 后，**无法直接无损扩容或更换其他大小的种子**（更换会被视为新盘，需先备份数据再重新 `--init-data`），因此请在分区前一次性选好容量。

### A.2 8 GB 运存（`8 GB + 256 GB`）说明

- `DarwinBoot` 默认启用 `DarwinDynamicHighWindowSize`，会按 UEFI Memory Map 动态适配 `4 GiB` 以上高位 DDR，与 12 GB 版本共用同一份内核。
- 8 GB 机型扣除固件与低位保留区后，XNU 实际可用内存预计约 `~6.2–6.5 GiB`（对比 12 GB 约 `10.31 GiB`）。
- 可选省内存参数：内核默认将全量 `.vroot` 哈希表常驻内存（约 `136 MiB`），8 GB 机型可通过 `python3 scripts/patch_bootimg_args.py out/opd2515-stage6b.img out/opd2515-8g.img --add-arg vroot-cache-mb=16`（或 `32`）立省约 `104–120 MiB` 常驻内存。
