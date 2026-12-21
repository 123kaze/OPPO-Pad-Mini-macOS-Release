# 从零安装与 100% 可复现前置教程（全新 OPD2515 -> 原生 macOS 27.3）

> **先读清最重要的一点**：为遵守开源许可证与版权合规要求，本仓库**不分发**预编译 `boot.img` / `kernel.macho` / `trustcache` / `Data` 种子，也**不分发**任何高通/OPPO 私有固件或 Apple 系统二进制。  
> 请先按 **[docs/BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md)** 在 Apple Silicon Mac 上结合本机提取的固件（`scripts/extract_vendor_fw.sh --for-build`）与 Apple 官方 `26C5035r` IPSW 本地构建 `out/opd2515-stage6b.img`，再按本文流程完成 0→1 装机。

> [!CAUTION]
> **动手前必读：重要数据备份与存储空间划拨预警（512 GB / 256 GB 双容量对照）**
> - **请务必提前将平板内所有重要个人资料（照片、聊天记录、文档、应用数据等）完整备份到外部电脑或云盘！**
> - 本教程会从 Android `userdata`（`p15`）尾部划出独立空间给 macOS（`p16 unixnu`）：
>   - **12+512 GB 机型（默认 `306 GiB` 种子）**：划出 **`328.00 GiB`** 给 `p16 unixnu`，Android `userdata` 从约 `457.6 GiB` 收缩至约 **`129.59 GiB`**（请确保 Android 当前已用空间 `< 80 GiB`）；
>   - **12+256 GB 机型（社区已实机验证 `HEALTHY`，配合 `--seed`）**：推荐划出 **`150.00 GiB`**（配 `data-128g.dbr.zst`，Android 剩 `~69 GiB`）或 **`118.00 GiB`**（配 `data-96g.dbr.zst`，Android 剩 `~101 GiB`），请确保 Android 当前已用空间显著小于剩余配额。
> - **数据丢失风险**：① 第 1 步解锁 Bootloader 与第 2 步首次部署 GBL 会触发格式化 Data 清空本机数据；② 第 3 步在线收缩 F2FS 与改写 LUN0 GPT 分区表属于底层写盘操作，一旦过程中断电、参数填错或异常中断，均可能导致 `userdata` 无法挂载或数据彻底丢失。**未经完整备份请勿操作！**

---

## 全流程总览（只需做一次）

```text
[1] 解锁 Bootloader + 获取 Root (KernelSU)
      ↓
[2] 部署 GBL / SuperFb (gbl_root_canoe) -> 确认 fastboot getvar product == canoe
      ↓
[3] 备份 LUN0 GPT -> 缩小 Android userdata (p15) -> 划出 p16 unixnu（512GB 划 328 GiB / 256GB 推荐 150 或 118 GiB）
      ↓
[4] 运行 scripts/build_shngroot.py 从 Apple 官方 26C5035r IPSW 构建并校验 16.395 GiB SHNGROOT v2
      -> 写入 /dev/block/by-name/unixnu 前端并校验回读
      ↓
[5] 运行 scripts/extract_vendor_fw.sh 从本机原厂 Android 提取 vpu40_1v.mbn + sensors_registry.bin
      ↓
[6] 进入 GBL Fastboot，首次执行一次 `boot_macos.sh --init-data`（256GB 加 `--seed ./data-128g.dbr.zst`）初始化持久化 SHNGDATA
      ↓
[7] 拷贝外置固件与 OPDTouchControl / OPDUnlock 至 macOS Data 卷 -> 日常使用 `bash scripts/boot_macos.sh`
      （或继续按 docs/DUALBOOT_GUIDE.md 部署脱离电脑线双系统）
```

---

## 机型与存储容量硬要求

