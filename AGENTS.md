# AGENTS.md — AI Agent 自动引导 OPPO Pad Mini (OPD2515) 启动原生 macOS 操作规范

> 本文件面向在本公开仓库中协助用户检查环境、引导启动或配置脱线双系统的所有 AI 编程助手（Claude Code / Codex / Cursor / Antigravity / T3 Code 等）。执行任何命令前，**必须**严格遵守以下安全红线与标准流程。

---

## 一、不可违背的安全红线（Hard Safety Redlines）

1. **绝不盲刷底层分区**：
   - **严禁**对 `boot_a`、`boot_b`、`abl_*`、`xbl_*`、`efisp`（`sde88`）、`persist`、`userdata` 执行 `fastboot flash`、`fastboot erase` 或 `fastboot format`。
   - 联机体验启动**只允许**使用纯内存临时启动：`fastboot boot out/opd2515-stage6b.img`（由用户按 `docs/BUILD_FROM_SOURCE.md` 本地源码构建，推荐通过 `bash scripts/boot_macos.sh` 或 `--image` 执行）。
2. **绝不向非适配机型强行引导**：
   - 本镜像**仅实机验证适配 OPPO Pad Mini（`OPD2515` / `OP6548L1`，高通 SM8845P `canoe`，12 GB / 512 GB，BOE XN254 8.8" OLED）**。
   - 体检若发现 `ro.product.model`/`ro.product.device` 非 `OPD2515`/`OP6548L1`，或 `fastboot getvar product` 非 `canoe`，**必须立即中止操作**并向用户预警，禁止强行继续。
3. **只支持 GBL Fastboot，严禁使用 Android 原厂 ABL Fastboot**：
   - 本项目**仅支持 GBL Fastboot**（`fastboot getvar product` 必须返回 `canoe`），**不支持** Android 原厂 ABL Fastboot。
   - **严禁**使用 `adb reboot bootloader` 或「电源键 + 音量下键」进入原厂 Fastboot。
   - 请按完整 4 步指导用户进入 GBL Fastboot：① 先关机；② **先按住「音量上键（Vol+）」不放，再按「电源键」开机**，看到黑底白字 **`Entering Boot Menu`** 立即松开按键等待 3 秒；③ 在 **`Boot Menu`** 中用音量键选中 **`Enter Fastboot`** 按电源键确认；④ 看到 **`FASTBOOT MODE`** 后连接 USB-C 数据线（若已在运行本版 macOS，可直接串口发 `reboot gbl` 或点 `OPDTouchControl.app` 底部「GBL Fastboot」0 按键直进）。
4. **改盘 / 部署脱线双系统前强制“只读体检 + 离线备份 + 用户二次确认”**：
   - 未经用户**明确文字批准**，绝不执行任何 `sgdisk` 分区调整、`mkfs.fat` 格式化或 `/mnt/vendor/persist/efisp/` 写入。
   - 任何写入前必须先完成 `backup-dualboot/` 全量只读备份（LUN0 主/备 GPT + `sde88` + `BOOTENTRIES.orig`）并核验 SHA-256。
   - 新建 `p17 unixnu_esp` 时，GPT 分区类型**必须为 `0700`（Microsoft Basic Data），严禁设为 `EF00`**（避免抢占 LUN4 原厂 `efisp`）。
5. **禁止 Fastboot 死等**：
   - 调用 `fastboot boot` 前，必须先运行 `bash scripts/check_prereqs.sh` 或短超时检查 `fastboot devices` + `fastboot getvar product`，设备未就绪时立即提示用户按键进入 GBL Fastboot，绝不卡死在 `< waiting for any device >`。

---

## 二、标准引导执行流程（按用户当前阶段选择）

### 模式 0：全新 OPPO Pad Mini 从零装机（0→1，首次必备）

> 务必明确告知用户：本仓库不分发预编译 `boot.img` / `kernel.macho` / 专有固件，全新装机需按 `docs/BUILD_FROM_SOURCE.md` 与 `docs/FIRST_TIME_INSTALL.md` 在 Apple Silicon Mac 上本地构建 `out/opd2515-stage6b.img` 并准备好 GBL、`p16 unixnu` 与 `16.395 GiB SHNGROOT v2` 根盘！

1. 先运行 `bash scripts/check_prereqs.sh` 只读判定设备缺少哪些环节（是否尚未解锁 BL / 未 Root / 未装 GBL、`p16 unixnu` 分区及容量、`SHNGROOT` 根盘、还是 `SHNGDATA` 首次初始化）。
   - 若设备仍未解锁 BL、未部署 GBL 或处于 ColorOS 17：引导用户先阅读并按 **[docs/UNLOCK_AND_ROOT_GUIDE.md](docs/UNLOCK_AND_ROOT_GUIDE.md)** 通过官方 ColorOS 助手降级至 `OPD2515_16.0.8.310(CN01)` 完成 GBL 部署、BL 真实解锁与 KernelSU 3.3.0 LKM 永久 Root（严禁盲目替用户执行底层 `abl`/`efisp` 写盘，必须由用户逐项核对槽位与 SHA-256）。
