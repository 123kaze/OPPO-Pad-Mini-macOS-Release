// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M3: Compact Clear Liquid Glass Menu Bar Popover (<= 295 pt, zero scroll in landscape)
// and shared demand-driven OPDTelemetryStore (0 Hz polling when closed).

import AppKit
import Combine
import Foundation
import SwiftUI

let kOPDSmmuCbs: [Int] = [0, 3, 7, 8, 9, 78, 79]
let kOPDSmmuLabels: [String] = ["CB0", "CB3", "CB7", "CB8", "CB9", "CB78", "CB79"]

enum OPDHistoryWindow: Int, CaseIterable, Identifiable {
    case oneMin = 60
    case fiveMin = 300
    case fifteenMin = 900

    var id: Int { rawValue }
    var label: String {
        switch self {
        case .oneMin: return "60s"
        case .fiveMin: return "5m"
        case .fifteenMin: return "15m"
        }
    }
}

@MainActor
final class OPDTelemetryStore: ObservableObject {
    let bridge = OPDTelemetryBridge()

    @Published var sample: OPDCoreTelemetrySample = OPDCoreTelemetrySample()
    @Published var subsystems: [OPDSubsysEntry] = []
    @Published var history: [OPDTelemetryHistoryPoint] = []
    @Published var historyWindow: OPDHistoryWindow = .oneMin {
        didSet { reloadHistory() }
    }

    // Safe kernel switch states mirrored from hw.opd2515.*
    @Published var alsEnable: Bool = false
    @Published var chargeLimitOn: Bool = false
    @Published var chargeLimitPct: Int = 80
    @Published var hallEnable: Bool = false
    // On-demand 120Hz frame pacing depth (false = mode 1 light, true = mode 2 full)
    @Published var fbPerfDeep: Bool = false

    // Optional menu bar compact indicator (default OFF -> 0 Hz polling when windows closed)
    @Published var showMenuBarMetrics: Bool {
        didSet {
            UserDefaults.standard.set(showMenuBarMetrics, forKey: "OPDShowMenuBarMetrics")
            reconcilePolling()
            onMenuBarMetricsChanged?(self)
        }
    }

    // Low-power background flight recorder (10s interval when windows closed, pauses on sleep).
    @Published var blackBoxEnabled: Bool {
        didSet {
            UserDefaults.standard.set(blackBoxEnabled, forKey: "OPDBlackBoxEnabled")
            reconcilePolling()
        }
    }
    @Published var recorderStatus = OPDDiagRecorderStatus(hasPreviousBoot: false, autoEventCount: 0, klogAvailable: false)
    @Published var requestExportSheet: Bool = false

    var onMenuBarMetricsChanged: ((OPDTelemetryStore) -> Void)?
    var onControlSwitchesChanged: (() -> Void)?

    private var popoverVisible = false
    private var mainWindowVisible = false
    private var mainWindowOverviewActive = true
    private var currentMode: Int = 0 // 0=off, 1=blackbox(10s), 2=menubar(3s), 3=popover(1s), 4=window-overview(1s+subsys)
    private var fbPerfOwned = false
    private var fbPerfAppliedMode: Int32 = -1

