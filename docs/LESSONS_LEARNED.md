# OPD2515 核心技术踩坑与防重犯清单（Lessons Learned）

> 本文件沉淀了本项目在 SM8845P / XNU 25.5 / macOS 27.3 移植过程中实机踩过的高代价跨子系统技术陷阱。**所有贡献者与 AI 编程助手在修改驱动、内核补丁、图形/音频/无线/触控栈或提交 PR 前，必须先对照避坑**。

---

## 一、构建、链接与内核 ABI 红线

### L-04：严禁向内核 `.o` 静态嵌入中大型固件或配置表（防 `XnuPrelink` `__DATA_CONST` 段重叠）
- **根因**：`XnuPrelink` 重建内核 fileset 时，原生 `__DATA_CONST` 紧邻 Apple 保留段，虚拟地址间隙极窄；向驱动目标文件静态嵌入超过十余 KB 的只读二进制 blob 极易触发 `ValueError: Native __DATA_CONST overlaps a retained segment`。
- **硬规矩**：严禁在内核驱动 `.o` 中静态嵌入 >16 KB 的固件、传感器注册表或配置包；统一通过 `Opd2515VfsFw` 从持久化分区运行时加载，并在 `board/opd2515/configs/*.pins` 中记录 SHA-256 与字节数校验。

### L-09：XNU 线程上下文关中断自旋锁禁调 `lck_spin_lock_nopreempt`，且 IRQ DMA 描述符须校验中断位
- **根因**：`lck_spin_lock_nopreempt()` 要求 `get_preemption_level() != 0`，仅执行 `ml_set_interrupts_enabled(FALSE)` 不增加抢占计数，会直接触发 XNU 断言 panic；UFSHCI 4.0 等硬件要求每个 UTRD 显式置位 `DW0 bit 24 (UTP_REQ_DESC_INT_CMD)` 才触发 GIC SPI 完成中断。
- **硬规矩**：
  1. 线程上下文获取与硬中断共享的自旋锁时，一律使用 `ml_set_interrupts_enabled(FALSE)` + **`lck_spin_lock()` / `lck_spin_unlock()`**，禁止直接调用 `_nopreempt` 变体。
  2. 新增任何基于 GIC IRQ 完成的 DMA 描述符队列，必须在 Gate C 主机单测中硬断言中断触发位。

### L-12：XNU 25.5 `CTL_HW` 为只读 `__security_const_late`，动态 `sysctl` 须挂载于 `kern.*`
- **根因**：`bsd/kern/kern_mib.c` 将 `CTL_KERN` 声明为 `SYSCTL_EXTENSIBLE_NODE`（带 `OID_MUTABLE_ANCHOR`），而 `CTL_HW` 为普通不可扩展只读 `SYSCTL_NODE`。向 `&sysctl__hw_children` 动态调用 `sysctl_register_oid()` 会在启动极早期写只读内存触发复位。
- **硬规矩**：驱动动态注册 `sysctl` 节点时，父节点一律挂载到 `&sysctl__kern_children`（或其自身位于可写 BSS 的子链表，如 `kern.opd2515.*`），并设置 `CTLFLAG_OID2` + `SYSCTL_OID_VERSION`。

### L-16：跨容器 ROSV 拆分 `/Library/Apple` 的两条硬约束（SIP `rootless.conf` 与 `kernelmanagerd` `ENOTDIR`）
- **根因**：① `/Library/Apple` 受 `/System/Library/Sandbox/rootless.conf` 保护，SIP 开启时用户态无法替换；② `kernelmanagerd` 要求 `/Library/Apple/System/Library/Extensions` 本身是真实目录，将其改为指向只读模板的软链会导致开机 ~30s `ENOTDIR` → `SIGTRAP` 引发内核 panic 重启循环。
- **硬规矩**：Data 卷替换 `rootless.conf` 保护路径须在 XNU 挂载 Data 卷后、建立 firmlink 前于内核态完成；`Extensions`、`LaunchAgents`、`LaunchDaemons`、`Receipts`、`InstallerSandboxes` 必须保持真实目录/文件。

### L-18：严禁令 `unixnu.toml` / `board.toml` 内核 `boot-args` 总长 `>= 1,023 B`
- **根因**：`DarwinBoot` 的 `CommandLine[1024]` 缓冲区在 `len >= 1023` 时直接返回 `EFI_BAD_BUFFER_SIZE` 中止启动。
- **硬规矩**：常驻 `board/opd2515/board.toml` 内核参数必须严格保持 `< 1,020 B`（由 `scripts/check_pr_hygiene.py` 机械检查）；多参数实验优先把默认态编入驱动，仅传单覆写项。