2. 严格按 [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md) 与 [docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md) 逐项补齐：
   - **构建并校验 `16.395 GiB` 根盘（纯宿主机操作，0 写盘）**：运行 `python3 scripts/build_shngroot.py --out ./shngroot-opd2515-26C5035r.img`（自动缓存解密后的 `OS` DMG 至 `.shngroot-cache/26C5035r/`），必须看到 6 项 `kernel.macho.vroot` SHA-256 全部通过；
   - **缩小 `userdata` / 建 `p16` / 写入 `SHNGROOT`**：任何涉及改写 GPT 或写入 `unixnu` 分区的操作，必须先完成 `backup-gpt-orig/` 主备 GPT 备份并向用户展示精确 LBA 与命令，**征得用户明确书面同意后**再执行；
   - **提取本机固件（纯只读）**：在原厂 Android Root ADB 下运行 `bash scripts/extract_vendor_fw.sh --for-build` 生成 `inputs/`（5 个构建期固件）与 `vendor-fw-out/{vpu40_1v.mbn,sensors_registry.bin}`（2 个运行期固件）；
   - **本地构建启动镜像**：依次运行 `bash scripts/setup_build.sh` → `(cd work/UniXNU && ./unixnu defconfig opd2515_macos_defconfig && ./unixnu fetch)` → `python3 scripts/prepare_runtime_inputs.py build-data-seed --gib <306|128|96>` → `python3 scripts/prepare_runtime_inputs.py build-gpu-and-trust --build-plugin` → `python3 scripts/prepare_runtime_inputs.py check` → `bash scripts/build_and_audit.sh` 生成 `out/opd2515-stage6b.img`；
   - **首次初始化持久化 `SHNGDATA`**：设备进入 GBL Fastboot 后，确认用户知晓将初始化 `p16` 中段 Data 卷，再执行**仅此一次** `bash scripts/boot_macos.sh --init-data`；进入桌面后部署外置固件到 `/Users/macos/Library/Firmware/` 以及开源随行套件（`OPDTouchControl.app`、`OPDCamera-kit`、`OPDUnlock`、`opd-colorspace`）。

### 模式 A：已完成装机后的日常零写盘纯内存启动（零风险）

1. **只读前置条件体检**：
   ```bash
   bash scripts/check_prereqs.sh
   ```
   - 若缺少 `zstd` 或 `fastboot`，引导用户安装（macOS: `brew install zstd android-platform-tools`；Ubuntu/Debian: `sudo apt install zstd android-tools-fastboot`）。
   - 若尚未本地构建启动镜像，请引导用户先按 `docs/BUILD_FROM_SOURCE.md` 运行 `setup_build.sh` + `extract_vendor_fw.sh --for-build` + `build_and_audit.sh` 生成 `out/opd2515-stage6b.img`（本仓库不分发预编译 `boot.img`）；若已有本地构建镜像，可执行 `bash scripts/boot_macos.sh --dry-run` 校验，同时清晰指导用户分步进入 GBL Fastboot：**① 关机；② 先按住「音量上键（Vol+）」再按「电源键」开机，看到 `Entering Boot Menu` 立刻松手等 3 秒；③ 音量键选中 `Enter Fastboot` 按电源键确认；④ 屏幕显示 `FASTBOOT MODE` 后插上 USB-C 线**（严禁使用 `adb reboot bootloader` 进入原厂 Android Fastboot）。
2. **确认就绪并纯内存启动**：
   - 用户确认进入 GBL Fastboot 后，再次运行 `bash scripts/check_prereqs.sh` 确认 `Fastboot product = canoe` 且 `FAIL: 0`。
   - 执行：
     ```bash
     bash scripts/boot_macos.sh
     ```
3. **可选：实时观测启动日志与验收健康态**：
   - 引导发出后，可运行 `python3 scripts/usb_console.py` 观察串口输出，待控制台就绪后发送只读命令 `sys snap`，核验 `smmu_err=0` 与桌面点亮。
