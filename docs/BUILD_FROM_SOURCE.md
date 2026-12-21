# 从源码构建（Build from Source）

本指南说明如何在 **Apple Silicon macOS** 宿主机上从本仓库源码构建 OPPO Pad Mini（`OPD2515` / `SM8845P`）的 macOS 27.3（`26C5035r`）内核镜像与随行交互套件。

> **安全红线**：本仓库绝不分发高通/OPPO 专有固件二进制或 Apple OS 二进制。所有构建期固件均需从**你自己的设备**通过只读 `adb` 提取到 gitignored 的 `inputs/` 目录；测试启动始终使用 `fastboot boot` 纯内存引导，**严禁**对底层分区执行 `flash`/`erase`/`format`。

---

## 一、目录布局（源码与发行版共存）

| 路径 | 作用 |
|---|---|
| `board/sm8845/` | SM8845P 公共 DTSI、内核配置片段与 SoC 级 XNU 补丁 |
| `board/opd2515/` | OPD2515 `board.toml`、DTS、驱动源码（`package/`）、`unixnu.lock`、固件 `.pins` 与补丁集（`patches/{xnu,efisp}/`） |
| `tools/tablet/` | 随行应用与工具源码：`OPDTouchControl`、`OPDUnlock`、`OPDPenBridge`、`opd-hw-check.c`、`opd-display-*.m`、`opd-kbd-inject.mm` |
| `tests/` | 宿主机同源 C/C++/Swift 单元测试（Gate C，直接 `#include` 生产头文件并以 ASan/UBSan 编译） |
| `scripts/setup_build.sh` | 一键拉取 OPD2515 `UniXNU` Fork（`opd2515` 分支，锁 `f997d41`）并初始化子模块 |
| `scripts/build_and_audit.sh` | 增量编译内核 + payload + 打包 `boot.img` + 门禁审计 |
| `scripts/preflight_audit.py` | 四重门禁（Gate A 栈帧/符号/ISV=1、Gate B 源码契约与 `.pins`、Gate C 宿主机单测、Gate D 镜像完整性） |
| `work/`、`inputs/`、`out/` | **已 `.gitignore`** — 本地 `UniXNU` 工作区、提取的本机固件与构建产物 |

---

## 二、环境前置要求

- **宿主机**：Apple Silicon Mac，macOS 15+，Xcode（含 `macosx` 与 `iphoneos` SDK）
- **工具链**：
  - **LLVM 23**（提供 `clang`、`lld-link`、`llvm-ar`、`llvm-nm`、`llvm-objdump`、`llvm-objcopy` 等；例如 `brew install llvm lld` 或解压官方 `LLVM-23.1.5-macOS-ARM64` 到 `work/toolchain/`）
  - **Python ≥ 3.11**（`UniXNU` 依赖标准库 `tomllib`）
  - **Git**、**zstd**、**mtools**、**dtc**、**Rust**（仅全量重编 `AdrenoMetal` / `UniXNU` Rust 工具链时需要）
  - **adb** / **fastboot**（`brew install android-platform-tools`）
- **磁盘空间**：建议预留 **≥ 30 GB**（含 `UniXNU`、XNU/EDK2 源码树与编译缓存）。

---

## 三、快速开始（5 步构建 `boot.img`）

### 第 1 步：初始化 `work/UniXNU`（OPD2515 Fork）

```bash
bash scripts/setup_build.sh
```

脚本会：
1. 克隆 `https://github.com/GuangYiDing/UniXNU.git`（`opd2515` 分支）到 `work/UniXNU` 并检出已验证的 `f997d41`（同时添加上游 `upstream` remote `https://github.com/UniXNU/UniXNU.git`）；
2. 同步并初始化全部子模块（其中 `DarwinBoot`、`RamBlock`、`ArmSmmu4K`、`XnuPrelink`、`AdrenoMetal` 5 个含 OPD2515 改动的子模块通过 `.gitmodules` 指向 `GuangYiDing/*` 的 `opd2515` 分支，其余子模块保持指向上游 `UniXNU/*`，无需再手工打补丁）；
3. 生成 `work/UniXNU/unixnu.local.toml` 并拷贝 `NativeAdrenoMetal.primelist`。

### 第 2 步：从自己的设备只读提取专有固件

将平板启动至 **已 Root 的原厂 ColorOS（`OPD2515_16.0.8.310(CN01)`）** 并开启 USB 调试，执行：

```bash
bash scripts/extract_vendor_fw.sh --for-build
```

除运行期 `vpu40_1v.mbn` 与 `sensors_registry.bin` 外，`--for-build` 还会把编译期必需的 5 个文件提取到 `inputs/` 并对照 `board/opd2515/configs/*.pins` 校验 SHA-256：
- `inputs/gpu-firmware/{gen80900_gmu.bin,gen80900_sqe.fw,gen80900_zap.mbn}`
- `inputs/wifi-bdf/{bdwlan.elf,regdb.bin}`

### 第 3 步：拉取锁定上游源码并生成配置

```bash
(cd work/UniXNU && ./unixnu fetch && ./unixnu defconfig)
```

> 若修改了 `board/opd2515/configs/opd2515_macos_defconfig` 或 `board.toml` 的配置片段，需重新执行一次 `./unixnu defconfig`。

### 第 4 步：本地从零生成 `runtime/` 负载（全部来自本机源码与 Apple 官方 IPSW）

