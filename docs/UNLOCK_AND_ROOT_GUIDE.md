# OPPO Pad Mini (OPD2515) 降级、部署 GBL、解锁 BL 与永久 KernelSU Root 完整教程

> **为什么需要看这份教程？**  
> 本项目实机基准固件为 **`OPD2515_16.0.8.310(CN01)`**。我们的实机最初从 ColorOS 17（`17.0.1.201`）通过官方 ColorOS 助手降级到 `16.0.8.310(CN01)`，再依次完成 **临时提权 → 12 分区备份 → 部署 GBL → 真实解锁 Bootloader → 刷入 KernelSU 3.3.0 LKM 永久 Root**，最终为后续部署原生 macOS 27.3 铺平底层环境。
>
> **官方降级通道现状提醒**：ColorOS 助手降级列表由 OPPO 服务端动态控制。社区近期实测反馈，助手 `V1.4.42` 在部分 ColorOS 17 版本（如 `17.0.0.104(CN01)`）查询 `/downgrade/query-v3` 时仅返回 `code:200` 且无 `downgradeVoList`（日志 `PackageInfo state:6`），官方通道可能已收紧或关闭；操作前请先按文末 Q1/Q2 核验本机现状。
>
> **上游开源与工具参考**（本教程不托管、不链接第三方专有固件镜像或非官方闭源工具，请仅从官方/上游仓库获取并逐项核对下表 SHA-256）：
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

## 三、阶段 1：降级到 `16.0.8.310(CN01)`（官方 ColorOS 助手与现状说明）

> 若平板当前已是 `16.0.8.310(CN01)` 或 `16.0.10.500`，请直接跳到「阶段 2」。

