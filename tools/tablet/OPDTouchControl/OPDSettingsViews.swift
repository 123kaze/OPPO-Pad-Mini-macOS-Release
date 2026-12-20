// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M4.4: Native macOS 27 grouped Form settings pages (migrated from bloated popover):
//   1. OPDTouchSettingsView
//   2. OPDKeyboardSettingsView
//   3. OPDDisplaySensorsSettingsView (with integrated HiDPI scale switcher)
//   4. OPDPowerSystemSettingsView (charge limit, unlock/autologin, menu bar metrics, dual-OS reboot)

import AppKit
import CoreGraphics
import SwiftUI

// MARK: - 1. Touch & Gestures

@available(macOS 26.0, *)
struct OPDTouchSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    var body: some View {
        Form {
            Section("交互模式") {
                Picker("当前模式", selection: Binding(
                    get: { store.mode },
                    set: { store.selectMode($0) }
                )) {
                    Text("直触模式（原生多点）").tag(UInt32(1))
                    Text("虚拟触控板（多指指针）").tag(UInt32(4))
                    Text("绝对鼠标（兼容模式）").tag(UInt32(2))
                }
                .pickerStyle(.segmented)
            }

            Section("指针与滚动速度") {
                HStack {
                    Text("跟踪速度")
                    Slider(value: $store.trackingScale, in: 0.0...3.0) { _ in
                        store.bridge.setTrackingScaleValue(store.trackingScale)
                    }
                    .onChange(of: store.trackingScale) { _, v in
                        store.bridge.setTrackingScaleValue(v)
                    }
                    Text(String(format: "%.2fx", store.gainMultiplier))
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
                HStack {
                    Text("滚动速度")
                    Slider(value: $store.scrollScale, in: 0.0...1.0)
                        .onChange(of: store.scrollScale) { _, v in
                            store.bridge.setScrollScaleValue(v)
                        }
                    Text(store.scrollScale < 0.25 ? "细腻" : (store.scrollScale < 0.65 ? "适中" : "快速"))
                        .foregroundStyle(.secondary)
                        .frame(width: 48, alignment: .trailing)
                }
            }

            Section("基础触控开关") {
                Toggle("自然滚动", isOn: Binding(get: { store.naturalScroll }, set: { store.bridge.setNaturalScrollValue($0) }))
                Toggle("轻点点按", isOn: Binding(get: { store.tapToClick }, set: { store.bridge.setTapToClickValue($0) }))
                Toggle("双指右键", isOn: Binding(get: { store.twoFingerRightClick }, set: { store.bridge.setTwoFingerRightClickValue($0) }))
                Toggle("双击拖移", isOn: Binding(get: { store.tapDrag }, set: { store.bridge.setTapDragValue($0) }))
            }

            Section("拖移与辅助点按") {
                Toggle("三指拖移（调度中心自动让位四指）", isOn: Binding(get: { store.threeFingerDrag }, set: { store.bridge.setThreeFingerDragValue($0) }))
                Toggle("双击拖移锁定（420ms 接力）", isOn: Binding(get: { store.dragLock }, set: { store.bridge.setDragLockValue($0) }))
                Toggle("三指轻点查询（词典 / 预览）", isOn: Binding(get: { store.threeFingerLookup }, set: { store.bridge.setThreeFingerLookupValue($0) }))
                Picker("角落点按右键", selection: Binding(
                    get: { store.cornerSecondaryClick },
                    set: { store.bridge.setCornerSecondaryClickValue($0) }
                )) {
                    Text("关").tag(UInt8(0))
                    Text("左下角").tag(UInt8(1))
                    Text("右下角").tag(UInt8(2))
                }
            }

            Section("缩放与页面导航") {
                Toggle("双指捏合缩放（Cmd +/-）", isOn: Binding(get: { store.twoFingerPinch }, set: { store.bridge.setTwoFingerPinchValue($0) }))
                Toggle("双指轻扫前进 / 后退", isOn: Binding(get: { store.swipeNav }, set: { store.bridge.setSwipeNavValue($0) }))
                Toggle("双指轻点两下智能缩放", isOn: Binding(get: { store.smartZoom }, set: { store.bridge.setSmartZoomValue($0) }))
                Toggle("双指惯性滚动", isOn: Binding(get: { store.inertiaScroll }, set: { store.bridge.setInertiaScrollValue($0) }))
            }

            Section("系统多指手势") {
                Toggle("右边缘双指左滑 · 通知中心", isOn: Binding(get: { store.rightEdgeNotif }, set: { store.bridge.setRightEdgeNotifValue($0) }))
                Toggle("四~五指张开/捏合 · 桌面/启动台", isOn: Binding(get: { store.showDesktopPinch }, set: { store.bridge.setShowDesktopPinchValue($0) }))
                Toggle("触控板三指上下 · 调度中心", isOn: Binding(get: { store.threeFingerVert }, set: { store.bridge.setThreeFingerVertValue($0) }))
                Toggle("触控板三指左右 · 切换空间", isOn: Binding(get: { store.threeFingerHoriz }, set: { store.bridge.setThreeFingerHorizValue($0) }))
                Toggle("触控板四指上下 · 调度中心", isOn: Binding(get: { store.fourFingerVert }, set: { store.bridge.setFourFingerVertValue($0) }))
                Toggle("触控板四指左右 · 切换空间", isOn: Binding(get: { store.fourFingerHoriz }, set: { store.bridge.setFourFingerHorizValue($0) }))
            }

            Section("模式切换与防误触") {
                Toggle("四指手势切换 直触 / 触控板", isOn: Binding(get: { store.fourFingerToggle }, set: { store.bridge.setFourFingerToggleValue($0) }))
                Picker("四指切换触发方式", selection: Binding(
                    get: { store.fourFingerSingleTapToggle },
                    set: { store.bridge.setFourFingerSingleTapToggleValue($0) }
                )) {
                    Text("双击").tag(false)
                    Text("轻点").tag(true)
                }
                .pickerStyle(.segmented)
                Toggle("左右边缘防误触", isOn: Binding(get: { store.edgeFilter }, set: { store.bridge.setEdgeFilterValue($0) }))
                Toggle("直触长按右键精点辅助（520ms）", isOn: $kbd.precisionLongPressRightClick)
            }

            Section {
                HStack {
                    Button("打开系统触控板设置…") {
                        store.openNativeTrackpadSettings()
                    }
                    Spacer()
                    Button("恢复默认设置", role: .destructive) {
                        store.bridge.resetDefaults()
                    }
                }
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: - 2. Virtual Keyboard

@available(macOS 26.0, *)
struct OPDKeyboardSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController

    var body: some View {
        Form {
            Section("状态") {
                HStack {
                    Label(kbd.isVisible ? "虚拟键盘当前已显示" : "虚拟键盘已收起",
                          systemImage: kbd.isVisible ? "keyboard.fill" : "keyboard")
                    Spacer()
                    Button(kbd.isVisible ? "收起键盘" : "呼出键盘") {
                        kbd.toggle()
                    }
                }
                if store.hasExternalHardwareKeyboard {
                    Label("检测到外接物理键盘在线", systemImage: "keyboard.badge.ellipsis")
                        .foregroundStyle(.secondary)
                }
            }

            Section("外观与形态") {
                Picker("键盘外观", selection: $kbd.themeMode) {
                    ForEach(OPDKeyboardThemeMode.allCases, id: \.rawValue) { tm in
                        Label(tm.label, systemImage: tm.symbol).tag(tm)
                    }
                }
                .pickerStyle(.segmented)

                Picker("键盘形态", selection: $kbd.presentationMode) {
                    ForEach(OPDKeyboardPresentationMode.allCases, id: \.rawValue) { pm in
                        Label(pm.label, systemImage: pm.symbol).tag(pm)
                    }
                }
                .pickerStyle(.segmented)

                Picker("横屏布局", selection: $kbd.landscapeLayoutStyle) {
                    ForEach(OPDLandscapeLayoutStyle.allCases, id: \.rawValue) { ls in
                        Text(ls.label).tag(ls)
                    }
                }
                .pickerStyle(.segmented)
            }

            Section("输入与弹出行为") {
                Toggle("按键敲击音效", isOn: $kbd.keySoundEnabled)
                Toggle("QuickType 候选预测栏（英文）", isOn: $kbd.quickTypeEnabled)
                Toggle("QuickPath 滑行输入（实验性）", isOn: $kbd.quickPathEnabled)
                Toggle("动态相邻热区偏移（实验性）", isOn: $kbd.dynamicHitBiasEnabled)
                Toggle("屏幕边缘呼出胶囊", isOn: $kbd.showEdgeCapsule)
                Toggle("输入框自动弹出（设备控制权限）", isOn: $kbd.autoPopupEnabled)
                Toggle("双击已聚焦输入框呼出键盘", isOn: $kbd.doubleTapToShowEnabled)
                Toggle("外接物理键盘时自动静默", isOn: $kbd.silenceOnExternalKeyboard)

                let trusted = AXIsProcessTrusted()
                HStack {
                    Label(trusted ? "设备控制已授权 · 自动弹出就绪" : "自动弹出需开启「设备控制和数据访问」",
                          systemImage: trusted ? "checkmark.shield.fill" : "exclamationmark.shield")
                        .foregroundStyle(trusted ? .green : .orange)
                    Spacer()
                    if !trusted {
                        Button("去授权…") {
                            store.openAccessibilitySettings()
                        }
                    }
                }
            }

            Section("自定义快捷组合键（3 槽）") {
                ForEach(0..<min(kbd.customShortcuts.count, 3), id: \.self) { idx in
                    let slot = kbd.customShortcuts[idx]
                    HStack {
                        Text("槽位 \(idx + 1)")
                        Spacer()
                        Button {
                            let presets = OPDCustomShortcut.presets
                            let curIdx = presets.firstIndex(where: { $0.id == slot.id }) ?? 0
                            var next = kbd.customShortcuts
                            next[idx] = presets[(curIdx + 1) % presets.count]
                            kbd.customShortcuts = next
                        } label: {
                            HStack(spacing: 4) {
                                if let sym = slot.symbol {
                                    Image(systemName: sym)
                                }
                                Text(slot.label)
                            }
                        }
                    }
                }
            }
        }
        .formStyle(.grouped)
    }
}

// MARK: - 3. Display & Sensors

@available(macOS 26.0, *)
struct OPDDisplaySensorsSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var scaleStatus: String = ""

    var body: some View {
        Form {
            Section("屏幕旋转") {
                Picker("手动旋转角度", selection: Binding(
                    get: { store.displayRotationDeg },
                    set: { store.bridge.setDisplayRotationDeg($0, fromUser: true) }
                )) {
                    Text("0° 竖屏").tag(Int32(0))
                    Text("90° 横屏").tag(Int32(90))
                    Text("180° 倒置").tag(Int32(180))
                    Text("270° 反向").tag(Int32(270))
                }
                .pickerStyle(.segmented)

                Toggle("IMU 重力自动旋转", isOn: Binding(get: { store.autoRotateEnable }, set: { store.bridge.setAutoRotateEnableValue($0) }))
                Toggle("方向锁定", isOn: Binding(get: { store.rotationLocked }, set: { store.bridge.setRotationLockedValue($0) }))
                Toggle("动态音量键（随方向自动对齐）", isOn: Binding(get: { store.dynamicVolumeKeys }, set: { store.bridge.setDynamicVolumeKeysValue($0) }))
                Toggle("旋转过渡动画（淡入淡出）", isOn: Binding(get: { store.rotationAnimation }, set: { store.bridge.setRotationAnimationValue($0) }))
                Toggle("旋转后自动适应窗口大小", isOn: $store.autoResizeWindowOnRotation)
            }

            Section("HiDPI 缩放倍率（8.8\" 1680×2520）") {
                HStack(spacing: 10) {
                    Button("2.0× 更多空间") { applyHiDpiScale(2.0) }
                    Button("2.5× 推荐甜点") { applyHiDpiScale(2.5) }
                    Button("2.625× 更大字体") { applyHiDpiScale(2.625) }
                }
                if !scaleStatus.isEmpty {
                    Text(scaleStatus)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }

            Section("环境光与霍尔传感器") {
                Toggle("tcs3720 自动亮度", isOn: Binding(
                    get: { telemetry.alsEnable },
                    set: { telemetry.setAlsEnable($0) }
                ))
                Toggle("霍尔磁吸皮套合盖息屏", isOn: Binding(
                    get: { telemetry.hallEnable },
                    set: { telemetry.setHallEnable($0) }
                ))
            }
        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            refreshScaleStatus()
        }
    }

    private func refreshScaleStatus() {
        guard let cur = CGDisplayCopyDisplayMode(CGMainDisplayID()) else { return }
        let w = cur.width, h = cur.height
        let eff = w > 0 ? 1680.0 / Double(min(w, h)) : 0
        scaleStatus = String(format: "当前：%zux%zu pt @ %.0f Hz（有效 %.2f×）", w, h, cur.refreshRate, eff)
    }

    private func applyHiDpiScale(_ factor: Double) {
        let d = CGMainDisplayID()
        guard let cur = CGDisplayCopyDisplayMode(d) else { return }
        let landscape = cur.width > cur.height
        let (tw, th): (Int, Int)
        if abs(factor - 2.0) < 0.01 {
            (tw, th) = landscape ? (1260, 840) : (840, 1260)
        } else if abs(factor - 2.5) < 0.01 {
            (tw, th) = landscape ? (1008, 672) : (672, 1008)
        } else {
            (tw, th) = landscape ? (960, 640) : (640, 960)
        }
        let opts = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue as Any] as CFDictionary
        guard let modes = CGDisplayCopyAllDisplayModes(d, opts) as? [CGDisplayMode] else { return }
        guard let best = modes.first(where: { $0.width == tw && $0.height == th && $0.pixelWidth == tw * 2 }) else {
            scaleStatus = "未找到 \(tw)×\(th) HiDPI 模式"
            return
        }
        var cfg: CGDisplayConfigRef?
        CGBeginDisplayConfiguration(&cfg)
        CGConfigureDisplayWithDisplayMode(cfg, d, best, nil)
        let err = CGCompleteDisplayConfiguration(cfg, .permanently)
        scaleStatus = err == .success ? "已切换至 \(tw)×\(th) pt（\(factor)×）" : "切换失败 err=\(err.rawValue)"
    }
}

// MARK: - 4. Power & System

@available(macOS 26.0, *)
struct OPDPowerSystemSettingsView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    @State private var unlockExpanded = true

    var body: some View {
        Form {
            Section("电池健康与限充") {
                Toggle("启用充电上限滞回保护", isOn: Binding(
                    get: { telemetry.chargeLimitOn },
                    set: { telemetry.setChargeLimit(enabled: $0) }
                ))
                HStack {
                    Text("充电上限阈值")
                    Slider(
                        value: Binding(
                            get: { Double(telemetry.chargeLimitPct) },
                            set: { telemetry.chargeLimitPct = Int($0.rounded()) }
                        ),
                        in: 60...95,
                        step: 5
                    ) { editing in
                        if !editing && telemetry.chargeLimitOn {
                            telemetry.setChargeLimit(enabled: true, pct: telemetry.chargeLimitPct)
                        }
                    }
                    .disabled(!telemetry.chargeLimitOn)
                    Text("\(telemetry.chargeLimitPct)%")
                        .monospacedDigit()
                        .foregroundStyle(.secondary)
                        .frame(width: 40, alignment: .trailing)
                }
            }

            Section("USB-C 外设与 OTG 连接") {
                Toggle("启用 USB-C OTG 连接", isOn: Binding(
                    get: { telemetry.usbStatus.isEnabled },
                    set: { telemetry.setUsbOtgEnabled($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Text(telemetry.usbStatus.detailStatusText)
                    .font(.caption)
                    .foregroundStyle(telemetry.usbStatus.hostActive ? .green : .secondary)

                Toggle("无外设闲置 10 分钟自动关闭（原厂策略）", isOn: Binding(
                    get: { telemetry.usbIdleAutoOff },
                    set: { telemetry.setUsbIdleAutoOff($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Toggle("登录后自动启用 OTG", isOn: $telemetry.usbAutoEnableOnLogin)
                    .disabled(!telemetry.usbStatus.available)

                Picker("5V 反向供电限流", selection: Binding(
                    get: { telemetry.usbVbusMaPreset },
                    set: { telemetry.setUsbVbusMaPreset($0) }
                )) {
                    Text("500 mA（推荐 · 键鼠/Hub）").tag(500)
                    Text("1000 mA（大功率外设）").tag(1000)
                }
                .disabled(!telemetry.usbStatus.available)

                Toggle("启用 USB 3.x 高速模式（实验性）", isOn: Binding(
                    get: { telemetry.usbPreferUsb3 },
                    set: { telemetry.setUsbPreferUsb3($0) }
                ))
                .disabled(!telemetry.usbStatus.available)

                Text("参考原厂 ColorOS 策略：冷启保持零写入，插着键鼠或扩展坞使用不限时长；低温 <10°C 自动钳位 500 mA，低电 <15%、超温或高放电电流自动熔断；连接电脑（DFP）时自动保持串口与 en1 网卡模式。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("菜单栏状态指示") {
                Toggle("菜单栏显示精简功耗与温度", isOn: $telemetry.showMenuBarMetrics)
                Text("开启后按 3 秒低频采样并在息屏/锁屏时自动暂停。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            Section("诊断与黑匣子日志") {
                Toggle("启用后台轻量黑匣子记录", isOn: $telemetry.blackBoxEnabled)
                Text("窗口关闭时降频至 10 秒采样（息屏自动暂停，不影响待机功耗），在 ~/Library/Logs/OPD2515 环形保留最近 3 次启动的遥测与内核日志（上限约 5 MiB），并在检测到 SMMU 故障或新崩溃时自动冻存现场。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                HStack(spacing: 12) {
                    Text(telemetry.recorderStatus.klogAvailable ? "内核 klog：已就绪" : "内核 klog：当前内核未暴露")
                        .font(.caption)
                        .foregroundStyle(telemetry.recorderStatus.klogAvailable ? .green : .orange)
                    Text("·")
                        .foregroundStyle(.secondary)
                    Text(telemetry.recorderStatus.hasPreviousBoot ? "含上次启动日志" : "无上次启动日志")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                    if telemetry.recorderStatus.autoEventCount > 0 {
                        Text("·")
                            .foregroundStyle(.secondary)
                        Text("自动冻存 \(telemetry.recorderStatus.autoEventCount) 份")
                            .font(.caption)
                            .foregroundStyle(.orange)
                    }
                }
                HStack(spacing: 10) {
                    Button {
                        telemetry.requestExportSheet = true
                    } label: {
                        Label("导出诊断日志包…", systemImage: "doc.zipper")
                    }
                    Button {
                        NSWorkspace.shared.open(OPDLogRecorder.shared.logsDirectoryURL)
                    } label: {
                        Label("打开日志目录", systemImage: "folder")
                    }
                }
            }

            Section("触控锁屏与冷启自动登录") {
                HStack {
                    Text("冷开机自动登录（opd-unlockd）")
                    Spacer()
                    Text(store.unlockStore.autoLoginEnabled ? "已开启" : "未开启")
                        .foregroundStyle(store.unlockStore.autoLoginEnabled ? .green : .secondary)
                }
                Text("修改冷启自动登录请在终端执行 `sudo opd-unlock-ctl autologin on|off`。")
                    .font(.caption)
                    .foregroundStyle(.secondary)

                OPDUnlockControlCard(
                    unlockStore: store.unlockStore,
                    expanded: $unlockExpanded,
                    onDismissPanel: {}
                )
                .background(Color.black.opacity(0.62), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                .environment(\.colorScheme, .dark)
                .padding(.vertical, 4)
            }

            Section("初次使用引导") {
                HStack {
                    Label("OPPO Pad 随行生态引导", systemImage: "sparkles")
                    Spacer()
                    Button("重新体验…") {
                        OPDTouchBridge.postRemoteCommand("org.unixnu.opdtouch.OpenOnboarding", object: nil)
                    }
                }
            }

            Section("双系统重启") {
                HStack(spacing: 12) {
                    Button {
                        store.confirmAndReboot(toGbl: false)
                    } label: {
                        Label("重启到 Android", systemImage: "arrow.triangle.2.circlepath")
                    }
                    Button {
                        store.confirmAndReboot(toGbl: true)
                    } label: {
                        Label("GBL Fastboot", systemImage: "bolt.horizontal.circle")
                    }
                }
                Text("均会弹出二次确认窗口并先执行 Darwin.sync()。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }
        }
        .formStyle(.grouped)
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            telemetry.refreshRecorderStatus()
            store.unlockStore.refresh()
        }
    }
}