### L-20：硬件/SMMU 卸载须严格两阶段屏障，且须防 `DEVELOPMENT` XNU `500 us` `ml_io_read` 超时与并发重入
- **根因**：① IOKit 驱动异步卸载（如 `didTerminate` 置 `*defer=true` 推给 `thread_call`）在 `terminate(kIOServiceSynchronous)` 返回时尚未完成，提前清 SMMU PTE 或复位寄存器会触发页表故障或总线卡死；② `DEVELOPMENT` 内核默认 `machdep.report_phy_read_delay=500 us` 且 `phy_read_delay_panic=1`，EL2 陷入叠加硬件复位极易触发 panic；③ 含 `IOSleep` 的角色切换若无原子互斥守卫会被并发重入。
- **硬规矩**：
  1. DPU / xHCI / Camera 等硬件块卸载严格执行两阶段屏障：**先停发新请求/等待 IOKit `stop()`+`free()` 或硬件帧停 + AXI drain，再清 SMMU PTE / 复位寄存器 / 释放共享内存**。
  2. 含阻塞等待的 enter/leave 切换必须加原子 CAS 互斥守卫与 `thread_call_cancel_wait()`；外部 kext 访问敏感 MMIO 前按需调用 `ml_io_increase_timeouts_phys()`。

---

## 二、固件、UEFI、音频与电源硬件红线

### L-06：OPPO 机型须同查 `/odm` 板级覆盖，且 `MISS` 错误日志严禁用总调用计数限流
- **根因**：OPPO 机型将平台通用配置放 `/vendor/`、单机型硬件覆盖与校准放 `/odm/`；以“总调用次数”限流日志会在前几十次正常调用后静默吞掉后期关键缺件报错。
- **硬规矩**：排查外设/DSP/传感器/音频/相机固件配置时须同时核对 `/vendor/` 与 `/odm/`；所有 `MISS`/`UNMAPPED`/异常分支必须使用**独立错误计数器**限流并在 `status` 命令中暴露累计值。

### L-14：高通 UEFI `UsbConfigDxe` 为懒初始化，直启 UFS 须由 `DarwinBoot` 无条件初始化 USB 控制器
- **根因**：从内置 UFS 直接冷启跳过了 Fastboot 的 `FastbootInitialize()`，且 DXE 会提前安装 `gEfiUsbDeviceProtocolGuid`；若以 `LocateProtocol == EFI_SUCCESS` 跳过 `InitUsbControllerGuid`，会导致直启 UFS 后 USB-C 串口与 ECM 网卡永久 `S_FAIL`。
- **硬规矩**：保持 `GuangYiDing/DarwinBoot` `opd2515` 分支中的 `InitUsbControllerGuid` 无条件初始化逻辑；验证纯 UFS 启动改动必须做脱离 Fastboot 的真实冷启，不可仅用 `fastboot boot` 替代。

### L-19：严禁在 `coreaudiod` 持有活跃音频流时直接执行 `rproc audio stop`
- **根因**：`rproc audio stop` 直接卸载 SMMU CB7 页表与 `SMR/S2CR`，若用户态仍持有活跃音频流会引发 ADSP DMA 冲突进入 Qualcomm Crashdump（`05c6:900e`）。
- **硬规矩**：功耗/分轨消融前必须先确认 `pmset -g assertions` 无活跃 `Speaker` 音频客户端；功放侧仅可独立执行 `rproc tfa down`。

---

## 三、无线（WCN7750 Wi-Fi / AWDL / Bluetooth）红线

### L-07：WCN7750 多 VDEV 并发必须「扫描期暂停 + 零静默恢复」，且测试严禁误切用户触控模式
- **根因**：WCN7750 单 MAC 射频（`hwModes=1, DBS=0`）在 `vdev 0` 离频扫描期间持续向第二 VDEV 发 Mgmt TX 会卡死队列（持续返回 `status=1 DISCARD`）。
- **硬规矩**：并发运行第二 VDEV（如 AWDL `vdev 1`）时必须在 `scanActive` 期间暂停周期发包并保留连续失败自愈看门狗；自动化 UI 脚本使用 `touch` 命令后严禁擅自切换开机默认 `mode=touch`。

### L-08：WCN7750 RX Block Ack 须由 Host 闭环应答，且须过滤 `REO_EXC` 重复帧并节流空闲 AWDL
- **根因**：WPSS 将来向 `802.11 ADDBA_REQ` 透传至 Host，若 Host 不完成 `REO_CMD_UPDATE_RX_QUEUE` + `WMI 0x6026` + `ADDBA_RESP`，对端永久退化为无聚合单帧；BA 窗口重复帧进入 `REO_EXC`（`reoErrCode == 11`），直接上送会造成大量 `DUP!`；单 MAC 异频并发下高频空闲 AWDL 帧会拖垮 2.4 GHz `en0`。
- **硬规矩**：`vdev 0` 与 `vdev 1` 均须维护完整 RX ADDBA/DELBA Host 闭环、`REO_EXC` 丢弃 `reoErrCode == 11`（同时归还 link desc 并补满 `RXDMA_BUF`），并保留单 MAC 空闲 AWDL 节流逻辑（受 Gate C `tests/wifi_host_test.cpp` 保护）。