    init() {
        self.showMenuBarMetrics = UserDefaults.standard.bool(forKey: "OPDShowMenuBarMetrics")
        if let stored = UserDefaults.standard.object(forKey: "OPDBlackBoxEnabled") as? Bool {
            self.blackBoxEnabled = stored
        } else {
            self.blackBoxEnabled = true
        }
        bridge.onSampleUpdated = { [weak self] s, subs in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.sample = s
                self.subsystems = subs
                self.reloadHistory()
                OPDLogRecorder.shared.recordTick(sample: s, bridge: self.bridge, enabled: self.blackBoxEnabled)
                if s.kernelAvailable {
                    var changed = false
                    if self.alsEnable != s.alsAutoOn {
                        self.alsEnable = s.alsAutoOn
                        changed = true
                    }
                    if self.chargeLimitOn != s.chgLimitOn {
                        self.chargeLimitOn = s.chgLimitOn
                        changed = true
                    }
                    if s.chgLimitPct >= 60 && s.chgLimitPct <= 95 && self.chargeLimitPct != Int(s.chgLimitPct) {
                        self.chargeLimitPct = Int(s.chgLimitPct)
                        changed = true
                    }
                    if self.hallEnable != s.hallEnable {
                        self.hallEnable = s.hallEnable
                        changed = true
                    }
                    if changed {
                        self.onControlSwitchesChanged?()
                    }
                }
                if self.showMenuBarMetrics {
                    self.onMenuBarMetricsChanged?(self)
                }
            }
        }
        refreshSwitchesFromKernel()
        refreshRecorderStatus()
        reconcilePolling()
    }

    func refreshRecorderStatus() {
        OPDLogRecorder.shared.fetchStatus(bridge: bridge) { [weak self] st in
            Task { @MainActor [weak self] in
                self?.recorderStatus = st
            }
        }
    }

    func refreshSwitchesFromKernel() {
        alsEnable = bridge.readAlsEnable()
        let cl = Int(bridge.readChargeLimit())
        if cl >= 60 && cl <= 95 {
            chargeLimitOn = true
            chargeLimitPct = cl
        } else {
            chargeLimitOn = false
        }
        hallEnable = bridge.readHallEnable()
    }

    func setAlsEnable(_ on: Bool) {
        if bridge.setAlsEnable(on) {
            alsEnable = on
            onControlSwitchesChanged?()
        }
    }

    func setChargeLimit(enabled: Bool, pct: Int? = nil) {
        let targetPct = min(max(pct ?? chargeLimitPct, 60), 95)
        let val: Int32 = enabled ? Int32(targetPct) : 0
        if bridge.setChargeLimit(val) {
            chargeLimitOn = enabled
            chargeLimitPct = targetPct
            onControlSwitchesChanged?()
        }
    }

    func setHallEnable(_ on: Bool) {
        if bridge.setHallEnable(on) {
            hallEnable = on
            onControlSwitchesChanged?()
        }
    }

    func setFbPerfDeep(_ deep: Bool) {
        fbPerfDeep = deep
        reconcileFbPerf()
        let overviewLive = mainWindowVisible && mainWindowOverviewActive
        if overviewLive || popoverVisible {
            bridge.sampleNowIncludeSubsystems(overviewLive)
        }
    }

    private func reconcileFbPerf() {
        let shouldRun = (mainWindowVisible && mainWindowOverviewActive) || popoverVisible
        if shouldRun {
            let desired: Int32 = fbPerfDeep ? 2 : 1
            if !fbPerfOwned {
                let cur = bridge.readFbPerfMode()
                if cur == 0 {
                    if bridge.setFbPerfMode(desired) {
                        fbPerfOwned = true
                        fbPerfAppliedMode = desired
                    }
                }
                // If cur > 0, an external probe (e.g. serial `fb perf reset`) owns it; don't override or stop it.
            } else if fbPerfAppliedMode != desired {
                if bridge.setFbPerfMode(desired) {
                    fbPerfAppliedMode = desired
                }
            }
        } else if fbPerfOwned {
            _ = bridge.setFbPerfMode(0)
            fbPerfOwned = false
            fbPerfAppliedMode = 0
        }
    }

    func setPopoverVisible(_ visible: Bool) {
        popoverVisible = visible
        reconcilePolling()
    }

    func setMainWindowVisible(_ visible: Bool) {
        mainWindowVisible = visible
        reconcilePolling()
    }

    func setMainWindowOverviewActive(_ active: Bool) {
        guard mainWindowOverviewActive != active else { return }
        mainWindowOverviewActive = active
        reconcilePolling()
    }

    func reconcilePolling() {
        let desired: Int
        if mainWindowVisible && mainWindowOverviewActive { desired = 4 }
        else if popoverVisible { desired = 3 }
        else if showMenuBarMetrics { desired = 2 }
        else if blackBoxEnabled { desired = 1 }
        else { desired = 0 }

        reconcileFbPerf()
        guard desired != currentMode else { return }
        currentMode = desired
        switch desired {
        case 4:
            bridge.startPolling(withInterval: 1.0, includeSubsystems: true)
        case 3:
            bridge.startPolling(withInterval: 1.0, includeSubsystems: false)
        case 2:
            bridge.startPolling(withInterval: 3.0, includeSubsystems: false)
        case 1:
            bridge.startPolling(withInterval: 10.0, includeSubsystems: false)
        default:
            bridge.stopPolling()
        }
    }

    func stop() {
        mainWindowVisible = false
        popoverVisible = false
        currentMode = 0
        reconcileFbPerf()
        bridge.stopPolling()
    }

    func reloadHistory() {
        history = bridge.history(forWindowSeconds: historyWindow.rawValue)
    }

    func subsys(id: String) -> OPDSubsysEntry? {
        subsystems.first(where: { $0.subsysId == id })
    }

    var menuBarMetricsTitle: String {
        guard showMenuBarMetrics, sample.kernelAvailable else { return "" }
        let w = abs(Double(sample.powerMw)) / 1000.0
        let t = sample.tsensMaxC
        if t > -50 {
            return String(format: "%.1fW · %.0f°C", w, t)
        }
        return String(format: "%.1fW", w)
    }
}