> [!WARNING]
> **官方降级通道现状与合规边界说明**
> - **服务端策略变动**：社区近期实测 `ColorOS 助手 V1.4.42` 在部分 ColorOS 17 版本（如 `17.0.0.104(CN01)`，内核 `6.12.69`）请求 `/downgrade/query-v3` 时，服务端仅返回 `code:200` 且无 `downgradeVoList`（日志显示 `PackageInfo state:6`），多次重连或重启仍无法下发 `16.0.8.310`；且未 Root 时平板系统更新页本地安装降级包亦会提示「安装失败」。
> - **合规与安全边界**：本仓库文档**不提供**第三方网盘/非官方 ROM 镜像链接，也**不提供**第三方闭源 Root 工具箱或绕过官方降级校验的操作步骤。
> - **社区实测交流（独立 UGC，非官方背书）**：如你的设备已无法通过官方 ColorOS 助手获取降级包，可在仓库 **[GitHub Discussions #38（各 ColorOS 版本降级至 16.0.8.310 实测状态汇总）](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/discussions/38)** 中查看由社区用户自行分享的实测反馈。此类回复完全由社区成员独立发布，**未经本仓库维护者审计或背书，涉及非官方工具、闭源应用授 Root 或未在 OPD2515 验证的内核操作风险请务必自行评估**。

若你所在版本仍可通过 OPPO 官方 **ColorOS 助手** 检测到降级包，推荐优先走官方客户端一键大版本降级：

1. 在电脑访问 ColorOS 官网下载并安装 **[ColorOS 助手](https://www.coloros.com/upgrade/rom/)**。
2. 在平板开启 USB 调试并连接电脑，打开 ColorOS 助手 → **更新版本 → 降级设备**。
3. 核对助手识别出的降级包大小（`16.0.8.310` 约 **`8.65 GB`** / `9,288,049,464` 字节），点击「开始」→ 选择「直接降级」（前提是已完整备份数据）→ 按屏幕提示在平板完成降级。
4. **避坑提醒**：ColorOS 助手内置旧版 `adb (29.0.6)`，会与新版 Platform-Tools 争抢 `5037` 端口。**使用助手期间不要运行自己的 `adb` 命令**；降级完成后彻底退出 ColorOS 助手，再运行 `adb kill-server` 重新连接。
   - 如遇到 **ColorOS 助手提示无可用降级包、不支持降级，或需要提取官方降级包 CDN 直链 / 日志排查**，请先查阅文末 **[九、常见问答（Q&A）](#九常见问答qa)**。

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

至此你的 OPPO Pad Mini 已同时具备 **Unlocked Bootloader + GBL/SuperFb (`product=canoe`) + KernelSU 永久 Root + `OPD2515_16.0.8.310(CN01)` 实机基线**！请回到 **[docs/FIRST_TIME_INSTALL.md](FIRST_TIME_INSTALL.md)** 从 **第 2 步（备份 GPT、划出 `p16 unixnu` 与构建 `16.395 GiB SHNGROOT v2`）** 继续。

---

## 九、常见问答（Q&A）

### Q1：为什么 ColorOS 官方助手提示「不支持降级」或「未检测到可用降级包」？

根据对官方 `ColorOS 助手`（`ColorOSAssistSetupV1.4.42.exe`）客户端逻辑的实证排查，常见拦截原因有 4 类：

1. **客户端硬限制：仅允许降级到「相邻 Android 大版本」**
   - ColorOS 助手内置了硬性过滤规则：`only allow downgrade to adjacent Android version`（仅当 `降级包 Android 版本 == 当前 Android 版本 - 1` 时才展示降级包）。
   - 因此，**从 ColorOS 17（Android 17）可以退回 ColorOS 16（`16.0.8.310`，Android 16）**；但如果你的平板当前**已经是 ColorOS 16 的更高小版本**（同属 Android 16），助手客户端会直接过滤掉 `16.0.8.310` 并提示无可用降级包。
   - **安全警告**：切勿为了降级而盲目升级到未经社区确认 ARB（防回滚）状态的新版 ColorOS 17！已知 `17.0.1.201` 实机验证 ARB=0 且可顺利退回 `16.0.8.310`；更高安全补丁版本请先确认社区 ARB 实测结果再操作。
2. **ADB `5037` 端口冲突导致未读到设备信息 / SN**
   - ColorOS 助手自带旧版 `adb.exe`，如果电脑后台还开着其他 `adb`、Android Studio 或手机助手，会导致 `deviceId` / `SN` 获取为空并报不支持降级。
   - **处理**：彻底关闭其他工具，先在终端运行 `adb kill-server`，重新打开 ColorOS 助手并确认平板已开启「USB 调试」且同意授权。
3. **机型 / 区域不匹配**
   - 官方中国区降级接口（`https://downgrade.coloros.com/downgrade/query-v3`）按机型（`OPD2515` 标配版 vs `OPD2516` 柔光版）与区域（`CN` / `ro.build.oplus_nv_id=10010111`）动态匹配；非国行区域或不同硬件型号的下发策略可能不同。
4. **平台限制或官方服务端收紧 / 关闭降级下发**
   - ColorOS 助手目前仅提供 Windows 64 位客户端（无 macOS 版）。
   - **社区实测现状**：在 `OPD2515` ColorOS `17.0.0.104(CN01)`（内核 `6.12.69`）上使用 `ColorOS 助手 V1.4.42` 多次查询 `/downgrade/query-v3`，服务端仅返回 `code:200` 且无 `downgradeVoList`（日志 `PackageInfo state:6`），官方可能已针对部分或全部版本关闭 `16.0.8.310` 在线降级下发；同时，未 Root 状态下在平板本地直接安装 `.zip`/`.ozip` 降级包也会报「安装失败」。
   - 如排除上述 1–3 点后仍确认官方通道无包，本教程不提供第三方网盘镜像或非官方绕过工具的直链与步骤；可前往仓库 **[GitHub Discussions #38](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/discussions/38)** 查看社区用户自行分享的机型状态反馈（由发帖用户独立负责，本仓库不作安全审计与背书）。

### Q2：如何排查 ColorOS 助手降级失败原因，或获取官方降级包 / 全量包 CDN 直链？

#### 方式 A：通过 ColorOS 助手本地明文日志排查并提取官方降级 CDN 直链（无需抓包）

ColorOS 助手默认开启明文运行日志，**无需抓包或绕过 HTTPS 证书校验**即可直接查看服务端真实返回与官方 CDN 直链：

1. **定位本地日志目录（Windows）**：
   ```text
   %APPDATA%\coloros-assist\logs\<YYYY-MM-DD>\
   ```
2. **快速自查与反馈所需的关键字段**（提交 Issue 排查时请先对 `deviceId`/`sn` 脱敏）：
   - 在日志中搜索 **`QueryDowngradePackage`** 与 **`OnGetDowngradePackageInfo`**：
     - 看到 `no candidate packages found (only allow downgrade to adjacent Android version)` → 命中 Q1 第 1 条（当前与目标同属 Android 16，被客户端过滤）；
     - 看到 `device id empty` / `no support downgrade FirstApiLevel` → 命中 Q1 第 2 条（ADB 连接或设备信息未正确读出）；
     - 看到 `[PackageManager::QueryDowngradePackage] resp =` 中 `downgradeVoList` 为空 → 服务端未对当前 `otaVersion` 下发回退包。
   - 在平板端同时记录当前只读版本信息：
     ```bash
     adb shell "getprop ro.product.model; getprop ro.build.display.id; getprop ro.build.version.ota; getprop ro.build.version.release; getprop ro.build.oplus_nv_id"
     ```
3. **提取官方降级包 CDN 直链与本地缓存包**：
   - 当助手成功查到降级包时，上述日志的 `resp` JSON（`downgradeVoList`）及 `[secure-download][register]` 记录中会直接打印官方 `*.allawnfs.com` 域名下的 **`downloadUrl`** 与 **`fileMd5`**（`OPD2515_16.0.8.310(CN01)` 对应 `OPD2515_11.A.32_0320_202606152300`，官方包体大小 **`9,288,049,464` 字节**）。
   - **注意**：部分 `allawnfs.com` 签发链接带有 30 分钟时效或需请求头鉴权（`strUserID`/`strGuid`/`strTs`），直接浏览器打开可能返回 `403`；若需保留离线包备份，可在 ColorOS 助手下载完成、尚未清理时直接从其配置目录（`WebDataDir`）拷贝已校验的 `.ozip`/`.zip` 包，并务必核对字节数与 MD5/SHA-256。

#### 方式 B：不经过 ColorOS 助手，走 OPlus 通用 OTA 接口查询官方 CDN 直链

如果你手头没有 Windows 电脑（无法运行 ColorOS 助手），或想直接查询 OPlus 官方 `component-ota` 接口获取全量包 CDN 直链，可使用开源查询工具：
- **常用开源工具**：`R0rt1z2/realme-ota`、`nirupha/oplus-ota`、`RemuruSama/OTA-Pulse`
- **`OPD2515` 实机查询真值参数**：
  - **机型（Model）**：`OPD2515`
  - **区域 NV ID（`ro.build.oplus_nv_id`）**：`10010111`
  - **地区标识（`ro.vendor.oplus.regionmark`）**：`CN`
  - **目标基线包客观校验锚点**（仅供参考核对，本仓库不托管也不链接非官方镜像）：
    - 显示版本：`OPD2515_16.0.8.310(CN01)`（Android 16，安全补丁 `2026-06-01`，内核 `6.12.58-android16-6-g7704a1ae279b-ab15213644-4k`）
    - OTA 版本号（`ro.build.version.ota`）：`OPD2515_11.A.32_0320_202606152300`
    - 原厂包文件名：`17382ffdf41a49d1a24518cc5a27f2ed.zip`
    - 精确字节数：**`9,288,049,464` 字节**（约 `8.65 GiB`，带 `wipe=1`，安装会清空全部数据）
    - 官方包 MD5 参考值：`2b47024d72064fad93fd5a2886a3b458`（注：MD5 仅作基础一致性核对；如从非官方渠道自备文件，建议结合社区多源交叉复核 SHA-256 与签名完整性）
- **局限说明**：
  - OPlus 通用 `component-ota` 接口通常**只签发当前线上最新 OTA 整包**；**历史旧版 / 跨大版本降级包**一般只通过官方降级专用接口 `https://downgrade.coloros.com/downgrade/query-v3` 下发（即方式 A），且可能随服务端策略随时下线。
  - 若需获取用户自备固件包或交流 ColorOS 17 实机降级现状，请仅在核验精确字节数（`9,288,049,464` B）与校验值后自行评估风险，本仓库不提供第三方网盘链接与非官方降级工具支持。
