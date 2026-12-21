# OPD2515 硬件架构与安全禁区速查（Hardware Reference）

> 本文件汇集 OPPO Pad Mini（`OPD2515` / `OP6548L1`，高通 SM8845P `canoe`）已实机验证的硬件物理地址、SMMU 禁区、重启原语与本地 `capture/` 目录布局约定。**不含任何专有固件、设备序列号或凭据**；所有驱动开发者与 AI 助手修改底层代码前必须先核对本页。

---

## 一、SMMU 禁区与核心硬件地址速查

| 子系统 | 关键地址 / 资源 | 状态与硬红线 |
|---|---|---|
| **SoC / 内存窗口** | SM8845P（`soc_id=727`，8-core Oryon），高位 RAM `0x9_8000_0000..0xB_0000_0000` | 低位保留区 `0xD4800000`（8 MiB UEFI UFS/DXE）与 `0xFC800000`（43 MiB `cont_splash_region`）必须留在 `owned_memory_outside_reserved` 中，**禁止**被 VM 回收 |
| **APPS SMMU** | `apps-smmu@15000000` | **严禁向 `S2CR[0]` 写入 `0x10000`（`TYPE=BYPASS`）**，高通 SMMU 会将其转为 FAULT 导致 SoC 立即复位 |
| **UFS 4.0 存储** | `CB0` + 高位 DDR 私有 `ownlist` + GIC SPI `265` | **严禁触碰 UEFI 遗留 `0xd48d9000` UTRL 区域**；UTRD 必须置 `DW0 bit 24 (UTP_REQ_DESC_INT_CMD)` 才会触发 `IS.UTRCS` 中断；写盘操作须遵循双系统分区护栏 |
| **DPU13 显示** | `CB3`（`1680×2520 @ 120 Hz`，BOE XN254 OLED） | 零拷贝直出 + `vsync-fixed=1` + OLED DCS `0x28/0x10` ↔ `0x11/0x29` 息屏唤醒；修改或卸载外屏/DPU 路径必须先停帧 + AXI drain 再清 CB3 PTE |
| **Adreno 829 GPU** | `gen80900` + GMU（`kgsl-smmu@3da0000`） | 17 档 DCVS（`195–1225 MHz`）+ `HFI FEATURE_CTRL(IFPC=9)` + `MINBW` 帧间 GX 断电；固件经 `board/opd2515/configs/gpu-firmware.pins` 校验 |
| **温控 / 调频 / 休眠** | TSENS-v2（`0x0c229000..f000`，49 路），SCMI `0x13` FC（`dom0 set=0x19980118 get=0x17610120`，`dom1 set=0x1a980118 get=0x17610128`），RPMh `MC0@0x50000`/`SH0@0x50004`，PSCI OSI `C4=0x04`/`CL5=0x1000054`，PMIC-GLINK `op=0x300 prop=5` | **严禁写 SCMI RX `0x17610000` 或 64-bit RMW**（触发 `900e` Crashdump）；**严禁在无完整 ICC 投票时向 `MC0/SH0` 写入低带宽（`<16.5 GB/s`）**（会导致 UFS/APFS 哈希不匹配）；新增深度休眠/激进调频特性首轮验证默认 OFF，先串口热开关验稳 |
| **Audio（ADSP/TFA9866/WCD9378）** | `CB7` | 严禁在 `coreaudiod` 持有活跃音频流时直接 `rproc audio stop`（卸载 CB7 会触发 ADSP DMA 冲突进入 Crashdump `05c6:900e`） |
| **Goodix GT9966 触控** | `CB79` + GENI SPI | 原生 `IOHIDDevice`，默认开机 `mode=touch`（`touchmode=1`）；自动化测试严禁擅自切为 `trackpad` 模式 |
| **WCN7750 SNOC Wi-Fi** | `CB78`，BAR `0x41e00000`（2 MiB），WPSS `qcom,smp2p-wpss` | **严禁发送 QMI `SOC_WAKE (0x004f)`**（致 WPSS 崩溃）；单 MAC 射频（`hwModes=1, DBS=0`）下多 VDEV 须在扫描期暂停并发 Mgmt TX 并由 Host 闭环处理 RX `ADDBA_REQ` + 丢弃 `REO_EXC` `reoErrCode == 11`；ODM BDF 经 `wifi-bdf.pins` 校验 |
| **WCN7750 Orne Bluetooth** | QUP2 SE6 `0x00898000`（SPI `0x136`/INTID 342），`GPIO24..27` + 共享 `GPIO18`，`bt_en` SPMI PPID `0x38a` | `0x2001`（`LE_Set_Event_Mask`）必须清零高 5 字节（`lefix_mask=0x27`），否则入站 BLE ACL 静默归零；HFP/mSBC 必须将 `0x0428` 转为 `0x043D` 并配置片上转码（`air=0x05 ↔ host=0x04 Linear PCM 32000 B/s`） |
| **USB-C 串口与 ECM 网卡** | CDC-ACM `/dev/cu.usbmodemOPD25151`（`115200 8N1`）+ ECM `en1`（IPv6 Link-Local） | `s6` 命令单 worker 执行，须串行等待响应；`en1` 保持 `IOBuiltin=false` + 独立 MAC，绝不污染默认路由 |
| **0 按键重启机制 / SPMI v8** | SPMI v8（`core=0x0c400000`，`map=0x0c403000`，`own=0x0c42a000`，`obs=0x0c4c0000`，`chn=0x0c900000`，`EE=0`），`PPID=0x071`（`PMK8550 sdam@7100`：`reg 0x44` size=`0x04`，`reg 0x48` bits `[7:1]`），PSCI `SYSTEM_RESET (0x84000009)` | `0x04`（`0x02<<1`）只进原厂 **ABL Fastboot**（**严禁使用 `adb reboot bootloader`**）；`0x7a`（`reason=0x3d`）一次性 0 按键直进 **GBL Fastboot**（`product=canoe`）；`0x7c`（`reason=0x3e`）一次性 0 按键切回原厂 Android 且保留 BDS 默认项 |