// MARK: - Compact Sparkline & Bar Primitives (Zero-Dependency Canvas)

struct OPDSparklineView: View {
    let values: [Double]
    let color: Color
    let minVal: Double?
    let maxVal: Double?
    var fillOpacity: Double = 0.24

    var body: some View {
        Canvas { ctx, size in
            guard values.count >= 2, size.width > 2, size.height > 2 else { return }
            let lo = minVal ?? (values.min() ?? 0)
            let rawHi = maxVal ?? (values.max() ?? 1)
            let hi = max(rawHi, lo + 0.001)
            let stepX = size.width / CGFloat(values.count - 1)

            var line = Path()
            for (i, v) in values.enumerated() {
                let x = CGFloat(i) * stepX
                let frac = min(max((v - lo) / (hi - lo), 0), 1)
                let y = size.height - frac * (size.height - 2) - 1
                if i == 0 { line.move(to: CGPoint(x: x, y: y)) }
                else { line.addLine(to: CGPoint(x: x, y: y)) }
            }
            var area = line
            area.addLine(to: CGPoint(x: size.width, y: size.height))
            area.addLine(to: CGPoint(x: 0, y: size.height))
            area.closeSubpath()

            ctx.fill(area, with: .linearGradient(
                Gradient(colors: [color.opacity(fillOpacity), color.opacity(0.02)]),
                startPoint: CGPoint(x: 0, y: 0),
                endPoint: CGPoint(x: 0, y: size.height)
            ))
            ctx.stroke(line, with: .color(color), lineWidth: 1.5)
        }
    }
}

struct OPDDualSparklineView: View {
    let rx: [Double]
    let tx: [Double]

    var body: some View {
        let peak = max((rx.max() ?? 0), (tx.max() ?? 0), 10.0)
        ZStack {
            OPDSparklineView(values: rx, color: .blue, minVal: 0, maxVal: peak, fillOpacity: 0.25)
            OPDSparklineView(values: tx, color: .purple, minVal: 0, maxVal: peak, fillOpacity: 0.16)
        }
    }
}

struct OPDBatteryLimitBar: View {
    let socPct: Int
    let limitOn: Bool
    let limitPct: Int
    let charging: Bool

    var body: some View {
        GeometryReader { geo in
            let w = max(geo.size.width, 10)
            let socFrac = CGFloat(min(max(socPct, 0), 100)) / 100.0
            let limFrac = CGFloat(min(max(limitPct, 60), 95)) / 100.0
            let fillColor: Color = socPct <= 15 ? .red : (charging ? .green : .white)

            ZStack(alignment: .leading) {
                Capsule()
                    .fill(Color.white.opacity(0.22))
                    .frame(height: 5)
                Capsule()
                    .fill(fillColor.opacity(0.95))
                    .frame(width: max(w * socFrac, 4), height: 5)
                if limitOn {
                    Rectangle()
                        .fill(Color.yellow)
                        .frame(width: 2, height: 9)
                        .offset(x: max(0, min(w - 2, w * limFrac - 1)))
                }
            }
            .frame(height: 9)
        }
        .frame(height: 9)
    }
}

// MARK: - Main Slim Menu Bar Popover (<= 295 pt, Crystal-Clear Liquid Glass)

