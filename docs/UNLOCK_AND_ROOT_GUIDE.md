# OPPO Pad Mini (OPD2515) 降级、部署 GBL、解锁 BL 与永久 KernelSU Root 完整教程

> **为什么需要看这份教程？**  
> 本项目实机基准固件 **`OPD2515_16.0.8.310(CN01)`** 同时是 **OPPO 官方 ColorOS 助手支持直接降级回退的版本**。我们的实机正是从高版本 ColorOS 17（`17.0.1.201`）通过官方 ColorOS 助手降级到 `16.0.8.310(CN01)`，再依次完成 **临时提权 → 12 分区备份 → 部署 GBL → 真实解锁 Bootloader → 刷入 KernelSU 3.3.0 LKM 永久 Root**，最终为后续部署原生 macOS 27.3 铺平底层环境。
>
> **上游开源与工具参考**（本教程不直接托管第三方专有二进制文件，请按官方/上游仓库获取并逐项核对下表 SHA-256）：
> - 上游研究与材料指南：[ByteJuno/OPPO-Pad-Mini-Root-Research](https://github.com/ByteJuno/OPPO-Pad-Mini-Root-Research)
> - GBL / SuperFb 源码：[ditvelo/gbl_root_canoe](https://github.com/ditvelo/gbl_root_canoe) / [superturtlee/gbl_root_canoe](https://github.com/superturtlee/gbl_root_canoe)
> - 提权模块构建器：[koaaN/x9u-preload-builder](https://github.com/koaaN/x9u-preload-builder)（固定提交 `18808341`）
> - 永久 Root 框架：[tiann/KernelSU](https://github.com/tiann/KernelSU)（实测 `v3.3.0` LKM）
> - 官方降级客户端：[ColorOS 助手](https://www.coloros.com/upgrade/rom/)

---

## 一、动手前必读（数据清空预警与三条红线）

> [!CAUTION]
> **本流程会清空平板数据两次，请务必提前完成全量个人数据备份！**
> 1. **第一次清空**：从 ColorOS 17 降级回 ColorOS 16（`16.0.8.310(CN01)`）会清除全部用户数据。
> 2. **第二次清空**：在 GBL `BL Tools` 中首次解锁 Bootloader 后，设备重启会自动进入官方 Recovery 要求格式化清除数据。
> 3. **特别提醒**：照片、微信/QQ 聊天记录、文档、模拟器存档，以及 **Microsoft Authenticator / Google Authenticator / Bitwarden 等双因素验证器（2FA/TOTP）** 必须提前导出或云同步；后文「12 分区备份」仅保存底层系统/引导分区，**不包含任何个人数据**。

### 为什么需要先降级到 `16.0.8.310(CN01)`？
- ColorOS 17（如 `17.0.1.201`）内核为 `6.12.69`，与当前 `CVE-2026-43499` 临时提权模块（`preload.so`）栈帧几何不兼容（无法直接提权）；
- 而官方可降级版本 **`OPD2515_16.0.8.310(CN01)`** 的内核为 **`6.12.58-android16-6-g7704a1ae279b-ab15213644-4k`**，与社区已验证的 `16.0.10.500` 为同一内核构建，提权模块 `preload_310.so` 与 `500` 版 SHA-256 逐字节一致，且全部 12 项底层固件 ARB 均为 `0`、兼容旧签名 ABL。
- 如果你的平板当前已经是 **`16.0.8.310(CN01)`** 或 **`16.0.10.500`**，可直接跳过「阶段 1」从「阶段 2」开始。

### 三条绝对红线（严禁触碰）
1. **绝不照抄任何教程里的槽位（`_a` / `_b`）**：每次降级或重启活动槽位都可能翻转，**一切写入必须以当前实测 `adb shell getprop ro.boot.slot_suffix` 结果为准**。
2. **绝不混用不同版本的 `ABL_normal.efi` 或混淆写入位置**：
   - `16.0.8.310` 必须使用 **310 专用版 `ABL_normal-310.efi`**（`770,048 B`），`16.0.10.500` 用 500 专用版（`774,144 B`），不可混用；
   - 旧签名完整 1 MiB `abl-original-signed.img` 写入活动槽 **`/dev/block/by-name/abl_<SLOT>`** 分区，而 `ABL_normal.efi` 放入 **`/mnt/vendor/persist/efisp/`** 目录，两者绝不能写反！
3. **在 GBL 菜单中严禁触碰 `Unlock Critical`、`Lock Device`、`Write DeviceInfo`、`ARB Tools`**（只需使用 `Normal Boot` 与 `BL Tools → Unlock Device`）。

### 硬件与宿主机准备
- 平板电量 **`> 30%`**，使用稳定数据线直连电脑主板 USB 口；
- 电脑安装新版 Android Platform-Tools（`adb` / `fastboot`）；
- Windows Git Bash 下执行涉及设备 `/data/...` 路径的 `adb` 命令请加 `MSYS_NO_PATHCONV=1`；PowerShell 下**切勿用 `>` 文本重定向保存二进制分区镜像**。

---

## 二、关键材料与 SHA-256 校验基准清单

所有文件按上游项目准备好后，写入设备前**务必逐一核对字节数与 SHA-256**：

| 文件 | 字节数 | SHA-256 | 用途说明 |
|---|---:|---|---|
| `preload_310.so`（与 500 版一致） | `89,840` | `8d7c1957b1485f351238cbb1b55afc5953e5d2285f523a85357966a78ae09fb6` | 310/500 临时提权模块（CVE-2026-43499） |
| `abl-original-signed.img` | `1,048,576` | `0210487cbc59bdcdb03bb2ee61d9d80fffad8f2ccf35bc7d28d7d9569ad59802` | 旧签名完整 ABL（写入活动槽 `abl_<SLOT>`） |
| `BDS.efi` | `290,816` | `d485e2de52ef7827fd6c5f6b1c56357da422f9a43f86e10b46a945bd17a4e49c` | GBL / SuperFb 菜单（写入裸分区 `efisp` 前部） |
| `ABL_normal-310.efi` | `770,048` | `ee8e89b0955e0d7958882c7e0ffdfe9bf39a8d49dd42d7613beece835d359d0c` | **310 专用** Normal Boot EFI（改名为 `ABL_normal.efi`） |
| `ABL_normal-500.efi` | `774,144` | `6fa5baed02ca05743491afe32e30470f1ec1afb0cca94fe1cd6dbd560242e503` | 500 专用 Normal Boot EFI（310 勿用） |
| `BOOTENTRIES`（两行最小版，LF） | `56` | `055b05099826d062e6bec3cfe0e8f1511d910ea407e35666516d51db7a27db70` | GBL 启动菜单配置 |
| `tools/BLTools.efi` | `28,672` | `daddd2bebcab33eb8ad53868b3cde0f75e2023fa3af175125ee8eb63a53178fa` | Bootloader 解锁工具 |
| `tools/RebootTools.efi` | `32,768` | `983f549a62b52c705f1b0e01eaaeb72c05d96184fd4c200ac3547d003244431a` | 重启菜单工具 |
| `tools/ArbTools.efi` | `28,672` | `04465d99fc80626ce4b3cc218077129dcef770cf441cc141ed523da41b5334b1` | 随菜单放入即可，**不要调用** |
| `tools/ENTRIES` | `93` | `0fea2a1630cef51000e9a5523f3bb859e7f062b63e51a0033077b89bb37872f3` | Android Tools 子菜单配置 |
| `KernelSU-v3.3.0.apk` | `10,777,987` | `c197060ecb89702e7d54a4c95e29cf5e8d97369bbbb436979ab7fd6bcde7b077` | KSU 管理器（须与 LKM 模块同版本） |
| `ksuinit-aarch64` | `607,360` | `b49fff3252cdcd14bf80472becbd96c4f17028a632b364e8d455d335b94f1345` | KSU init（v3.3.0） |
| `lkm-aarch64-android16-6.12_kernelsu.ko` | `386,624` | `877286f81d500c4ec546c96e9718c186b7379573c97ba5d5a35dd9a91465d076` | KSU LKM 内核模块（v3.3.0） |

> `BOOTENTRIES`（56 字节，LF 换行）标准内容：
> ```text
> Normal Boot:ABL_normal.efi
> %Android Tools:tools\ENTRIES
> ```

---

## 三、阶段 1：使用官方 ColorOS 助手降级到 `16.0.8.310(CN01)`

> 若平板当前已是 `16.0.8.310(CN01)` 或 `16.0.10.500`，请直接跳到「阶段 2」。

实测最稳妥的方式是直接通过 OPPO 官方 **ColorOS 助手** 一键大版本降级（无需手动折腾易报结构校验错的售后本地包）：

1. 在电脑访问 ColorOS 官网下载并安装 **[ColorOS 助手](https://www.coloros.com/upgrade/rom/)**。
2. 在平板开启 USB 调试并连接电脑，打开 ColorOS 助手 → **更新版本 → 降级设备**。
3. 核对助手识别出的降级包大小（`16.0.8.310` 约 **`8.65 GB`** / `9,288,049,464` 字节），点击「开始」→ 选择「直接降级」（前提是已完整备份数据）→ 按屏幕提示在平板完成降级。
4. **避坑提醒**：ColorOS 助手内置旧版 `adb (29.0.6)`，会与新版 Platform-Tools 争抢 `5037` 端口。**使用助手期间不要运行自己的 `adb` 命令**；降级完成后彻底退出 ColorOS 助手，再运行 `adb kill-server` 重新连接。

### 降级后必做验收

降级完成走完开机向导后，重新在「设置 → 关于本机 → 连点版本号 7 次 → 其他设置 → 开发者选项」打开 **USB 调试** 并授权电脑，执行：

```bash
adb devices -l
adb shell "getprop ro.build.display.id; getprop ro.boot.slot_suffix; getprop ro.boot.verifiedbootstate; uname -r"
```

**必须同时满足以下条件才可继续：**
- 系统版本：`OPD2515_16.0.8.310(CN01)`
- 内核版本：`6.12.58-android16-6-g7704a1ae279b-ab15213644-4k`
- **记下当前活动槽位**：记住 `ro.boot.slot_suffix` 的输出（`_a` 或 `_b`），下文 `<SLOT>` 一律替换为实际字母 `a` 或 `b`。

---

## 四、阶段 2：获取临时 Root（仅用于备份 12 分区与部署 GBL）

1. 推送 `preload_310.so` 并校验设备端 SHA-256：
   ```bash
   adb push preload_310.so /data/local/tmp/preload.so
   adb shell "sha256sum /data/local/tmp/preload.so"
   # 期望：8d7c1957b1485f351238cbb1b55afc5953e5d2285f523a85357966a78ae09fb6
   ```
2. **关键前置状态**：按一下电源键让平板处于 **息屏 + 锁屏** 状态（静置数秒，切勿点亮屏幕）。
3. 触发临时提权并验证：
   ```bash
   adb shell "LD_PRELOAD=/data/local/tmp/preload.so /system/bin/true"
   adb shell "/data/local/tmp/su -c id"
   ```
   - 必须返回 `uid=0(root) gid=0(root)` 才能继续；
   - 若首次未成功或触发系统重启，等待开机后再次息屏锁屏重试；若持续拿不到 `uid=0`，立即停止并复核内核版本。

> [!WARNING]
> **核心避坑提醒（临时提权运行态副作用）**：
> - 运行 `preload.so` 后会改写内核运行态 `/proc/sys/kernel/random/boot_id`，导致它与开机时创建的 `/dev/ashmem<boot_id>` 不一致。
> - 因此在**下一次重启前，平板上所有新拉起的应用、系统设置和 `adb install` 安装弹窗都会因为无法打开 ashmem 而闪退或卡死**！
> - **切勿在此状态下安装 APK 或修改系统设置**；完成阶段 3 的底层备份与 GBL 写入后直接重启即可 100% 恢复正常。

---

## 五、阶段 3：全量备份 12 个关键分区 + 部署 GBL 启动链

### 3.1 备份 12 个底层分区（二进制安全 + 双向 SHA-256 核对）

这是唯一的底层救砖回滚依据，**绝不可跳过**：

```bash
# 1. 设备端导出 12 个关键分区并打印设备端 SHA-256
adb shell "/data/local/tmp/su -c 'mkdir -p /data/local/tmp/bk && for p in boot_a boot_b init_boot_a init_boot_b abl_a abl_b vbmeta_a vbmeta_b xbl_config_a xbl_config_b efisp persist; do dd if=/dev/block/by-name/\$p of=/data/local/tmp/bk/\$p.img bs=1M 2>/dev/null; done && sha256sum /data/local/tmp/bk/*.img'"

# 2. 拉取至电脑（禁止用 PowerShell 重定向）
mkdir -p backup/live-310
adb pull /data/local/tmp/bk/. backup/live-310/

# 3. 电脑端复算 SHA-256 并与设备端逐一核对一致
shasum -a 256 backup/live-310/*.img
```

确认 12 个文件尺寸和 SHA-256 与设备端完全吻合后，清理设备端临时目录：
```bash
adb shell "/data/local/tmp/su -c 'rm -rf /data/local/tmp/bk'"
```

### 3.2 按顺序部署 GBL 启动链（先可逆目录 → 再 `efisp` → 最后 `abl_<SLOT>`）

| 目标位置 | 写入文件 | 注意事项 |
|---|---|---|
| `/mnt/vendor/persist/efisp/`（目录） | `ABL_normal-310.efi`（改名为 `ABL_normal.efi`）、`BOOTENTRIES`、`tools/` 4 文件 | ext4 目录，可逆 |
| `/dev/block/by-name/efisp`（裸分区前部） | `BDS.efi`（`290,816 B` = `71 × 4096`） | **必须带 `conv=notrunc`**，保留分区后部原始内容 |
| `/dev/block/by-name/abl_<SLOT>`（活动槽） | `abl-original-signed.img`（完整 `1,048,576 B`） | **写入前再次确认实际 `<SLOT>`（`a` 或 `b`）** |

```bash
# 1. 推送全部 GBL 材料并核对 SHA-256
adb shell "mkdir -p /data/local/tmp/gbl/tools"
adb push abl-original-signed.img /data/local/tmp/gbl/abl-original.img
adb push BDS.efi                 /data/local/tmp/gbl/BDS.efi
adb push ABL_normal-310.efi      /data/local/tmp/gbl/ABL_normal.efi
adb push BOOTENTRIES             /data/local/tmp/gbl/BOOTENTRIES
adb push tools/ArbTools.efi      /data/local/tmp/gbl/tools/ArbTools.efi
adb push tools/BLTools.efi       /data/local/tmp/gbl/tools/BLTools.efi
adb push tools/ENTRIES           /data/local/tmp/gbl/tools/ENTRIES
adb push tools/RebootTools.efi   /data/local/tmp/gbl/tools/RebootTools.efi

adb shell "cd /data/local/tmp/gbl && sha256sum abl-original.img BDS.efi ABL_normal.efi BOOTENTRIES tools/*"

# 2. 部署 /mnt/vendor/persist/efisp/ 目录并校验
adb shell "/data/local/tmp/su -c 'mkdir -p /mnt/vendor/persist/efisp/tools && cp /data/local/tmp/gbl/ABL_normal.efi /mnt/vendor/persist/efisp/ABL_normal.efi && cp /data/local/tmp/gbl/BOOTENTRIES /mnt/vendor/persist/efisp/BOOTENTRIES && cp /data/local/tmp/gbl/tools/* /mnt/vendor/persist/efisp/tools/ && sync && cd /mnt/vendor/persist/efisp && sha256sum ABL_normal.efi BOOTENTRIES tools/*'"

# 3. 写入 BDS.efi 至 efisp 裸分区前 71 个 4096 B 块并回读校验
adb shell "/data/local/tmp/su -c 'dd if=/data/local/tmp/gbl/BDS.efi of=/dev/block/by-name/efisp bs=4096 count=71 conv=notrunc && sync && dd if=/dev/block/by-name/efisp bs=4096 count=71 2>/dev/null | sha256sum'"
# 期望回读：d485e2de52ef7827fd6c5f6b1c56357da422f9a43f86e10b46a945bd17a4e49c

# 4. 再次确认当前活动槽位，写入旧签名 ABL 到 abl_<SLOT> 并回读（替换 <SLOT> 为 a 或 b）
adb shell "getprop ro.boot.slot_suffix"
adb shell "/data/local/tmp/su -c 'dd if=/data/local/tmp/gbl/abl-original.img of=/dev/block/by-name/abl_<SLOT> bs=4096 conv=notrunc && sync && dd if=/dev/block/by-name/abl_<SLOT> bs=1M 2>/dev/null | sha256sum'"
# 期望回读：0210487cbc59bdcdb03bb2ee61d9d80fffad8f2ccf35bc7d28d7d9569ad59802

# 5. 清理设备端暂存文件
adb shell "/data/local/tmp/su -c 'rm -rf /data/local/tmp/gbl'"
```

---

## 六、阶段 4：验证 GBL Normal Boot 并真实解锁 Bootloader

### 4.1 先验证 Normal Boot（切勿跳过）
1. **先按住平板「音量上键（Vol+）」不松**，同时电脑执行 `adb reboot`。
2. 看到黑底白字 **`Entering Boot Menu`** 后立即松手等约 3 秒进入 **GBL Boot Menu**。
   - 若因按住过久误进官方 Fastboot，说明旧签名 ABL 已正常生效——**不要改槽、不要清数据**，直接 `fastboot reboot` 即可。
3. 在 GBL 菜单先选 **`Normal Boot`**（音量键移动、电源键确认），确认 `16.0.8.310` 正常开机且槽位不变。

### 4.2 在 `BL Tools` 中执行真实解锁 Bootloader
1. 再次 **按住音量上键 + 重启** 进入 GBL 菜单。
2. 依次选择 **`Android Tools` → `BL Tools`**。
3. 选中 **`Unlock Device`** → 按电源键进入二次确认 → 再按 **电源键确认执行**（音量键取消）。
   - **再次警告：切勿触碰 `Unlock Critical`、`Lock Device`、`Write DeviceInfo` 或 `ARB Tools`！**
4. 屏幕显示 `Done. Reboot for the change to take effect.` 后重启；设备将**自动进入官方 Recovery 强制清除数据**——按提示选择 **「清除数据」→ 确认 →「重启」**（若停在 GBL 菜单选 `Normal Boot`）。

### 4.3 验收 Bootloader 已解锁
走完开机向导并重新开启 USB 调试，执行：
```bash
adb shell "getprop ro.boot.verifiedbootstate; getprop ro.boot.vbmeta.device_state; getprop ro.boot.flash.locked; getprop ro.boot.slot_suffix; getprop ro.build.display.id"
```
**必须看到**：`orange` / `unlocked` / `0` / 原槽位 / `OPD2515_16.0.8.310(CN01)`。

---

## 七、阶段 5 & 6：修补原厂 `init_boot` 刷入永久 KernelSU 3.3.0 LKM Root

### 5.1 在电脑上修补备份出的原厂 `init_boot_<SLOT>.img`

> **只修补原厂 `init_boot`**（大小 `8,388,608` 字节），**不要替换 `boot` 内核**；输入直接取自阶段 3.1 备份出的 `backup/live-310/init_boot_<SLOT>.img`。

```bash
mkdir -p ksu-output
# macOS / Linux / Windows 使用对应平台的 KernelSU v3.3.0 ksud（--boot 是参数名，传入的是 init_boot）
./ksud boot-patch \
  --boot ./backup/live-310/init_boot_<SLOT>.img \
  --module ./lkm-aarch64-android16-6.12_kernelsu.ko \
  --init ./ksuinit-aarch64 \
  --kmi android16-6.12 --arch aarch64 \
  --out ./ksu-output --out-name kernelsu_patched-init_boot.img
```

确认输出文件仍为 `8,388,608` 字节并记录 SHA-256。

### 5.2 刷入修补后的 `init_boot` 到当前活动槽（推荐路线 A）

此时 Bootloader 已真实解锁，优先通过 Fastboot 干净刷入：
1. 进入 GBL 菜单 → `Enter Fastboot`（或 `Android Tools → Reboot Tools → Reboot to Bootloader`）。
2. 确认连接后只刷入当前活动槽 `init_boot_<SLOT>`（将 `<SLOT>` 替换为 `a` 或 `b`）：
   ```bash
   fastboot devices
   fastboot flash init_boot_<SLOT> ksu-output/kernelsu_patched-init_boot.img
   fastboot reboot
   ```
   *(若不便走 Fastboot，也可用阶段 2 的 `preload_310.so` 临时提权把修补镜像 `dd` 写入 `/dev/block/by-name/init_boot_<SLOT>` 并回读 SHA-256 一致后**立刻 `adb reboot` 重启**——切记重启前绝对不要执行 `adb install`！)*

### 5.3 安装同版 KernelSU 管理器并最终验收

1. 等平板完全正常开机并解锁桌面后，安装同版管理器：
   ```bash
   adb install -r KernelSU-v3.3.0.apk
   ```
2. 打开 **KernelSU** App，核对状态显示：**工作中（LKM）**、SELinux **强制执行（Enforcing）**。
3. 切到底部 **「超级用户」** → 右上角勾选 **「显示系统应用」** → 打开 **Shell (`com.android.shell`)** 授权开关。
4. 命令行全量验收：
   ```bash
   adb shell "su -c 'id; getenforce; getprop ro.build.display.id; getprop ro.boot.slot_suffix; uname -r; /data/adb/ksud -V; grep ^kernelsu /proc/modules'"
   ```
   确认返回 `uid=0(root) ... context=u:r:ksu:s0`、`Enforcing`、`ksud 3.3.0`，且**普通重启一次（不运行任何 `preload.so`）后依然保持 Root**！
5. **务必立即关闭系统自动更新**：进入「设置 → 系统更新 → 右上角设置」，关闭自动下载与夜间自动安装，避免后台 OTA 覆写 `init_boot` 与 `abl`（如需日后升级 ColorOS，请勿直接点系统 OTA「立即重启」，应参考上游 `ByteJuno/OPPO-Pad-Mini-Root-Research` 的本地全量包+目标槽修补流程）。

---

## 八、下一步：进入原生 macOS 27.3 安装流程

至此你的 OPPO Pad Mini 已同时具备 **Unlocked Bootloader + GBL/SuperFb (`product=canoe`) + KernelSU 永久 Root + `OPD2515_16.0.8.310(CN01)` 实机基线**！请回到 **[docs/FIRST_TIME_INSTALL.md](FIRST_TIME_INSTALL.md)** 从 **第 3 步（备份 GPT、划出 `328 GiB p16 unixnu` 与构建 `16.395 GiB SHNGROOT v2`）** 继续。