### L-10：macOS `bluetoothd` HFP/mSBC 要求片上转码（`0x043D`），严禁 `Transparent 0x03` 透传
- **根因**：macOS 对标准 CVSD/mSBC 假定蓝牙控制器执行片上硬件转码并直接收发 16-bit Linear PCM；直接放行 `0x0428` 或配置 `Transparent 0x03` 会导致 UART 锁死或满幅杂音。
- **硬规矩**：将 `0x0428` 翻译为 `0x043D`（mSBC：`air=0x05, host=0x04, 32000 B/s`；CVSD：`air=0x02, host=0x04, 16000 B/s`；`Data_Path=0x00 HCI`），保留 `OpdBtTxGuard` 熔断自愈与 Gate C `tests/bt_host_test.cpp` 断言。

### L-13：WCN7750 Orne 须清零 `0x2001` (`LE_Set_Event_Mask`) 高 5 字节
- **根因**：macOS 27.3 `bluetoothd` 下发的 `0x2001` 高 5 字节（bits 24–63）会导致 WCN7750 静默丢弃全部入站 LE ACL 帧，使 BLE 外设连上后 GATT 发现超时。
- **硬规矩**：保持 `Opd2515BtProto.h` 默认 `lefix_mask = 0x27`（收束 `0x2001` 为 `7f fa 86 00 00 00 00 00`）与 Gate C 回归断言。

---

## 四、图形、输入法与根因排查（RCA）红线

### L-11：120 Hz 图形热路径三大陷阱——空桩遮蔽、Metal `dladdr()` 与 `VM_WIMG_WCOMB` 重复 `dc civac`
- **根因**：① 显示等待通知若退回空桩会让 `NativeLegacyDisplay` 落入超时轮询；② Metal 热路径无缓存调 `dladdr()` 会吞噬 `WindowServer` 主线程大量 CPU；③ 对本身非缓存的 `VM_WIMG_WCOMB`/`VM_WIMG_IO` 显示帧缓冲做全量 `dc civac` 每帧空耗数毫秒。
- **硬规矩**：热路径严禁无缓存 `dladdr()`；全页 `VM_WIMG_WCOMB`/`VM_WIMG_IO` 导入仅需 `dsb sy` 并保持 NC PTE；重打包 GPU addon 必须携带 `GPUBundles/NativeAdrenoMetal.primelist` 并在 trustcache 正确模块按升序更新 CDHash。

### L-15：macOS 27 `kModeTouch` 直触、`SCIM` 缺失与 `Secure Event Input` 虚拟键盘硬约束
- **根因**：① macOS 27.3 缺少原生 `SCIM` 后端，且后台 `LSUIElement` 直接调 `TISSelectInputSource` 不激活前台 `IMKInputController`；② `kModeTouch` 直触下 `leftMouseUp` 的 `NSEvent.mouseLocation` 滞后；③ `Secure Event Input` 期间 AX 短暂返回非可编辑会误触发自动隐藏丢字。
- **硬规矩**：切入中文输入源走原生 HID Consumer Globe（`0x029D`）并过滤重定向 `SCIM`/`TCIM`；全局触控结合零 TCC `IOHIDManager` 与 `lastFocusedPID` 保护非激活浮层；`OPDFocusMonitor` 严禁在 `IsSecureEventInputEnabled()` 或正在打字窗口自动隐藏键盘。

### L-17：根因排查严禁未核源码误读派生指标、混比前置状态或对 `kernel_task` 盲猜
- **根因**：按名称直觉解读派生指标（如 `distinct_fps` 仅抽样 208 字节、`gpu_busy_pct` 在 `gpu_dcvs=0` 时恒为 `0%`、`gpuMhz` 在 IFPC `gx_on==0` 时输出 `0`）或忽略并发进程改写的前置开关，极易得出完全错误的根因。
- **硬规矩**：
  1. 所有性能/发热/功耗/掉线/卡顿 PR 必须遵循 `.agents/skills/opd2515-rca/SKILL.md` 的 **E0–E3 证据门禁**，引用派生指标前必须核验生产源码。
  2. 对比两次运行必须使用 `python3 scripts/daily_workload.py diff <base> <curr> --strict` 核验前置状态与窗口时长一致；评估 GPU 调频须按 `gx_on==1` 活跃点计算，并视觉核对系统浮窗一致。
  3. 排查 `kernel_task > 15%` 严禁凭空猜测，须运行 `python3 scripts/daily_workload.py profile-kernel --sudo-file <file>` 完成 `LC_UUID` 匹配符号化与 `≥80%` 会计闭合。