@available(macOS 26.0, *)
struct OPDPopoverView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    let onDismiss: () -> Void
    let onOpenMainWindow: (OPDControlCenterSection) -> Void
    let onHeightChange: (CGFloat) -> Void

    private var s: OPDCoreTelemetrySample { telemetry.sample }
    private var recent40: [OPDTelemetryHistoryPoint] { Array(telemetry.history.suffix(40)) }
    private var budgetMs: Double {
        let hz = Double(max(Int(s.dpuRefreshHz), 60))
        return 1000.0 / hz
    }

    var body: some View {
        GlassEffectContainer(spacing: 7) {
            VStack(spacing: 7) {
                // 1. Power & Battery
                powerCard
                // 2. SoC Clocks & Thermal
                socCard
                // 3. Frame Pacing & Wi-Fi
                frameAndWifiCard
                // 4. SMMU 7-LED Strip + Entry Capsules
                healthAndEntryRow
                // 5. Dual-OS Reboot Row (Confirmation-guarded)
                rebootRow
            }
        }
        .padding(8)
        .frame(width: 348)
        .fixedSize(horizontal: true, vertical: true)
        .onGeometryChange(for: CGFloat.self) { $0.size.height } action: { h in
            onHeightChange(h)
        }
        .environment(\.colorScheme, .dark)
    }

    private var powerCard: some View {
        let powerW = abs(Double(s.powerMw)) / 1000.0
        let charging = s.usbOnline && !s.dischg && !s.chgLimitPaused
        return VStack(spacing: 5) {
            HStack(alignment: .center, spacing: 8) {
                VStack(alignment: .leading, spacing: 1) {
                    HStack(spacing: 4) {
                        Image(systemName: charging ? "bolt.batteryblock.fill" : "battery.75percent")
                            .font(.system(size: 10.5, weight: .semibold))
                            .foregroundStyle(charging ? .green : .white.opacity(0.85))
                        Text(String(format: "%.2f W", powerW))
                            .font(.system(size: 16, weight: .bold, design: .rounded).monospacedDigit())
                            .foregroundStyle(.white)
                            .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                    }
                    Text("\(s.socPct)% · \(s.ibatMa) mA · \(String(format: "%.2fV", Double(s.vbatMv) / 1000.0))")
                        .font(.system(size: 10, weight: .medium).monospacedDigit())
                        .foregroundStyle(.white.opacity(0.78))
                        .lineLimit(1)
                }
                Spacer(minLength: 4)
                OPDSparklineView(
                    values: recent40.map(\.powerW),
                    color: charging ? .green : (powerW > 5.0 ? .orange : .mint),
                    minVal: 0,
                    maxVal: max((recent40.map(\.powerW).max() ?? 4.0), 4.0)
                )
                .frame(width: 112, height: 26)
            }
            OPDBatteryLimitBar(
                socPct: Int(s.socPct),
                limitOn: s.chgLimitOn,
                limitPct: Int(s.chgLimitPct),
                charging: charging
            )
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 8)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private var socCard: some View {
        let tColor: Color = s.tsensMaxC >= 85 ? .red : (s.tsensMaxC >= 70 ? .orange : .green)
        return VStack(spacing: 4) {
            HStack {
                Label("SoC 频率", systemImage: "cpu")
                    .font(.system(size: 10.5, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.88))
                Spacer()
                Text(s.tsensMaxC > -50 ? String(format: "峰值 %.1f°C", s.tsensMaxC) : "TSENS --")
                    .font(.system(size: 10, weight: .semibold, design: .rounded).monospacedDigit())
                    .foregroundStyle(tColor)
                    .padding(.horizontal, 6)
                    .padding(.vertical, 1.5)
                    .background(Color.black.opacity(0.26), in: Capsule())
            }
            HStack(spacing: 8) {
                miniFreqBar(label: "Perf", mhz: Int(s.cpuPerfMhz), maxMhz: 3321, color: .blue)
                miniFreqBar(label: "Prime", mhz: Int(s.cpuPrimeMhz), maxMhz: 3802, color: .purple)
                miniFreqBar(label: "GPU", mhz: Int(s.gpuMhz), maxMhz: 1225, color: .mint)
            }
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private func miniFreqBar(label: String, mhz: Int, maxMhz: Int, color: Color) -> some View {
        let frac = CGFloat(min(max(Double(mhz) / Double(maxMhz), 0), 1))
        return VStack(alignment: .leading, spacing: 2) {
            HStack {
                Text(label)
                    .font(.system(size: 9.5, weight: .medium))
                    .foregroundStyle(.white.opacity(0.75))
                Spacer()
                Text(mhz >= 1000 ? String(format: "%.2fG", Double(mhz) / 1000.0) : "\(mhz)M")
                    .font(.system(size: 9.5, weight: .semibold, design: .rounded).monospacedDigit())
                    .foregroundStyle(.white)
            }
            GeometryReader { geo in
                ZStack(alignment: .leading) {
                    Capsule().fill(Color.white.opacity(0.20)).frame(height: 4)
                    Capsule().fill(color).frame(width: max(geo.size.width * frac, 3), height: 4)
                }
            }
            .frame(height: 4)
        }
        .frame(maxWidth: .infinity)
    }

    private var frameAndWifiCard: some View {
        let p99s = recent40.suffix(24).map(\.frameP99Ms)
        let rxKB = s.wifiRxBps / 1024.0
        let txKB = s.wifiTxBps / 1024.0
        return HStack(spacing: 10) {
            // Frame pacing mini bar strip
            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text("\(s.dpuRefreshHz)Hz")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.9))
                    Spacer()
                    Text(s.fbPerfActive ? String(format: "P99 %.1fms", s.frameP99Ms) : "未采样")
                        .font(.system(size: 9.5, weight: .medium, design: .rounded).monospacedDigit())
                        .foregroundStyle(!s.fbPerfActive ? .white.opacity(0.55) : (s.frameP99Ms > budgetMs * 1.15 ? .orange : .white.opacity(0.8)))
                }
                Canvas { ctx, size in
                    let maxMs = max(budgetMs * 2.0, 16.6)
                    let budgetY = size.height - CGFloat(budgetMs / maxMs) * size.height
                    var ref = Path()
                    ref.move(to: CGPoint(x: 0, y: budgetY))
                    ref.addLine(to: CGPoint(x: size.width, y: budgetY))
                    ctx.stroke(ref, with: .color(.red.opacity(0.65)), style: StrokeStyle(lineWidth: 1, dash: [3, 2]))

                    let n = max(p99s.count, 1)
                    let bw = max((size.width - CGFloat(n - 1) * 1.5) / CGFloat(n), 2)
                    for (i, v) in p99s.enumerated() {
                        let frac = min(max(v / maxMs, 0.04), 1.0)
                        let bh = CGFloat(frac) * size.height
                        let x = CGFloat(i) * (bw + 1.5)
                        let rect = CGRect(x: x, y: size.height - bh, width: bw, height: bh)
                        let col: Color = v > budgetMs * 1.3 ? .red : (v > budgetMs * 1.05 ? .orange : .green)
                        ctx.fill(Path(roundedRect: rect, cornerRadius: 1), with: .color(col.opacity(0.9)))
                    }
                }
                .frame(height: 20)
            }
            .frame(maxWidth: .infinity)

            Rectangle().fill(Color.white.opacity(0.18)).frame(width: 0.75, height: 32)

            // Wi-Fi RX/TX mini sparkline
            VStack(alignment: .leading, spacing: 3) {
                HStack {
                    Text("Wi-Fi")
                        .font(.system(size: 10, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.9))
                    Spacer()
                    Text("↓\(fmtRate(rxKB)) ↑\(fmtRate(txKB))")
                        .font(.system(size: 9, weight: .medium, design: .rounded).monospacedDigit())
                        .foregroundStyle(.white.opacity(0.8))
                        .lineLimit(1)
                }
                OPDDualSparklineView(
                    rx: recent40.map(\.wifiRxKBps),
                    tx: recent40.map(\.wifiTxKBps)
                )
                .frame(height: 20)
            }
            .frame(maxWidth: .infinity)
        }
        .padding(.horizontal, 12)
        .padding(.vertical, 7)
        .glassEffect(.clear.tint(kCCGlassTint), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
    }

    private var healthAndEntryRow: some View {
        HStack(spacing: 6) {
            // 7-channel SMMU LED strip
            HStack(spacing: 3.5) {
                ForEach(0..<kOPDSmmuCbs.count, id: \.self) { i in
                    let cb = kOPDSmmuCbs[i]
                    let fsr: UInt32 = i < s.smmuCbFsr.count ? s.smmuCbFsr[i].uint32Value : 0xFFFF_FFFF
                    let present = OPDTelemetryBridge.smmuFsrIsPresent(fsr)
                    let fault = OPDTelemetryBridge.smmuFsrIsFault(fsr, forCb: Int32(cb))
                    Circle()
                        .fill(!present ? Color.white.opacity(0.32) : (fault ? Color.red : Color.green))
                        .frame(width: fault ? 7.5 : 6, height: fault ? 7.5 : 6)
                        .help("\(kOPDSmmuLabels[i]): FSR=0x\(String(fsr, radix: 16))")
                }
                if s.smmuErrCount > 0 {
                    Text("ERR \(s.smmuErrCount)")
                        .font(.system(size: 9, weight: .bold).monospacedDigit())
                        .foregroundStyle(.red)
                        .lineLimit(1)
                        .fixedSize()
                } else {
                    Text("SMMU")
                        .font(.system(size: 9, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.82))
                        .lineLimit(1)
                        .fixedSize()
                }
            }
            .padding(.horizontal, 8)
            .frame(height: 28)
            .glassEffect(.clear.tint(kCCGlassTint), in: .capsule)

            Spacer(minLength: 2)

            Button {
                onDismiss()
                onOpenMainWindow(.overview)
            } label: {
                Label("完整面板…", systemImage: "gauge.with.dots.needle.67percent")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .fixedSize()
                    .foregroundStyle(.white)
                    .padding(.horizontal, 9)
                    .frame(height: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)

            Button {
                telemetry.requestExportSheet = true
                onDismiss()
                onOpenMainWindow(.overview)
            } label: {
                Image(systemName: "doc.text.below.ecg")
                    .font(.system(size: 11, weight: .semibold))
                    .foregroundStyle(.white)
                    .frame(width: 28, height: 28)
                    .contentShape(Circle())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .circle)
            .help("保存脱敏诊断日志包 (.zip)")

            Button {
                onDismiss()
                onOpenMainWindow(.touch)
            } label: {
                Label("设置…", systemImage: "gearshape.fill")
                    .font(.system(size: 10.5, weight: .semibold))
                    .lineLimit(1)
                    .fixedSize()
                    .foregroundStyle(.white)
                    .padding(.horizontal, 9)
                    .frame(height: 28)
                    .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
        }
    }

    private var rebootRow: some View {
        HStack(spacing: 8) {
            Button {
                onDismiss()
                store.confirmAndReboot(toGbl: false)
            } label: {
                HStack(spacing: 4) {
                    Image(systemName: "arrow.triangle.2.circlepath")
                        .font(.system(size: 10, weight: .semibold))
                    Text("重启到 Android")
                        .font(.system(size: 11, weight: .semibold))
                }
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.26), radius: 2, y: 0.5)
                .frame(maxWidth: .infinity, minHeight: 27)
                .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)

            Button {
                onDismiss()
                store.confirmAndReboot(toGbl: true)
            } label: {
                HStack(spacing: 4) {
                    Image(systemName: "bolt.horizontal.circle")
                        .font(.system(size: 10, weight: .semibold))
                    Text("GBL Fastboot")
                        .font(.system(size: 11, weight: .semibold))
                }
                .foregroundStyle(.white.opacity(0.92))
                .shadow(color: .black.opacity(0.26), radius: 2, y: 0.5)
                .frame(maxWidth: .infinity, minHeight: 27)
                .contentShape(Capsule())
            }
            .buttonStyle(.plain)
            .glassEffect(.clear.tint(kCCGlassTint).interactive(), in: .capsule)
        }
    }

    private func fmtRate(_ kbps: Double) -> String {
        if kbps >= 1024 { return String(format: "%.1fM", kbps / 1024.0) }
        return String(format: "%.0fK", kbps)
    }
}