---

## 二、串口与内核控制原语速查

### 1. USB-C 串口复位与体检命令
```bash
python3 scripts/usb_console.py --send 'reboot status'   # 纯只读检查 SPMI v8 sdam@7144/7148 与 PSCI
python3 scripts/usb_console.py --send 'reboot gbl'      # 写 sdam@7148=0x7a (0x3d) -> 0 按键直进 GBL Fastboot
python3 scripts/usb_console.py --send 'reboot android'  # 写 sdam@7148=0x7c (0x3e) -> 0 按键单次切回原厂 Android
python3 scripts/usb_console.py --send 'reboot'          # 干净软断开 USB + PSCI 正常重启至 BDS 默认项
python3 scripts/usb_console.py --send 'sys snap'        # 原子系统健康快照（SMMU / 电池 / 温度 / uptime）
python3 scripts/usb_console.py --send 'sys health'      # 全系统 SMMU 错误总账（验收要求 smmu_err=0）
python3 scripts/usb_console.py --send 'sys id'          # 打印运行中内核 build_id 与启动介质
```

### 2. macOS SSH 内核热控 `sysctl`（无需 `sudo`）
```bash
sysctl kern.opd2515.build_info                 # 查询运行中内核版本号 / git SHA / 构建时间
sysctl -w kern.opd2515_usbcon_reconnect=1      # DWC3 软断开重连，原地恢复 /dev/cu.usbmodemOPD25151
sysctl -w kern.opd2515_reboot_gbl=1            # 0 按键一次性直进 GBL Fastboot (0x3d)
sysctl -w kern.opd2515_reboot_gbl=2            # 0 按键一次性单次切回原厂 Android (0x3e，保留 BDS 默认项)
sysctl -w kern.opd2515_reboot_gbl=3            # 普通 PSCI 复位至 BDS 默认项
```

---

## 三、本地 `capture/` 目录布局约定（gitignored，严禁入仓）

> **版权与合规提示**：`capture/` 目录已在 `.gitignore` 中排除，且受 `scripts/check_pr_hygiene.py` 强制拦截。如需开展底层驱动开发或离线真值对照，请从**你自己的设备**本地只读提取并按以下标准路径存放，**严禁提交到 Git 或 PR**：

| 类别 | 建议本地路径（gitignored） | 说明 |
|---|---|---|
| 实机设备树与内存映射 | `capture/live.dts`、`capture/iomem.txt`、`capture/gpt-tables.txt` | 物理地址、中断号、SMMU SID 与分区边界真值 |
| 原厂内核模块（`.ko`） | `capture/groundtruth/ko/vendor_dlkm/lib/modules/` | 供 `scripts/ko_decompile_cache.py` / `ko_disasm_cache.py` 本地建缓存 |
| 闭源固件分段（ELF / `Data.msc`） | `capture/groundtruth/wpss-fw/` | 供 `scripts/fw_cache.py` 本地建索引与解码日志 |
| 原厂运行态静态快照 | `capture/runtime-diff/<tag>/` | 由 `bash scripts/capture_android_runtime.sh <tag> --subsys=<...>` 自动生成 |
| 原厂动态 eBPF 轨迹与 Diff | `capture/live-trace/<tag>/` | 由 `bash scripts/trace_android_live.sh` 与 `scripts/diff_runtime_trace.py` 自动生成 |
| 离线反编译/反汇编/固件缓存 | `capture/.decompile_cache/`、`capture/.disasm_cache/`、`capture/.fw_cache/`、`capture/.macos_re_cache/` | 工具自动维护的本地加速缓存 |