### L-21：OPD 随行套件热部署严禁「先 `pkill` 后替换」，部署后须以 `lsof` 核验运行 inode 并实机视觉验收
- **根因**：受 `launchd` `KeepAlive=true` 托管的随行套件（`OPDTouchControl`、`OPDPenBridge`、`OPDUnlock`、`OPDUpdater` 等）被 `pkill` 后会在数十毫秒内自动重启；若在替换磁盘文件前先杀进程，`launchd` 会抢先拉起旧二进制，随后 `mv` 替换仅挪走了磁盘目录，运行中进程仍映射到已删除的 `.app.old` 幽灵 inode，仅靠 `pgrep` 或 `ls` 无法发现。
- **硬规矩**：
  1. 严格遵循**「先解压到 `/tmp/<app>.stage` → 原子替换 `/Applications/<App>.app` → 最后再 `pkill -x <Process>`（或 `launchctl kickstart -k`）」**，严禁先 `pkill` 再 `mv`，亦严禁经 SSH `nohup` 拉起第二实例。
  2. 重启后必须执行 `lsof -p $(pgrep -x <Process> | head -n 1) | grep Contents/MacOS/` 核验实际映射路径非 `.old` 且二进制字节数与刚编译产物一致；UI 改动必须配合 `scripts/pad_ui.py shot` 实机截屏确认新界面已渲染。

---

## 五、离线分析与迭代效率纪律（`L-01` / `L-02` / `L-03` / `L-05`）

- **L-01 / L-02（禁止循环冷启反汇编）**：分析 Apple dyld shared cache 或 `kernelcache.decompressed` 时，严禁反复冷启 `lldb --batch` 或反复冷读整个 kernelcache；必须用**单次批处理脚本**批量导出到 gitignored `capture/.macos_re_cache/` 再本地检索。分析本地提取的高通 `.ko` / 固件 ELF 一律使用 `scripts/ko_decompile_cache.py`、`scripts/ko_disasm_cache.py` 与 `scripts/fw_cache.py`。
- **L-03（并行推进与止损）**：面对多因子或主机↔固件协议失配问题，按“消费端（固件 ELF）vs 生产端（`.ko`）”并行分治，避免长时间串行试探。
- **L-05（批量探测与声明式探针）**：多组参数矩阵探测合并为单次 SSH 批处理脚本；常规 0 按键真机回归优先复用 `scripts/dev_cycle.sh` 与 `scripts/probes/*.steps`。

---

## 六、准入标准与防膨胀维护协议（Maintenance & Entry Criteria）

为确保本清单长期保持高信噪比、**不演变为一次性 Bug 流水账**，所有贡献者与 AI 助手遵循以下维护口径：

1. **何时应当追加或更新条目（必须同时满足 E2/E3 实证）**：
   - 发现**跨子系统可复用**的隐蔽技术雷区（如新的高通硬件/SMMU/PMIC 约束、XNU 内核 ABI/段布局/锁限制、Apple 系统框架行为陷阱、跨版本升级或构建链路边界）；
   - 该陷阱极易导致其他贡献者或 AI 重复踩坑、触发整机 panic/复位或耗费多轮无效构建。
2. **何时严禁写入本清单**：
   - **普通单点代码逻辑 Bug**（如局部空指针、数组越界、单函数条件漏判、局部 UI 排版微调）——这类问题通过 **Gate C `Red → Green` 回归单测 + PR/Commit 描述** 锁死即可，绝不写入本清单；
   - 未经 E2/E3 实证的猜测（`E0`/`E1`），或包含个人设备信息、局域网 IP、专有二进制细节、个人排障耗时流水的内容。
3. **查重、门禁化升级与体量纪律**：
   - **先查重再开新号**：同类问题合并补充到已有 `L-XX`，不重复编号；
   - **门禁化升级（Graduation）**：一旦某条教训已落地为 `scripts/check_pr_hygiene.py`、`board/opd2515/scripts/driver_obj_audit.py` 或 Gate C 的机械自动拦截，应将其标记为 `[已自动化拦截]` 并精简篇幅；
   - **标准条目格式**（简明 2 段）：
     ```markdown
     ### L-XX：<一句可执行的禁止/强制结论>
     - **根因**：<1–2 句经实证的本质原因>
     - **硬规矩**：<1–3 条明确可检动作，并指向对应门禁/单测/脚本>
     ```