`work/UniXNU/unixnu.local.toml` 需要以下 3 个文件位于 `work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/`（由用户在本地从源码与自己合法获取的 Apple `26C5035r` IPSW 构建，**本仓库不分发这些预编译产物**）：
- `opd2515-gpu-addon.bin`（`NativeAdrenoMetal` + `BlueTool`）：使用 `work/UniXNU/drivers/AdrenoMetal`（`GuangYiDing/AdrenoMetal` `opd2515` 分支）按 `UniXNU` 文档构建 `NativeAdrenoMetal`；`BlueTool` 源码与 entitlements 位于 `board/opd2515/tools/{BlueTool.c,BlueTool.entitlements.plist}`；预编译着色器清单位于 `board/opd2515/configs/NativeAdrenoMetal.primelist`。
- `opd2515-owner-trust-gpu.bundle`：基于 Apple `26C5035r` IPSW 原厂 trustcache 与本地自建插件签名生成（参见 `work/UniXNU/scripts/make-owner-trust-bundle.py`）。
- `data-306g.dbr`（或自定义容量 `96`/`128` GiB 种子）：通过 `work/UniXNU/scripts/make-data-seed.py`、`board/opd2515/scripts/make-opd2515-ram-data-seed.py` 与 `scripts/grow_data_seed.py` 基于本地 IPSW OS 卷生成。

### 第 5 步：编译、打包与四重门禁审计

```bash
# 仅跑宿主机同源单测（不需要 work/UniXNU 或固件，约数秒）
python3 scripts/preflight_audit.py --gate-c-only

# 完整编译内核 + payload + 打包 + 审计
bash scripts/build_and_audit.sh

# 如已编好，仅打包和审计（输出默认 out/opd2515-stage6b.img）
bash scripts/build_and_audit.sh --pack-and-audit-only
```

> 说明：公开克隆不含私有原厂 `.ko` 转储（`capture/`），`scripts/preflight_audit.py` 会自动跳过 `.ko` 汇编逐条比对（也可显式传 `--public`），仍完整执行 Gate A（栈帧/弱符号/ISV=1）、Gate B（源码契约 + Layer 1 不变量 + 编译期 `.pins` + 零静默审计）、Gate C（全部同源单测）与 Gate D（镜像大小与 SHA-256）。

编译通过后，纯内存临时启动测试：

```bash
fastboot boot out/opd2515-stage6b.img
```

---

## 四、编译随行应用与工具（`tools/tablet/`）

```bash
# 1. OPDTouchControl.app（液态玻璃控制中心 + 虚拟键盘 + 硬件监控）
bash tools/tablet/OPDTouchControl/build_and_install.sh

# 2. OPDUnlock（PIN & 九宫格锁屏插件；默认仅构建，加 --deploy 才推送）
bash tools/tablet/OPDUnlock/build_and_install.sh

# 3. OPDPenBridge（OPPO Pencil 3 桥接）
bash tools/tablet/OPDPenBridge/build_and_install.sh

# 4. opd-hw-check（CLI 硬件体检工具）
clang -arch arm64e -O2 tools/tablet/opd-hw-check.c -o out/opd-hw-check
```

> 签名提示：各 `build_and_install.sh` 会自动查找本机 `Developer ID Application` 或 `Apple Development` 证书，未找到时自动回退为 ad-hoc 签名（也可显式设置 `OPD_CODESIGN_ID="-"`）。

---

## 五、常见问题

- **Xcode 更新后 XNU 增量编译报 SDK 路径错误**：删除 `work/UniXNU/out/opd2515/.../tree/build/xnu/ios-obj` 缓存或重新运行 `(cd work/UniXNU && ./unixnu defconfig)`。
- **GBL 0 按键重启 Fork（可选）**：[GuangYiDing/gbl_root_canoe](https://github.com/GuangYiDing/gbl_root_canoe)（`opd2515` 分支，可通过 `bash scripts/setup_build.sh --with-gbl` 检出），基于 `SuperTurtleDev/gbl_root_canoe@74ed59f` 集成 `0x3d` 一键进 GBL Fastboot、`0x3e` 一次性切回原厂 Android 与链式启动 USB 恢复。
- **合规双槽 OTA 构建与发布（维护者与平板本机自编译）**：
  - **平板端一次性初始化免电脑构建工作区**：`sudo opd-updater init-builder --fw-dir /Users/macos/Library/Firmware`（或直接运行 `python3 scripts/ota_local_build.py init`），之后即可在平板 `OPDTouchControl → 系统更新` 直接一键拉取 `source_build` 源码包并在本机完成增量编译、纯 Python `XnuPrelink` 与 `p17` 双槽安全写入。
  - **维护者签发合规 GitHub Release OTA 清单**：
    - 纯开源 EFI + 随行套件模式：`python3 scripts/build_ota_manifest.py --mode oss-only --release v0.4.1 --unixnu-efi releases/efi/UniXNU.efi --darwinboot-efi releases/efi/DarwinBoot.efi --companion ... --out out/ota-oss`
    - 零电脑本机源码编译双槽模式：`python3 scripts/build_ota_manifest.py --mode source-build --release v0.4.1 --unixnu-efi releases/efi/UniXNU.efi --darwinboot-efi releases/efi/DarwinBoot.efi --companion ... --out out/ota-src`（自动校验并打包纯开源 `opd2515-<release>-src.tar.gz`，机械拒绝任何私有固件/闭源二进制）。
- **许可证与禁止再分发组合内核说明**：本仓库默认采用 `BSD-2-Clause-Patent`；`board/opd2515/package/qcom_iris/` 下源自 `UniXNU/QcomIris` / Linux kernel Iris 驱动的 25 个文件采用 `GPL-2.0-only`。由于本地构建生成的 `kernel.macho` / `boot.img` 同时包含用户本地提取的私有固件、Apple `26C5035r` 闭源 kext 与 `GPL-2.0-only` 组件，**本地构建产物仅供个人在自有设备上使用，严禁公开再分发**。详见根目录 `LICENSE`、`NOTICE`、`THIRD_PARTY_NOTICES.md` 与 `LICENSES/`。