| 项目 | 要求 |
|---|---|
| **机型** | **OPPO Pad Mini（`OPD2515` / `OP6548L1`，骁龙 8 Gen 5 `SM8845P`）** |
| **存储容量（重要）** | 本发布包内置的持久化 `scratch-data.img` 种子为 **`306 GiB`**，要求 `p16 unixnu` 分区容量 **`>= 327.01 GiB`**（推荐 **`328.00 GiB`**，以便后续再从尾部切 `512 MiB` 做脱线双系统 `p17 unixnu_esp`），因此直接开箱适配 **512 GB 版本**（Android `userdata` 保留 `129.59 GiB`）。<br>**256 GB 机型与自定义容量**：无需重编内核！请下载附带的 `data-128g.dbr.zst` / `data-96g.dbr.zst`（或基于 `data-ram2g.dbr.zst` 用 `scripts/grow_data_seed.py` 自行扩容），并配合 `boot_macos.sh --seed` 与 `check_prereqs.sh --seed` 完成安装，详见文末 **[附录：256 GB 存储与 8 GB 运存配置说明](#附录256-gb-存储与-8-gb-运存配置说明)**。 |
| **参考基线固件** | `OPD2515_16.0.8.310(CN01)`——**该版本是 OPPO 官方 ColorOS 助手支持直接降级回退的版本**（我们实机正是从 ColorOS 17 `17.0.1.201` 降级到此版本完成 BL 解锁、GBL 部署与永久 KernelSU Root，完整教程见 **[docs/UNLOCK_AND_ROOT_GUIDE.md](UNLOCK_AND_ROOT_GUIDE.md)**）。<br>若机器已在其他同代 ColorOS 16 小版本且 `abl` 支持 GBL (`product=canoe`) 通常也可直接兼容；仅当跨大版本 OTA 导致 GBL 失效、保留内存/SMMU 报错或固件不兼容时再对齐回 `.310` 基线；另建议保持在 `_a` 槽位以与蓝牙固件分区 `bluetooth_a` 一致。 |
| **宿主机环境** | **第 4 步构建 `SHNGROOT v2` 必须使用 macOS 宿主机（Apple Silicon 或 Intel）**——实测 Apple 官方 `26C5035r` IPSW 中的 `OS` (`141-22233-021.dmg.aea`) 与 `SystemOS` (`141-22145-021.dmg.aea`) 均为 Apple AEA 加密镜像，解密需要 macOS 原生 `/usr/bin/aea` 与 `blacktop/tap/ipsw`。日常启动（`boot_macos.sh`）支持 macOS / Linux。宿主机需预留至少 **40 GiB** 临时磁盘空间（构建并写入完成后可删除缓存）。 |

---

## 第 1 & 2 步：官方降级至 `16.0.8.310(CN01)`、部署 GBL、解锁 BL 与获取永久 Root

> **完整实机验证教程**：如果你的 OPPO Pad Mini 目前还在高版本 ColorOS 17（如 `17.0.1.201`）且未解锁 BL、未 Root，请直接按我们整理的完整实测手册操作：  
> **[docs/UNLOCK_AND_ROOT_GUIDE.md · OPPO Pad Mini 官方降级 16.0.8.310 → GBL 部署 → 解锁 BL → KernelSU 3.3.0 LKM 永久 Root 教程](UNLOCK_AND_ROOT_GUIDE.md)**

要点速览：
1. **官方降级**：`OPD2515_16.0.8.310(CN01)` 是官方 **ColorOS 助手**支持直接降级回退的版本（内核 `6.12.58-android16-6`，底层 12 项固件 ARB 全 0），降级会清空数据，请提前完整备份。
2. **部署 GBL 并真实解锁 BL**：通过临时提权（`preload_310.so`）先全量备份 12 个底层分区，再按序写入 `/mnt/vendor/persist/efisp/`（含 `310` 专用 `ABL_normal.efi`、`BOOTENTRIES`、`BLTools.efi`）、裸分区 `efisp` 前部（`BDS.efi`，带 `conv=notrunc`）与活动槽 `abl_<SLOT>`（旧签名 1 MiB ABL），随后在 GBL 的 `BL Tools → Unlock Device` 完成真实解锁（**切勿触碰 `Unlock Critical`/`Lock Device`/`ARB Tools`**）。
3. **刷入永久 KernelSU 3.3.0 LKM Root**：仅修补原厂 `init_boot_<SLOT>` 并刷入当前活动槽，重启正常进入系统后再安装同版 `KernelSU-v3.3.0.apk` 并授权 `Shell`，并立即关闭系统自动 OTA 更新。
4. **验收状态**（进入下一步前必须同时满足）：
   - `adb shell getprop ro.boot.flash.locked` 返回 `0` 且 `adb shell su -c id` 返回 `uid=0(root)`；
   - 关机后按住「音量上键（Vol+）」+「电源键」→ 看到 **`Entering Boot Menu`** 松手等 3 秒 → 选 **`Enter Fastboot`** 按电源键 → 显示 **`FASTBOOT MODE`**，电脑端执行：
     ```bash
     fastboot devices
     fastboot getvar product    # 必须返回 canoe！（不支持原厂 Android ABL Fastboot）
     ```
   验证通过后重启回原厂 Android，继续第 3 步。

---

## 第 3 步：备份 GPT、无损缩小 `userdata` 并划出 `p16 unixnu`（512 GB `328 GiB` / 256 GB 推荐 `150` 或 `118 GiB`）

> [!WARNING]
> **高危改盘步骤 — 执行前请再次确认**：
> 1. 个人重要数据已全部备份到电脑或云盘（下方 `backup-gpt-orig/` 仅备份 GPT 分区表头，**不能**恢复被覆写或损坏的文件内容）；
> 2. 请按你的机器存储容量对照下表划出 `p16 unixnu`（先运行 `adb shell df -h /data` 与 `adb shell su -c "blockdev --getsize64 /dev/block/sda /dev/block/by-name/userdata"` 核对本机真实容量），并确保平板电量 `>= 50%`、USB 连接稳固。

本步骤会在 UFS LUN0（`/dev/block/sda`，4096 B 逻辑扇区）末端划出独立的 macOS 分区 `p16 unixnu`。**512 GB** 与 **12+256 GB** 推荐布局对照如下（内含 `512 MiB` 尾部余量供后续无损切出 `p17 unixnu_esp`）：

| 机型规格 | Data 种子 | `p15 userdata`（Android 剩余） | **`p16 unixnu`（macOS 分区）** | `unixnu` 严格下限 |
|---|---:|---:|---:|---:|
| **12+512 GB（默认内置）** | `306 GiB`（内置） | `~129.59 GiB` | **`328.00 GiB`** | `327.01 GiB` |
| **12+256 GB · macOS 优先（推荐）** | `128 GiB`（`data-128g.dbr.zst`） | `~69 GiB` | **`150.00 GiB`** | `149.004 GiB` |
| **12+256 GB · 均衡双系统** | `96 GiB`（`data-96g.dbr.zst`） | `~101 GiB` | **`118.00 GiB`** | `117.003 GiB` |
| **12+256 GB · 轻量尝鲜** | `64 GiB`（`grow_data_seed.py`） | `~133 GiB` | **`86.00 GiB`** | `85.002 GiB` |

> 512 GB 实机验证参考 LBA（4096 B 扇区）：`p15 userdata` `4,379,372 .. 38,350,591`（`129.59 GiB`）、`p16 unixnu` `38,350,592 .. 124,333,823`（`328.00 GiB`）。256 GB 机型请以本机 `sgdisk` / `gpt.py` 读取的实际末 LBA 为准，按 `1 MiB` 对齐。

### 3.1 改盘前强制全量备份原始 GPT（在 Root Android ADB 下执行）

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

### 3.2 缩小 `userdata` 并创建 `p16 unixnu`（两种方案二选一）

- **方案 A（推荐：保留原厂 Android 数据，在线无损收缩 F2FS）**：
  1. 确保 Android `/data` 已用空间远小于目标大小（例如 `< 80 GiB`，目标保留约 `129.59 GiB`）。
  2. 参考上游 [UniXNU `scripts/dual_sys/`](https://github.com/UniXNU/UniXNU/tree/main/scripts/dual_sys)（`f2fs-shrink.c` + `gpt.py`）：
     - 先用 `aarch64-linux-gnu-gcc -static -O2 f2fs-shrink.c -o f2fs-shrink` 编译静态 ARM64 工具；
     - 用 `f2fs-shrink probe /dev/block/by-name/userdata` 核实 F2FS 参数（4 KiB 块、512 块/段、1 段/节）；
     - 调用 `F2FS_IOC_RESIZE_FS`（`f2fs-shrink shrink`）先将 F2FS 文件系统无损收缩到 `new_userdata_bytes` 以内（**必须先缩文件系统，确认返回成功后再改 GPT！**）；
     - 使用 `gpt.py` 按 `1 MiB` 对齐更新 LUN0 主/备 GPT：将 `p15 userdata` 末 LBA 收缩，并在紧随其后的空间新建 `p16` 命名为 **`unixnu`**（容量 **`328.00 GiB`**）；
     - `sync` 后重启进入原厂 Android，验证 ColorOS 正常进入且 `/dev/block/by-name/unixnu` 已出现、`blockdev --getsize64 /dev/block/by-name/unixnu` >= `351,124,025,344` 字节。
- **方案 B（全新空机无数据需保留）**：
  - 若设备刚解锁、无任何 Android 资料，可在带 Root 的 Recovery 或安全环境下先用 `sgdisk` 删除并重建 `p15 userdata`（保持原起始 LBA、类型 GUID 与属性不变，容量改为 `129.59 GiB`）及 `p16 unixnu`（容量 `328.00 GiB`），随后在 Recovery 中格式化 `userdata` 再进 Android。

> **安全提醒**：执行完第 3 步后，**请先重启一次进入原厂 Android**，确认 ColorOS 与 `p16 unixnu` 分区均识别正常，再进行第 4 步。

---

## 第 4 步：从 Apple 官方 IPSW 构建并写入 `16.395 GiB` `SHNGROOT v2` 根镜像

本仓库提供了零第三方依赖的一键构建校验脚本 `scripts/build_shngroot.py`：
- 直接对接 Apple 官方 CDN 的 **`UniversalMac_27.3_26C5035r_Restore.ipsw`**（支持 HTTP Range 并发分段提取，**无需手动下载整个完整 IPSW**；如你已有本地 IPSW 文件，也可通过 `--ipsw /path/to/file.ipsw` 指定）；
- 自动提取 `OS`（`13.50 GiB`）、`Cryptex1,SystemOS`（`2.72 GiB`）、`Cryptex1,AppOS`（`52 MiB`），同时生成每个 4 KiB 块的 SHA-256 校验表（`OS.vroot` / `SystemOS.vroot` / `App.vroot`）；
- **强制逐项比对 SHA-256**：与本地构建的 `out/opd2515-stage6b.img` 内置 `kernel.macho.vroot` 6 项哈希（3 个镜像 + 3 个 `.vroot` 表）**100% 匹配才算通过**，从根本上杜绝版本不对或镜像损坏。

### 4.1 安装依赖（仅 macOS 解密 AEA 需要 `ipsw` CLI）

```bash
# macOS (Homebrew)
brew install zstd android-platform-tools blacktop/tap/ipsw
```

### 4.2 构建并自动校验 `shngroot-opd2515-26C5035r.img`（约 `16.395 GiB`）

```bash
# （可选）先 5 秒快速检查宿主机工具与 Apple 官方 IPSW 清单
python3 scripts/build_shngroot.py --check-only

# 正式构建 16.395 GiB SHNGROOT v2 镜像（自动校验全部 6 项 SHA-256）
python3 scripts/build_shngroot.py --out ./shngroot-opd2515-26C5035r.img
```

构建成功后，你会看到 `ALL 6 ENTRIES MATCH OPD2515 kernel.macho.vroot PINS 100%!` 并生成：
- `shngroot-opd2515-26C5035r.img`（约 `16.395 GiB`）
- `shngroot-opd2515-26C5035r.json`（含 `manifest_sha256` 与 6 项偏移/哈希报告）

### 4.3 将 `SHNGROOT v2` 写入平板 `/dev/block/by-name/unixnu` 并校验回读

**方案一（推荐：通过 GBL Fastboot 直接高速刷入 `unixnu` 分区，或通过 Root ADB 管道写入）**

> 注意：**仅写入新建的 `unixnu` 分区**，严禁刷写 `boot_a` / `userdata` / `efisp`！

**方式 A — 原厂 Android（Root ADB）流式写入（无需占平板 Android 剩余空间，USB 3.x 约 1–3 分钟）：**
```bash
# 1. 再次确认目标设备确实是 unixnu 且容量 >= 327.01 GiB
adb shell su -c 'ls -l /dev/block/by-name/unixnu && blockdev --getsize64 /dev/block/by-name/unixnu'

# 2. 流式写入 unixnu 分区起始位置（offset 0，仅覆盖前 16.4 GiB）
adb exec-in "su -c 'dd of=/dev/block/by-name/unixnu bs=4194304 conv=fsync'" < ./shngroot-opd2515-26C5035r.img

# 3. 回读前 4096 字节 manifest，与 shngroot-opd2515-26C5035r.json 中的 manifest_sha256 比对
adb exec-out "su -c 'dd if=/dev/block/by-name/unixnu bs=4096 count=1 2>/dev/null'" | shasum -a 256
```

（若某些旧版 `adb` 不支持 `exec-in`，可先 `adb push ./shngroot-opd2515-26C5035r.img /data/local/tmp/`，再 `adb shell su -c 'dd if=/data/local/tmp/shngroot-opd2515-26C5035r.img of=/dev/block/by-name/unixnu bs=4194304 conv=fsync && rm -f /data/local/tmp/shngroot-opd2515-26C5035r.img'`。）

---

## 第 5 步：从本机原厂 Android 提取运行期外置固件（仅读，零版权风险）

为了保证 Iris 4 视频硬解与 ADSP 重力传感器/自动旋转 100% 正常工作（并保留你这台平板原厂的 IMU 校准参数），在原厂 Android（Root ADB）下运行一条只读命令：

```bash
# 提取运行期固件（vpu40_1v.mbn + sensors_registry.bin）以及构建期所需的 5 个本机固件（gen80900_* + bdwlan.elf + regdb.bin）
bash scripts/extract_vendor_fw.sh --for-build
```

脚本会在本地生成不入仓的 `vendor-fw-out/` 与 `inputs/` 目录，包含属于你本机设备的文件：
- `vendor-fw-out/vpu40_1v.mbn`（约 `2.48 MiB`）— Iris 4 硬件视频解码固件（运行期外置）
- `vendor-fw-out/sensors_registry.bin`（约 `620 KiB`）— ADSP 传感器注册表与本机 IMU 校准包（运行期外置）
- `inputs/gpu-firmware/{gen80900_gmu.bin,gen80900_sqe.fw,gen80900_zap.mbn}` 与 `inputs/wifi-bdf/{bdwlan.elf,regdb.bin}` — 本地源码构建 `out/opd2515-stage6b.img` 所需的本机固件（通过 `board/opd2515/configs/*.pins` 校验 SHA-256）

---

## 第 6 步：运行只读体检并执行「首次初始化引导」（`--init-data`）

### 6.1 在原厂 Android（Root ADB）下运行全量只读体检

```bash
# 512 GB 机型（默认 306 GiB 种子）
bash scripts/check_prereqs.sh

# 12+256 GB 机型（传入你选用的种子，例如 data-128g.dbr.zst / data-96g.dbr.zst）
bash scripts/check_prereqs.sh --seed ./data-128g.dbr.zst
```

此时你应该看到：
- `[PASS]` 机型 `OPD2515`、Bootloader 已解锁、GBL `BOOTENTRIES` 就绪；
- `[PASS]` `unixnu` 容量充足（满足 `20 GiB` 根区 + 目标 Data 种子 + `1 GiB` 尾部护栏）、前端 `SHNGROOT` 魔数命中；
- `[WARN]` `unixnu` 中段 `SHNGDATA` 尚未初始化（全新机器的正常提示）。

### 6.2 首次进入 GBL Fastboot 并初始化持久化 Data 卷（仅需执行一次！）

> **非常关键**：日常启动镜像默认不带 `data-reset=1` 以防误清数据；**全新机器第一次启动必须用 `--init-data` 引导一次**，否则 macOS 会停留在易失内存盘模式（不保存文件，且写满 ~1.1 GiB 内存盘后易耗尽内核内存）。

1. 按第 2 步的方法进入 **GBL Fastboot**（`fastboot getvar product` 返回 `canoe`）。
2. 执行首次初始化启动命令：
   ```bash
   # 512 GB 机型（初始化 306 GiB 持久化 Data 卷）：
   bash scripts/boot_macos.sh --init-data

   # 12+256 GB 机型（初始化 128 GiB / 96 GiB 持久化 Data 卷，不改动仓库原始 boot.img）：
   bash scripts/boot_macos.sh --seed ./data-128g.dbr.zst --init-data
   ```
   按提示输入 `INIT-DATA` 确认。脚本会生成一份临时带 `data-reset=1` 的内存启动镜像并执行 `fastboot boot`（绝不改动仓库原始镜像）。
3. 约 20–30 秒后，平板自动亮屏进入 **原生 macOS 27.3 桌面**（初始账户与密码均为 **`macos`**），同时 `p16 unixnu` 中段持久化 `SHNGDATA` APFS Data 卷已完成初始化并落盘！

> **从第二次启动开始，绝对不要再加 `--init-data`！** 以后每次联机启动只需执行普通的 `bash scripts/boot_macos.sh`（256 GB 机型带上同一份 `--seed ./data-128g.dbr.zst`，你的所有 macOS 文件、App 和设置都会跨重启永久保留）。

---

## 第 7 步：部署外置固件与类 iPadOS 随行交互套件

进入 macOS 27.3 桌面后，通过 USB-C 单线复合网卡 `en1`（IPv6 Link-Local）或连上 Wi-Fi 后的 SSH 登录平板（用户名 `macos`，密码 `macos`）：

### 7.1 拷贝第 5 步提取的两份外置固件（开启视频硬解 + 自动旋屏）

```bash
# 将 <TABLET_IP> 替换为平板 Wi-Fi IP（或 USB-C en1 IPv6 地址，加 -6）
ssh macos@<TABLET_IP> "mkdir -p /Users/macos/Library/Firmware"
scp vendor-fw-out/vpu40_1v.mbn vendor-fw-out/sensors_registry.bin \
    macos@<TABLET_IP>:/Users/macos/Library/Firmware/
```

### 7.2 安装 `OPDTouchControl.app` 与 `OPDUnlock`（类 iPadOS 交互全家桶）

```bash
# 1. 解压并拷贝 OPDTouchControl.app 到平板 /Applications/
mkdir -p /tmp/opd-companion
zstd -d releases/companion/OPDTouchControl.app.tar.zst -c | tar -xf - -C /tmp/opd-companion
scp -r /tmp/opd-companion/OPDTouchControl.app macos@<TABLET_IP>:/Applications/

# 2. 解压并拷贝 OPDUnlock 套件（自定义 PIN / 九宫格手势锁屏）
mkdir -p /tmp/opd-unlock
zstd -d releases/companion/OPDUnlock-kit.tar.zst -c | tar -xf - -C /tmp/opd-unlock
scp -r /tmp/opd-unlock macos@<TABLET_IP>:/tmp/opd-unlock
```

之后正常重启一次（使用普通 `bash scripts/boot_macos.sh`，不带 `--init-data`），即可同时获得：
- Adreno 829 GPU + 2.5K 144Hz OLED + Goodix 触控 + WCN7750 Wi-Fi/蓝牙/AirDrop + 双扬声器/双麦；
- Iris 4 视频硬解（`vpu40_1v.mbn`）+ ADSP 自动旋屏（`sensors_registry.bin`）；
- `306 GiB` 持久化 APFS `Data` 卷 + `OPDTouchControl` 液态玻璃控制中心 / 类 iPadOS 虚拟键盘 + `OPDUnlock` PIN/手势锁屏！

---

## 下一步：拔掉电脑线，升级为无损双系统

确认上述全部功能运行稳定后，如需彻底脱离电脑线、开机直接选 Android 或 macOS，请继续阅读 **[docs/DUALBOOT_GUIDE.md](DUALBOOT_GUIDE.md)**（耗时约 5 分钟，仅从 `p16` 尾部收缩 `512 MiB` 建 `p17 unixnu_esp`，不动任何已有数据）。

---

## 附录：256 GB 存储与 8 GB 运存配置说明

> [!NOTE]
> **对 512 GB 存量用户零影响**：默认发布镜像（`opd2515-macos-27.3-boot.img.zst`）、内置 `306 GiB` 种子、内核与不带额外参数的 `boot_macos.sh` / `check_prereqs.sh` 均保持 100% 不变。  
> **实机验证状态**：`12 GB + 512 GB`（`OPD2515`）由作者全量实机签收；**`12 GB + 256 GB`（`OPD2515`）已由社区实机验证通过**（GitHub Issue #5，`opd-hw-check --doctor` 全绿 `HEALTHY`、无损双系统与升级全部正常）；`8 GB + 256 GB` 仍属社区实验性支持，欢迎反馈实机日志。

### A.1 256 GB 机型分区容量公式与推荐档位

内核不硬编码 `306 GiB`，而是按 `p16 unixnu` 实际大小动态计算 Data 窗口；唯一硬性约束是：

```text
unixnu_min = 20 GiB (前部 SHNGROOT 护栏)
           + (1 + ceil(pages / 32768) + pages) × 4096 B   (SHNGDATA 头 + 位图 + 数据页)
           + 1 GiB  (尾部护栏)
```

256 GB OPD2515 的 LUN0（`/dev/block/sda`）预计约 `~235.9 GiB`，扣除原厂 `p1..p14`（约 `16.71 GiB`）后 `userdata` 约 **`~219 GiB`**（实际请以 `blockdev --getsize64 /dev/block/by-name/userdata` 为准）：

| 档位 | Data 种子大小 | `unixnu` 严格下限 | 推荐 `unixnu`（含 `512 MiB` ESP 余量） | 预计 Android 剩余 |
| :--- | :---: | :---: | :---: | :---: |
| 轻量尝鲜 | `64 GiB` | `85.002 GiB` | **`86 GiB`** | `~133 GiB` |
| 均衡双系统 | `96 GiB` | `117.003 GiB` | **`118 GiB`** | `~101 GiB` |
| **macOS 优先（推荐）** | **`128 GiB`** | **`149.004 GiB`** | **`150 GiB`** | **`~69 GiB`** |
| 重度 macOS | `150 GiB` | `171.005 GiB` | **`172 GiB`** | `~47 GiB` |

> [!IMPORTANT]
> `SHNGDATA` 头绑定了种子的**逻辑大小与 SHA-256**。选定档位并首次 `--init-data` 后，**无法直接无损扩容或更换其他大小的种子**（更换会被视为新盘，需先备份数据再重新 `--init-data`），因此请在分区前一次性选好容量。

### A.2 获取或生成小容量种子（无需重编内核）

- **在 macOS 上本地生成任意 `3..1024 GiB` 容量种子**：使用 `work/UniXNU/scripts/make-data-seed.py`（或基于本地生成的 `2 GiB` 基础种子配合 `python3 scripts/grow_data_seed.py --gib 128 base.dbr data-128g.dbr`）在本地生成；脚本会自动保留并校验内核所需的固定 APFS Data 卷 UUID（`5D3CFD95-EC1B-400C-9CB9-58D9ADC72197`）。

### A.3 256 GB 机型体检、首次初始化与日常启动

1. **第 3 步分区**：按上表将 `p16 unixnu` 设为对应推荐大小（例如 `150 GiB` 对应 `128 GiB` 种子），其余第 1、2、4、5 步与 512 GB 完全一致。
2. **第 6.1 步只读体检**：传入 `--seed`（或 `--data-gib`）：
   ```bash
   bash scripts/check_prereqs.sh --seed ./data-128g.dbr.zst
   ```
3. **第 6.2 步首次初始化（仅执行一次）**：
   ```bash
   bash scripts/boot_macos.sh --seed ./data-128g.dbr.zst --init-data
   ```
   `boot_macos.sh` 会在临时目录中基于已校验的官方 `boot.img` 自动替换 `scratch-data.img` 并附加 `data-reset=1`，**绝不改动仓库原始发布镜像**。
4. **日常联机启动**：每次启动只需带上同一份 `--seed`（即使未来升级到新版 `boot.img` 也无需重打镜像）：
   ```bash
   bash scripts/boot_macos.sh --seed ./data-128g.dbr.zst
   ```
   （如需生成一份独立固化好的 `.img` 文件，也可直接运行 `python3 scripts/patch_bootimg_args.py out/opd2515-stage6b.img ./boot-128g.img --replace-seed ./data-128g.dbr.zst`，随后用 `bash scripts/boot_macos.sh --image ./boot-128g.img` 启动。）
5. **脱线双系统（`p17 unixnu_esp`）**：将解压后的自定义 `.dbr` 覆盖复制到 `p17` 的 `/EFI/UniXNU/Payloads/scratch-data.img`。后续使用 `scripts/prepare_esp_upgrade.py` 升级内核时**不会覆盖** `scratch-data.img`，可安心升级。

### A.4 8 GB 运存（`8 GB + 256 GB`）说明

- `DarwinBoot` 默认启用 `DarwinDynamicHighWindowSize`，会按 UEFI Memory Map 动态适配 `4 GiB` 以上高位 DDR，与 12 GB 版本共用同一份内核与 `boot.img`。
- 8 GB 机型扣除固件与低位保留区后，XNU 实际可用内存预计约 `~6.2–6.5 GiB`（对比 12 GB 约 `10.32 GiB`），多开 Electron/Chromium 应用时更易触发内存压缩或 Jetsam。
- 可选省内存参数：内核默认将全量 `.vroot` 哈希表常驻内存（约 `136 MiB`），8 GB 机型可通过 `patch_bootimg_args.py` 添加 `--add-arg vroot-cache-mb=16`（或 `32`）立省约 `104–120 MiB` 常驻内存。
- 若你是 8 GB 机型（或 `OPD2516` 柔光版）用户，欢迎在 GitHub Issue 回传 `getprop`、Android 侧 `live.dts` 及串口 `OPD2515-EFIMAP` / `DARWINBOOT` 日志以便我们完成实机签收。
