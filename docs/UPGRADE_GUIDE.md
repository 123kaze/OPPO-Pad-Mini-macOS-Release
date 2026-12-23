# 存量用户安全升级完整指南（`v0.1.0`–`v0.5.1` → `v0.5.2`，100% 保留数据）

> **好消息：这是一次 100% 无损平滑升级（512 GB 与 12+256 GB 机型通用）！**  
> 你**不需要**重建 `16.395 GiB SHNGROOT v2` 系统根盘，**不需要**清空 `SHNGDATA` 个人数据卷（无论 512 GB 的 `306 GiB` 还是 **256 GB 的 `96/128 GiB` 自定义种子**，**严禁在升级时执行 `--init-data`！**），也**不需要**重提外置固件或改写 `BOOTENTRIES` / GPT / `sde88`。
>
> **合规整改后为什么没有预编译 `boot.img` 下载了？存量用户怎么省事？**  
> 为严格遵守开源许可证与第三方版权规范（[#26](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/26)），本仓库与 GitHub Releases 不再分发预编译 `boot.img.zst` / `kernel.macho` / `.opdpkg`。但针对**已有旧版安装**的存量用户，我们提供了**三条零数据丢失的升级路线**：
> 1. **路线 1（推荐 · Mac 3 分钟极速重编）**：用新增的 `scripts/prepare_runtime_inputs.py import-from-esp` **3 秒导入你平板 `p17` 现成的 `.gpuaddon`/`.trustcache`/`scratch-data.img`**（完全跳过 Mesa/Rust 与 Data 种子构建！），只编译新版内核 + 打包 `out/opd2515-stage6b.img`，再直接拖入 `OPDTouchControl → 系统更新` 或用 `prepare_esp_upgrade.py` 双槽无损升级；
> 2. **路线 2（免电脑 · 平板本机增量编译双槽 OTA `source_build`）**：先更新新版开源 `OPDTouchControl.app` 并点击「系统更新」橙色横幅 **「一键升级守护进程」**（或终端运行 `sudo /Applications/OPDTouchControl.app/Contents/Helpers/opd-updater install-daemon`）将 `opd-updaterd` 同步至 **`v2.0.0`**；在平板准备好 LLVM-23 / `dtc` 并执行一次 `sudo opd-updater init-builder` 后，以后每次发版可直接在平板 **「OPPO Pad 控制中心 → 系统更新」** 一键下载开源源码包并在 8 核 Oryon 本机增量编译 + 双槽自动试飞（未配本机编译环境时也可点击 **「仅更新开源随行套件」**）；
> 3. **路线 3（3 秒轻量更新 · 仅升随行套件与 EFI）**：无需重编内核，直接更新仓库 `releases/` 的纯开源 `OPDTouchControl.app`（立即获得虚拟键盘 K1–K5 极速响应修复与 `opd-updater v2.0`）、`UniXNU.efi`、`DarwinBoot.efi` 与 `OPDCamera-kit`。

> [!IMPORTANT]
> **老克隆仓库 `git pull` 必看（历史二进制清理同步命令）**  
> 为彻底清除历史提交中遗留的闭源二进制镜像，仓库主分支执行过一次 `git filter-repo` 历史清理。如果你此前已经 `git clone` 过本仓库，**直接运行 `git pull --ff-only` 会报分叉错误**，请改用以下两行同步对齐（或直接重新 `git clone`）：
> ```bash
> cd OPPO-Pad-Mini-macOS-Release
> git fetch origin && git reset --hard origin/main
> ```
> （仅影响本地跟踪分支指针，已 `.gitignore` 的 `work/`、`inputs/`、`out/`、`esp-backup/` 均不受影响。）

---

## 一、自 `v0.4.0` 以来的核心更新与跨版本兼容矩阵

### 1.1 `v0.5.1` → `v0.5.2` 核心更新

- **应用兼容性、图形与存储改善**：修复 Go 程序偶发闪退（[#51](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/51) & [`UniXNU#1`](https://github.com/GuangYiDing/UniXNU/pull/1)）与飞连等软件安装拦截（[#66](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/66)）；修复部分 Flutter 应用、网页图形加速与截屏画面异常（[`AdrenoMetal#7`](https://github.com/GuangYiDing/AdrenoMetal/pull/7)/[`#8`](https://github.com/GuangYiDing/AdrenoMetal/pull/8)/[`#9`](https://github.com/GuangYiDing/AdrenoMetal/pull/9)）；内置存储正确识别为内置硬盘（[`RamBlock#1`](https://github.com/GuangYiDing/RamBlock/pull/1)）；修复「系统设置 → 锁屏」配置读取（[#46](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/46)）。
- **锁屏省电、自动亮度与无线适配**：修复锁屏后台音频服务异常耗电与解锁清晰度/卡死问题（[#69](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/69) / [#48](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/48)，需同步更新 `OPDUnlock` 随行包）；修复室内自动亮度异常飙高（[#49](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/49)）与调频温控周期（[#43](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/43)）；增强 Wi-Fi 选网与 5 GHz 苹果个人热点，并全面支持 **ColorOS `16.0.10.500` 与 Android A/B 双槽位**（[#42](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/42)/[#47](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/47)）。
- **OTA 升级修复**：修复自编译 / GitHub Actions 用户的在线系统更新校验（[#71](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/71)，Fixes [#64](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/64) & [#76](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/76)），更新 `OPDTouchControl.app`（内置 `opd-updaterd v2.0.1`）。

### 1.2 `v0.5.0` → `v0.5.1` 核心更新

- **图形栈与内核稳定性**：合入 `AdrenoMetal` PRs #3–#6 + `MTLArgumentEncoder`（`UniXNU@d040838`），修复 `AGXBoView` backing 生命周期引发的 `pmap_assert_free` 内核 Panic，新增早期 Panic 16 层栈回溯与 VA 转储（`0039`），补全 `VtHost esup` 编码器属性。
- **原生 AirDrop 全栈发现修复（Closes #25）**：联动修复 Wi-Fi AWDL `vdev 1`、BLE MultiAdv、Sharing 与 macOS 27.3 NECP 独立 `SIGNING_IDENTIFIER` 策略评估（`0040`），并新增脏工作区感知 `build_id` / `.meta.json` / `[opd-id]` 防镜像混淆守卫。
- **随行套件、诊断与工具链**：`OPDPenBridge` 保留 Pencil 3 Pro >4095 压感（#29）、`OPDTouchControl` 新增 T0→T1 复现录制/全量崩溃现场保全与 `OPDLogSanitizer` 脱敏修复（#31/#39）、`prepare_esp_upgrade.py` TOML 合法性修复（#30）与 `prepare_runtime_inputs.py` `OPDCamera` 路径修复（#36）。

### 1.3 `v0.4.0` → `v0.5.0` 核心更新

- **USB-C DisplayPort Alt-Mode 原生外接双屏（A1.4）+ DP 音频（A6.2）+ Type-C 数字音频（A6.1）+ 有源 PD 扩展坞（A1.3）**：支持 USB-C 直连显示器/扩展坞双屏输出、DP 音频回传、`AppleUSBAudio` USB-C 数字耳机/声卡，有源 PD/DP 扩展坞无需 5V OTG 升压自动进入 USB Host 边充边用；根治拔掉 DP 线 CB3 故障与退出 xHCI 时的内核 Panic，并将内核 `text_fixups` 容量上限扩展至 64。
- **虚拟键盘 K1–K5 呼出与打字延迟全面根治（`OPDTouchControl.app`）**：移除悬浮键盘全宽重度 `.glassEffect`、将 `AVAudioEngine` 移出 `@MainActor` 并加退避重试、改用 `CALayer` 零重绘按键高亮、CoreText 与 SF Symbols 全缓存、修复 K5.4 划键轨迹双翻转与游标 HUD 缓存，大幅降低打字 CPU 占用与呼出延迟。
- **100% 开源合规双槽 OTA v2.0（`opd-updater v2.0` + `ota_local_build.py`）**：支持 `oss_only`（纯开源 EFI + 随行套件 3 秒在线更新）、`source_build`（免电脑平板本机增量编译 + 纯 Python `XnuPrelink` 双槽更新）与 `local_bootimg`（拖入本地编译镜像离线更新）三种模式，全程受 Ed25519 签名、租约只读 `p17` 与 `BootGuard` 自动回退保护。

### 1.4 跨版本升级兼容性对照表（`v0.1.0`–`v0.5.1` → `v0.5.2`）

| 组件 | 从 **`v0.4.0`** 升级 | 从 **`v0.3.0`–`v0.3.2`** 升级 | 从 **`v0.1.0`–`v0.2.5`** 升级 | 说明 |
|---|:-:|:-:|:-:|---|
| `16.395 GiB SHNGROOT v2` 系统根盘 | **无需改动** | **无需改动** | **无需改动** | 每台本机自建环境会生成独立的 RSA-3072 签名密钥，因此签名后的 `kernel.macho.vroot` 文件指纹（`vroot=`）因机而异；OTA 根盘兼容性统一由确定性内容摘要 `vroot_content=` / `required_root_content_sha256`（`VROOTC01`：`01a06753…`）校验，`26C5035r` 全历史版本一致 |
| `SHNGDATA` 持久化数据卷（`306`/`128`/`96 GiB`） | **无需改动** | **无需改动** | **无需改动** | **严禁**使用 `--init-data`！升级不覆盖 `p17` 上的自定义 `scratch-data.img` |
| 本机外置固件（`vpu40_1v.mbn` / `sensors_registry.bin`） | **无需改动** | **无需改动** | **无需改动** | `/Users/macos/Library/Firmware/` 原样保留（启用平板本机 OTA 时再多拷 5 个构建期固件进去即可） |
| `BOOTENTRIES` / `sde88` / GPT | **无需改动** | **无需改动** | **无需改动** | 底层分区表与启动菜单 0 字节变化 |
| `UniXNU.efi`（脱线双系统） | **无需改动** | **推荐更新** | **推荐更新** | 最新开源 `releases/efi/UniXNU.efi`（`115,712 B`，SHA-256 `45c277c7…`）含 FDT-less Boot Guard 兜底 |
| `DarwinBoot.efi`（脱线双系统） | **无需改动** | **无需改动** | **必须更新** | `releases/efi/DarwinBoot.efi`（`60,928 B`，SHA-256 `5f0c2ef9…`）自动生成并持久化每机独立硬件身份 `IDENTITY.BIN` |
| **内核组件（`kernel.macho` + `.adt`）** | **必须更新** | **必须更新** | **必须更新** | 启用 DP 双屏、DP/USB-C 音频、有源 PD 扩展坞、`text_fixups=64` 与 DP 热拔稳定性修复 |
| **`.gpuaddon` + `.trustcache`** | **与 `v0.4.0` 完全兼容（可直接复用！）** | **推荐重建**（获 `AdrenoMetal` 照片/视频修复与 `OPDCamera` 信任） | **必须重建** | `v0.4.0` 用户的 `p17` 已内置最新 `AdrenoMetal@d7451d4` 与 `OPDCamera` CDHash，用 `import-from-esp` 3 秒复用即可！`v0.3.2` 及更早用户如需「照片」与双摄修复，请按 `BUILD_FROM_SOURCE.md` 重建 `.gpuaddon` 与 `.trustcache` |
| **`unixnu.toml` 启动参数 `args`** | **无需改动**（或由 `prepare_esp_upgrade.py` 自动同步） | **按需更新**（补 `[ui] scale = 4` / Boot Guard） | **必须更新** | `prepare_esp_upgrade.py --existing-toml` 自动仅改目标槽位并打印 diff |
| **`OPDTouchControl.app`** | **强烈推荐更新** | **强烈推荐更新** | **强烈推荐更新** | **新版（内置 K1–K5 虚拟键盘提速修复 + `opd-updater v2.0` 合规双槽 OTA）**，沿用同一签名保留 TCC 授权 |
| `OPDCamera-kit.tar.zst` | 已装则无需改动 | **推荐安装** | **推荐安装** | 需搭配含 `OPDCamera` CDHash 的 `v0.4.0+` `.trustcache` |
| `opd-colorspace` | 已装则无需改动 | 已装则无需改动 | **强烈建议安装** | `bash tools/tablet/install-opd-colorspace.sh --deploy --host ...`，显著降低 120 Hz 发热 |

---

## 二、路线 1（推荐）：Mac 宿主机 3 分钟极速编译 + 双槽无损升级

> 适用人群：手边有 Apple Silicon Mac 的全部存量用户（`v0.1.0`–`v0.4.0`，512 GB 与 12+256 GB 通用）。  
> **`v0.4.0` 用户最快**：借助 `import-from-esp` 3 秒复用现有 `p17` 的 `.gpuaddon`/`.trustcache`/`scratch-data.img`，无需编译 Mesa/Rust，只需约 3 分钟完成增量内核编译！

### 1.1 同步源码与 `UniXNU` Fork

```bash
cd OPPO-Pad-Mini-macOS-Release

# 1. 对齐清理历史后的最新主分支
git fetch origin && git reset --hard origin/main

# 2. 校验仓库内纯开源 EFI 与随行套件 SHA-256
(cd releases && shasum -a 256 -c SHA256SUMS.txt)

# 3. 初始化/同步 UniXNU Fork 至最新锁定提交 (ec9c337)
bash scripts/setup_build.sh
git -C work/UniXNU fetch origin && git -C work/UniXNU checkout ec9c337
git -C work/UniXNU submodule sync --recursive && git -C work/UniXNU submodule update --init --recursive

# 4. 确保 python3 >= 3.11 且 llvm 在 PATH 中，拉取/刷新配置
export PATH="/opt/homebrew/opt/python@3.12/bin:/opt/homebrew/opt/llvm/bin:$PATH"
(cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig && ./unixnu fetch)
```

### 1.2 一次性提取构建期本机固件（如以前未提取过）

在平板原厂 Android（Root ADB）下执行一次只读提取（如 `inputs/gpu-firmware/` 与 `inputs/wifi-bdf/` 已存在可跳过）：

```bash
bash scripts/extract_vendor_fw.sh --for-build
```

### 1.3 备份 `p17 unixnu_esp` 并 3 秒导入你的现有 `runtime/`（免编 Mesa/Rust！）

如果你已部署脱线双系统，先在原厂 Android（Root ADB）下做一份 512 MiB `p17 unixnu_esp` 整分区备份（既作为 1 分钟回滚保险，又直接作为 `runtime/` 导入源！）：

```bash
mkdir -p esp-backup
adb shell su -c '
  readlink -f /dev/block/by-name/unixnu_esp
  blockdev --getsize64 /dev/block/by-name/unixnu_esp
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

然后一条命令把你自己的 `.gpuaddon`、`.trustcache` 和 `scratch-data.img`（自动识别 512 GB `306g` 或 256 GB `128g`/`96g` 并同步写入 `unixnu.local.toml`）导入并校验：

```bash
# 从刚才备份的 unixnu_esp-backup.img 导入（约 3 秒）：
python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-img esp-backup/unixnu_esp-backup.img

# （或者如果你只用联机 fastboot boot、没有 p17，直接从电脑上旧的 v0.4.0 boot.img 导入：）
# python3 scripts/prepare_runtime_inputs.py import-from-esp --boot-img /path/to/old-boot.img.zst
```

> **提示（`v0.1.0`–`v0.3.2` 跨大版本用户）**：如果你是从 `v0.3.2` 或更早版本直接跨版升上来，旧 `p17` 里的 `.gpuaddon`/`.trustcache` 不含 `v0.4.0` 的 `AdrenoMetal` 照片/视频修复和 `OPDCamera` 签名。导入后可正常启动所有新内核特性（DP 双屏/音频等），但若同时想要照片修复与前后双摄，请按 [docs/BUILD_FROM_SOURCE.md](BUILD_FROM_SOURCE.md) 第 4 步路线 B 运行 `python3 scripts/prepare_runtime_inputs.py build-gpu-and-trust --build-plugin` 重建一次。

### 1.4 校验输入并编译新版 `out/opd2515-stage6b.img`

```bash
python3 scripts/prepare_runtime_inputs.py check
bash scripts/build_and_audit.sh
```

看到 `ALL PRE-FLIGHT GATES PASSED (100% GREEN).` 即生成并验通最新镜像 `out/opd2515-stage6b.img`！

### 1.5 将新版镜像安全刷入平板（三种方式任选其一，严禁 `--init-data`！）

#### 方式 1A（最推荐 · 已装 `v0.4.0` 脱线双系统，免切 Android！）

1. 先按下方 **[第五节](#五更新开源随行套件opdtouchcontrolapp--可选套件)** 更新平板上的 `OPDTouchControl.app`（或在 `v0.4.0` 原版控制中心中同样支持离线拖入）；
2. 把刚编译好的 `out/opd2515-stage6b.img` 通过 AirDrop / `scp` 传到平板桌面；
3. 打开 **「OPPO Pad 控制中心 → 系统更新」**，直接把 `opd2515-stage6b.img` 拖入离线更新框（或在平板终端运行 `sudo opd-updater stage-next --local ~/Desktop/opd2515-stage6b.img`）；
4. 控制中心自动校验并通过短时租约写入 `p17` `macos-next` 槽位（`macos-stable` 原封不动）→ 点击重启试飞（若异常，连续 2 次未进桌面 `UniXNU.efi` 自动回退 `macos-stable`）→ 进桌面验证稳定后点击 **「晋升至 Stable」** 即可完成双槽同步！

#### 方式 1B（仅联机 `fastboot boot` 零写盘用户）

进入 **GBL Fastboot**（`fastboot getvar product` 必须返回 `canoe`），直接运行（**绝不要加 `--init-data`！**）：

```bash
bash scripts/boot_macos.sh
```

> 若你是 256 GB 机型且已在 1.3 步导入了自己的 128G/96G 种子，新编出的 `out/opd2515-stage6b.img` 已经直接内含你的种子，直接运行 `bash scripts/boot_macos.sh` 即可，无需额外参数。

#### 方式 1C（手工经 Android Root ADB 双槽更新 `p17 unixnu_esp`，适用所有旧版 `v0.1.0`–`v0.4.0`）

1. **（建议）零写盘 RAM 试跑**：先在 GBL Fastboot 执行一次 `bash scripts/boot_macos.sh` 确认能顺滑进入桌面，再重启回原厂 Android。
2. **在 Mac 宿主机生成 `next` 试飞槽位包**（保持 `stable` 原封不动，且**不会覆盖** 256 GB 自定义 `scratch-data.img`）：
   ```bash
   python3 scripts/prepare_esp_upgrade.py out/opd2515-stage6b.img \
     --slot next \
     --existing-toml esp-backup/unixnu.toml.orig \
     --set-ui-scale 4 \
     --enable-boot-guard \
     --out esp-stage/next
   ```
3. **写入 `next` 槽位（`v0.1.0`–`v0.3.2` 跨版用户同时替换 `DarwinBoot.efi` 与 `UniXNU.efi`）并核验 SHA-256**：
   ```bash
   adb shell 'rm -rf /data/local/tmp/opd_next && mkdir -p /data/local/tmp/opd_next'
   adb push esp-stage/next/Payloads /data/local/tmp/opd_next/
   adb push esp-stage/next/unixnu.toml /data/local/tmp/opd_next/unixnu.toml
   adb push releases/efi/DarwinBoot.efi /data/local/tmp/opd_next/DarwinBoot.efi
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
     (cd "$DST/Payloads" && grep -v "^#" /data/local/tmp/opd_next/Payloads/SHA256SUMS-next.txt | sha256sum -c -)

     mkdir -p "$DST/Drivers"
     cp /data/local/tmp/opd_next/DarwinBoot.efi "$DST/Drivers/DarwinBoot.efi.tmp"
     mv -f "$DST/Drivers/DarwinBoot.efi.tmp" "$DST/Drivers/DarwinBoot.efi"
     echo "5f0c2ef968cb5da36d1df37b2b3af312f4a5ff843f5b640d9d94029354a56d61  $DST/Drivers/DarwinBoot.efi" | sha256sum -c -

     cp /data/local/tmp/opd_next/UniXNU.efi "$DST/UniXNU.efi.tmp"
     mv -f "$DST/UniXNU.efi.tmp" "$DST/UniXNU.efi"
     cp /data/local/tmp/opd_next/UniXNU.efi "/data/local/tmp/esp_mnt/EFI/BOOT/BOOTAA64.EFI.tmp"
     mv -f "/data/local/tmp/esp_mnt/EFI/BOOT/BOOTAA64.EFI.tmp" "/data/local/tmp/esp_mnt/EFI/BOOT/BOOTAA64.EFI"
     echo "45c277c7aaefe253273a6cb5253708f0c23d339f5904f0482bed9e177afeec8e  $DST/UniXNU.efi" | sha256sum -c -

     cp /data/local/tmp/opd_next/unixnu.toml "$DST/unixnu.toml.tmp"
     mv -f "$DST/unixnu.toml.tmp" "$DST/unixnu.toml"
     sync
     umount /data/local/tmp/esp_mnt

     if [ -f /mnt/vendor/persist/efisp/UniXNU.efi ]; then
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
4. **拔线验证 `next` 槽位**：重启平板按住「音量上键」→ `macOS 27.3` → 选中 **`macOS 27.3 (Next / Canary)`** 进桌面验收。
5. **验收无误后升格至默认 `stable` 槽位**：
   - 若已进新版桌面且装好新版 `OPDTouchControl.app`，可直接点击 **「系统更新 → 晋升至 Stable」**（或 `sudo opd-updater promote-stable`）；
   - 或切回原厂 Android（Root ADB）执行传统升格：
     ```bash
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
       (cd "$DST/Payloads" && grep -v "^#" /data/local/tmp/SHA256SUMS-stable.txt | sha256sum -c -)
       cp /data/local/tmp/unixnu.toml.stable "$DST/unixnu.toml.tmp"
       mv -f "$DST/unixnu.toml.tmp" "$DST/unixnu.toml"
       sync
       umount /data/local/tmp/esp_mnt
       echo "STABLE_SLOT_OK"
     '
     ```

---

## 三、路线 2（免外接电脑）：平板本机增量编译双槽 OTA（`source_build`）

> 适用人群：已在平板上运行 `v0.4.0` 脱线双系统，希望**今后完全摆脱外接 Mac**、直接在平板上一键完成内核与随行套件升级的用户。

### 3.1 前置准备（在平板 macOS 上只需做一次）

1. **先安装新版开源 `OPDTouchControl.app`**（含 `opd-updater v2.0.1` 与 `ota_local_build.py`，支持基于确定性 `vroot_content=` / `required_root_content_sha256` 的自建密钥 OTA 兼容校验，并自动复用本机 `verified-root-26C5035r` 签名密钥），见下方 **[第五节](#五更新开源随行套件opdtouchcontrolapp--可选套件)**；
2. **确保平板本机已备好 5 个构建期固件**（从你自己的原厂 Android 通过 `extract_vendor_fw.sh --for-build` 提取后拷入 `/Users/macos/Library/Firmware/`）：
   - `gen80900_gmu.bin`、`gen80900_sqe.fw`、`gen80900_zap.mbn`、`bdwlan.elf`、`regdb.bin`
3. **在平板终端安装轻量编译工具并初始化本机构建工作区**：
   ```bash
   # 在平板 macOS 终端中执行（首次安装约需几分钟）
   xcode-select --install
   brew install python@3.12 llvm lld dtc

   # 一次性初始化免电脑构建工作区（自动克隆 UniXNU、从 Apple CDN HTTP Range 拉取并校验 26C5035r KernelCache、校验本机 5 个固件）
   sudo opd-updater init-builder --fw-dir /Users/macos/Library/Firmware
   ```
   检查状态：`opd-updater builder-status` 返回 `ready: true`。

### 3.2 日常一键在线双槽升级

以后每次发布新版本，只需：
1. 打开 **「OPPO Pad 控制中心 → 系统更新」** 点击 **「检查更新」**（或终端运行 `sudo opd-updater stage-next --release <tag>`）；
2. 平板会从 GitHub Release 下载几 MB 的 **Ed25519 已验签纯开源源码包**（`opd2515-<tag>-src.tar.gz`），使用 8 核 Oryon 在本机完成增量编译 + 纯 Python `XnuPrelink`，并经租约保护写入 `p17` `macos-next` 槽位后自动回锁只读；
3. 点击 **「立即重启并试飞 Next 槽位」**（若 2 次未成功进入桌面，`UniXNU.efi` Boot Guard 自动回退 `macos-stable`）；
4. 进桌面体验稳定后，点击 **「晋升至 Stable」**（或 `sudo opd-updater promote-stable`）即可完成双槽同步！

---

## 四、路线 3（3 秒轻量更新）：仅更新开源随行套件与 EFI（不重编内核）

如果你暂时不想编译内核，也可以在 30 秒内先升级全部纯开源用户态应用与 EFI（立即享受 **虚拟键盘 K1–K5 呼出与打字延迟根治** 与 **`opd-updater v2.0`**）：
- 如果已运行 `v0.4.0` 且发布了 `oss_only` OTA 清单：直接在 **「OPPO Pad 控制中心 → 系统更新」** 一键在线更新纯开源组件；
- 或直接按下方第五节通过 SSH 替换 `/Applications/OPDTouchControl.app`（不会触碰 `p17` 或内核，100% 零风险）。

---

## 五、更新开源随行套件（`OPDTouchControl.app` + 可选套件）

进入 macOS 桌面后，通过 Wi-Fi SSH 或 USB-C `en1` IPv6 SSH 在 Mac 宿主机执行（或直接在平板上从最新 GitHub Release 下载对应 `.tar.zst` 解压替换）：

```bash
TABLET="macos@<TABLET_IP>"   # 或 USB-C IPv6：macos@fe80::...%enX

# 1. 解压新版 OPDTouchControl.app（含 K1–K5 键盘提速修复 + opd-updater v2.0，沿用原签名保留 TCC 授权）
rm -rf /tmp/opd-upd && mkdir -p /tmp/opd-upd
zstd -dc releases/companion/OPDTouchControl.app.tar.zst | tar -xf - -C /tmp/opd-upd
zstd -dc releases/companion/opd-hw-check.tar.zst | tar -xf - -C /tmp/opd-upd

# 2. 推送至平板临时目录
scp -r /tmp/opd-upd/OPDTouchControl.app "$TABLET:/tmp/OPDTouchControl.app.new"
scp /tmp/opd-upd/opd-hw-check "$TABLET:/tmp/opd-hw-check.new"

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

### 按来源版本补齐的可选套件（如已装过最新则可跳过）

- **`OPDCamera`（前后双摄 `CMIOExtension`，免 `sudo`，需 `v0.4.0+` `.trustcache`）**：
  ```bash
  rm -rf /tmp/opd-cam && mkdir -p /tmp/opd-cam
  zstd -dc releases/companion/OPDCamera-kit.tar.zst | tar -xf - -C /tmp/opd-cam
  scp -r /tmp/opd-cam "$TABLET:/tmp/opd-cam"
  ssh "$TABLET" 'bash /tmp/opd-cam/install.sh && rm -rf /tmp/opd-cam'
  ```
- **`opd-colorspace`（冷开机 Display P3 色彩空间持久化，大幅降低 120 Hz 发热）**：
  ```bash
  bash tools/tablet/install-opd-colorspace.sh --deploy --host "$TABLET"
  ```
- **`OPDUnlock`（从 `v0.1.0`–`v0.2.1` 跨版建议更新）** / **`OPDPenBridge`（OPPO Pencil 3 用户）**：解压 `releases/companion/OPDUnlock-kit.tar.zst` 或 `OPDPenBridge-kit.tar.zst` 后按包内说明替换。
- **`OPDInputMethod`（可选 Rime 雾凇拼音输入法）**：在本地运行 `bash tools/tablet/OPDInputMethod/build_and_install.sh` 自行编译安装（依赖 Homebrew `librime`）。

---

## 六、升级后验收清单

在平板终端或 SSH 中运行：

```bash
# 1. 一键硬件健康体检（预期 Result: HEALTHY，49/49 TSENS，smmu_err=0）
~/bin/opd-hw-check --doctor

# 2. 核验新版 opd-updater v2.0 与系统更新就绪状态
/Applications/OPDTouchControl.app/Contents/Helpers/opd-updater status

# 3. 核验核心系统状态（ROSV、/Library/Apple、内核构型、Display P3）
df -h / /System/Volumes/Data
sysctl kern.opd2515.build_info
/usr/local/bin/opd-colorspace status 2>/dev/null || true

# 4. （如有 USB-C 显示器 / 有源 PD 扩展坞 / USB-C 音频设备）插入验证外接双屏、DP/USB-C 音频输出与热拔稳定零重启
system_profiler SPDisplaysDataType SPAudioDataType | head -n 60
```

---

## 七、1 分钟无损回滚方案

- **仅写入了 `next` 槽位（`stable` 未动）**：开机按住音量上键 → `macOS 27.3` → 选中 **`macOS 27.3 (Stable)`**（或放任 `BootGuard` 在连续 2 次失败后自动回退），1 秒恢复旧版。
- **已升格 `stable` 后想回退旧版**：回到原厂 Android（Root ADB），恢复 1.3 步备份的 `esp-backup/unixnu_esp-backup.img`：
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