4. **引导安装随行 iPadOS 交互套件（首次体验推荐）**：
   - 告知用户镜像初始账户名与密码均为 **`macos`**（用户名 `macos`，密码 `macos`，同时适用于首次 SSH/`sudo`，建议进入桌面后修改）。
   - 提示用户按 [docs/BOOT_GUIDE.md](docs/BOOT_GUIDE.md) 将 `releases/companion/OPDTouchControl.app.tar.zst`（液态玻璃控制中心 + 类 iPadOS 虚拟键盘 + 自动旋屏）与 `OPDUnlock-kit.tar.zst`（大按钮 PIN & 九宫格锁屏）部署到平板。

### 模式 B：脱离电脑线无损双系统部署（仅在用户明确要求时执行）

1. 完整通读 [docs/DUALBOOT_GUIDE.md](docs/DUALBOOT_GUIDE.md) 与 [docs/FAQ_AND_RECOVERY.md](docs/FAQ_AND_RECOVERY.md)。
2. 运行 `bash scripts/check_prereqs.sh` 核验当前设备为 `OPD2515`、已解锁、具备 Root 且 `p16 unixnu` 已就绪。
3. 执行只读备份（导出 `sda-gpt-primary.bin`、`sda-gpt-backup.bin`、`efisp-sde88.bin`、`BOOTENTRIES.orig` 并校验 SHA-256），同时运行 `python3 scripts/extract_esp_kit.py out/opd2515-stage6b.img --out esp-stage` 在本地准备好双内核 ESP 文件树。
4. **向用户展示精确分区规划与 1 分钟回滚方案，获得用户明确同意后**，再按 `docs/DUALBOOT_GUIDE.md` 创建 `0700` FAT32 `p17 unixnu_esp`、拷贝 `/EFI/`、追加 `/mnt/vendor/persist/efisp/BOOTENTRIES` 并验证重启。

### 模式 C：存量用户从旧版（`v0.1.0`–`v0.4.0`）安全升级至最新版（100% 保留数据）

1. **严禁使用 `--init-data`**：新版 `kernel.macho.vroot` 与 `scratch-data.img` 与所有旧版完全兼容，**绝不能**在升级时执行 `boot_macos.sh --init-data`（会清空 `SHNGDATA`）。若用户此前已 `git clone` 过老历史仓库，先执行 `git fetch origin && git reset --hard origin/main` 对齐合规清理后的主分支。
2. 完整通读 [docs/UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md)，按用户条件选择三条无损路线之一：
   - **路线 1（Mac 宿主机 3 分钟极速重编）**：先整分区备份 `p17 unixnu_esp`（512 MiB）与 `unixnu.toml`，运行 `python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-img esp-backup/unixnu_esp-backup.img` 3 秒导入用户现有的 `.gpuaddon`/`.trustcache`/`scratch-data.img`（自动适配 512 GB/256 GB，免编 Mesa/Rust），再运行 `bash scripts/build_and_audit.sh` 生成 `out/opd2515-stage6b.img`；随后可拖入平板 `OPDTouchControl → 系统更新` 或用 `scripts/prepare_esp_upgrade.py --slot next --existing-toml ... --set-ui-scale 4 --enable-boot-guard` 写入 `next` 槽位（从 `v0.3.2` 及更早跨版时同步更新 `UniXNU.efi` 与 `DarwinBoot.efi`，写入与升格 `stable` 前均须征得用户明确确认）。
   - **路线 2（免外接电脑 · 平板本机增量编译双槽 OTA）**：更新开源 `OPDTouchControl.app`（内置 `opd-updater v2.0`）→ 在平板终端执行一次 `sudo opd-updater init-builder --fw-dir /Users/macos/Library/Firmware` → 直接在 **「OPPO Pad 控制中心 → 系统更新」** 一键拉取 `source_build` 源码包并在平板 8 核 Oryon 本机完成增量编译与 `BootGuard` 双槽试飞。
   - **路线 3（3 秒仅更新开源套件与 EFI）**：不重编内核，仅更新 `releases/companion/OPDTouchControl.app.tar.zst`（立享 K1–K5 虚拟键盘极速响应修复与 `opd-updater v2.0`）及其他开源随行套件。
3. 最后运行 `~/bin/opd-hw-check --doctor` 确认 `HEALTHY`。

---

## 三、异常排障与安全退路

- **镜像校验失败**：严禁启动受损镜像，提示重新 `git pull` 或检查网络下载完整性。
- **进入桌面后锁屏异常**：通过 USB-C `en1` IPv6 SSH 或 Wi-Fi SSH 运行 `OPDUnlock` 包内的 `sudo bash restore_authdb.sh` 1 秒恢复原生登录界面。
- **卡死或黑屏无响应**：优先串口输入 `reboot gbl`（或 SSH 执行 `sysctl -w kern.opd2515_reboot_gbl=1`）；若均无响应，请用户长按 **电源键 10 秒** 强制重启即可回到原厂 Android 或重新进入 GBL Fastboot。
