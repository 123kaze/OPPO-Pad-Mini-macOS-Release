// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M4.2: Professional Hardware Monitor View ("硬件总览")
// Native SwiftUI Gauge + Swift Charts + Canvas (zero 3rd-party deps, Metal-accelerated).
// Adapts automatically to macOS Light and Dark Liquid Glass appearances.

import Charts
import SwiftUI

@available(macOS 26.0, *)
struct OPDHardwareMonitorView: View {
    @ObservedObject var telemetry: OPDTelemetryStore

    @State private var hoveredTsensIdx: Int? = nil

    private var s: OPDCoreTelemetrySample { telemetry.sample }
    private var history: [OPDTelemetryHistoryPoint] { telemetry.history }
    private var budgetMs: Double { 1000.0 / Double(max(Int(s.dpuRefreshHz), 60)) }

    var body: some View {
        ScrollView {
            VStack(spacing: 14) {
                HStack(spacing: 10) {
                    Text("实时遥测 · \(s.dpuRefreshHz) Hz")
                        .font(.caption.weight(.medium).monospacedDigit())
                        .foregroundStyle(.secondary)
                    Spacer()
                    Picker("时间窗", selection: $telemetry.historyWindow) {
                        ForEach(OPDHistoryWindow.allCases) { w in
                            Text(w.label).tag(w)
                        }
                    }
                    .pickerStyle(.segmented)
                    .labelsHidden()
                    .frame(width: 148)
                }
                if !s.kernelAvailable {
                    kernelUnavailableBanner
                }
                // Row 1: 4 Circular Capacity Gauges
                row1Gauges
                // Row 2: CPU 8-Core Matrix + PSCI | TSENS 49-Sensor Heatmap
                row2CpuAndThermal
                // Row 3: Frame Pacing Strip | Wi-Fi RX/TX & BT IBS
                row3FrameAndWireless
                // Row 4: ADSP Sensors + IMU Level | UFS / Iris 4 / Audio
                row4SensorsAndMedia
                // Row 5: SMMU 7-Channel LED Ledger + Dynamic Subsystem Auto-Discovery
                row5SmmuAndSubsystems
            }
            .padding(16)
        }
    }

    private var kernelUnavailableBanner: some View {
        HStack(spacing: 8) {
            Image(systemName: "info.circle.fill")
                .foregroundStyle(.orange)
            Text("当前未检测到 kern.opd2515.telemetry 内核节点（仅展示用户态 CPU 与网卡指标）。")
                .font(.callout)
                .foregroundStyle(.secondary)
            Spacer()
        }
        .padding(12)
        .opdMonitorCard(cornerRadius: 14)
    }

    // MARK: - Row 1: 4 Overview Gauges

    private var row1Gauges: some View {
        let cpuPct = s.cpuTotalUsage * 100.0
        let gpuPct = Double(s.gpuBusyPct)
        let powerW = abs(Double(s.powerMw)) / 1000.0
        let tempC = max(s.tsensMaxC, 0)

        return LazyVGrid(columns: Array(repeating: GridItem(.flexible(), spacing: 12), count: 4), spacing: 12) {
            gaugeCard(
                title: "Oryon 8 核",
                subtitle: "P \(s.cpuPerfMhz) / X \(s.cpuPrimeMhz) MHz",
                value: cpuPct,
                maxValue: 100,
                centerText: String(format: "%.0f%%", cpuPct),
                tint: gradientFor(value: cpuPct, warn: 70, crit: 90, base: .blue)
            )
            gaugeCard(
                title: "Adreno 829",
                subtitle: s.gpuUp ? "\(s.gpuMhz) MHz · IFPC \(s.gpuIfpcPct)%" : "OFF",
                value: gpuPct,
                maxValue: 100,
                centerText: String(format: "%.0f%%", gpuPct),
                tint: gradientFor(value: gpuPct, warn: 75, crit: 92, base: .mint)
            )
            gaugeCard(
                title: "整机功耗",
                subtitle: s.chgSusp ? "独立电池 · 基准 4.0W" : "SOC \(s.socPct)% · \(s.ibatMa) mA",
                value: min(powerW, 8.0),
                maxValue: 8.0,
                centerText: String(format: "%.1fW", powerW),
                tint: gradientFor(value: powerW, warn: 4.0, crit: 6.5, base: .green)
            )
            gaugeCard(
                title: "TSENS 峰值",
                subtitle: s.tsensHotIdx < 49 ? OPDTelemetryBridge.tsensSensorName(at: Int(s.tsensHotIdx)) : "警戒 85°C",
                value: min(tempC, 100),
                maxValue: 100,
                centerText: s.tsensMaxC > -50 ? String(format: "%.0f°", tempC) : "--",
                tint: gradientFor(value: tempC, warn: 70, crit: 85, base: .orange)
            )
        }
    }

    private func gaugeCard(title: String, subtitle: String, value: Double, maxValue: Double, centerText: String, tint: Color) -> some View {
        VStack(spacing: 8) {
            Gauge(value: min(max(value, 0), maxValue), in: 0...maxValue) {
                EmptyView()
            } currentValueLabel: {
                Text(centerText)
                    .font(.system(size: 13, weight: .bold, design: .rounded).monospacedDigit())
            }
            .gaugeStyle(.accessoryCircularCapacity)
            .tint(tint)
            .scaleEffect(1.18)
            .frame(height: 58)

            VStack(spacing: 2) {
                Text(title)
                    .font(.subheadline.weight(.semibold))
                    .lineLimit(1)
                Text(subtitle)
                    .font(.caption2.monospacedDigit())
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
            }
        }
        .frame(maxWidth: .infinity)
        .padding(.vertical, 12)
        .padding(.horizontal, 8)
        .opdMonitorCard(cornerRadius: 16)
    }

    // MARK: - Row 2: CPU 8-Core Matrix + PSCI | TSENS 49-Sensor Heatmap

    private var row2CpuAndThermal: some View {
        let cols = [GridItem(.adaptive(minimum: 320), spacing: 12, alignment: .top)]
        return LazyVGrid(columns: cols, spacing: 12) {
            // Left: CPU 8-core + PSCI stacked bar
            VStack(alignment: .leading, spacing: 10) {
                cardHeader("CPU & PSCI 能效", icon: "cpu", trailing: s.freqGovOn ? "DVFS ON · 压级 \(s.thermalPressure)" : "DVFS OFF")

                let cores = s.cpuCoreUsage.map(\.doubleValue)
                let count = max(min(cores.count, 8), 8)
                HStack(alignment: .bottom, spacing: 6) {
                    ForEach(0..<count, id: \.self) { i in
                        let usage = i < cores.count ? cores[i] : 0
                        let isPrime = i >= 6
                        VStack(spacing: 3) {
                            Text(String(format: "%.0f", usage * 100))
                                .font(.system(size: 9, weight: .medium).monospacedDigit())
                                .foregroundStyle(.secondary)
                            GeometryReader { geo in
                                ZStack(alignment: .bottom) {
                                    RoundedRectangle(cornerRadius: 4)
                                        .fill(Color.primary.opacity(0.08))
                                    RoundedRectangle(cornerRadius: 4)
                                        .fill(isPrime ? Color.purple : Color.blue)
                                        .frame(height: max(geo.size.height * CGFloat(usage), 3))
                                }
                            }
                            .frame(height: 76)
                            Text(isPrime ? "X\(i)" : "P\(i)")
                                .font(.system(size: 10, weight: .semibold).monospacedDigit())
                                .foregroundStyle(isPrime ? .purple : .blue)
                        }
                        .frame(maxWidth: .infinity)
                    }
                }

                // 100% PSCI C-State Stacked Residency Bar
                let c4 = Int(s.c4Pct)
                let cl5 = Int(s.cl5Pct)
                let wfi = Int(s.wfiPct)
                let active = max(0, 100 - min(100, c4 + cl5 + wfi))
                VStack(alignment: .leading, spacing: 4) {
                    Text("PSCI 驻留占比（fail=\(s.idleFailCnt)）")
                        .font(.caption2.weight(.semibold))
                        .foregroundStyle(.secondary)
                    GeometryReader { geo in
                        let w = max(geo.size.width, 10)
                        HStack(spacing: 1) {
                            if c4 > 0 { Rectangle().fill(Color.green).frame(width: w * CGFloat(c4) / 100) }
                            if cl5 > 0 { Rectangle().fill(Color.mint).frame(width: w * CGFloat(cl5) / 100) }
                            if wfi > 0 { Rectangle().fill(Color.blue.opacity(0.65)).frame(width: w * CGFloat(wfi) / 100) }
                            if active > 0 { Rectangle().fill(Color.orange).frame(width: w * CGFloat(active) / 100) }
                        }
                        .clipShape(Capsule())
                    }
                    .frame(height: 8)
                    HStack(spacing: 10) {
                        legendDot(.green, "C4 \(c4)%")
                        legendDot(.mint, "CL5 \(cl5)%")
                        legendDot(.blue.opacity(0.65), "WFI \(wfi)%")
                        legendDot(.orange, "Act \(active)%")
                    }
                    .font(.caption2.monospacedDigit())
                    .foregroundStyle(.secondary)
                }

                // Battery Power Mini Area Chart
                if history.count >= 2 {
                    VStack(alignment: .leading, spacing: 3) {
                        HStack {
                            Text("整机功耗趋势")
                                .font(.caption2.weight(.semibold))
                                .foregroundStyle(.secondary)
                            Spacer()
                            Text(String(format: "%.2f W · %.2fV", abs(Double(s.powerMw)) / 1000.0, Double(s.vbatMv) / 1000.0))
                                .font(.caption2.monospacedDigit())
                                .foregroundStyle(.secondary)
                        }
                        OPDSparklineView(values: history.map(\.powerW), color: .green, minVal: 0, maxVal: nil)
                            .frame(height: 36)
                    }
                }
            }
            .padding(14)
            .frame(maxWidth: .infinity)
            .opdMonitorCard(cornerRadius: 16)

            // Right: TSENS 5-zone bars + 7x7 heatmap
            VStack(alignment: .leading, spacing: 10) {
                let hoverTxt: String = {
                    if let idx = hoveredTsensIdx, idx < s.tsensSensorsC.count {
                        return "\(OPDTelemetryBridge.tsensSensorName(at: idx)): \(String(format: "%.1f°C", s.tsensSensorsC[idx].doubleValue))"
                    }
                    return "\(s.tsensValidCount)/49 有效"
                }()
                cardHeader("TSENS 49 路温控", icon: "thermometer.medium", trailing: hoverTxt)

                let vals = s.tsensSensorsC.map(\.doubleValue)
                let cpuMax = sliceMax(vals, 0..<28)
                let gpuMax = sliceMax(vals, 33..<41)
                let ddrVal = vals.count > 41 ? vals[41] : -100
                let nspMax = sliceMax(vals, 28..<33)
                let batVal = s.batValid ? s.batTempC : -100

                HStack(alignment: .top, spacing: 12) {
                    VStack(spacing: 7) {
                        zoneTempBar("CPU", temp: cpuMax)
                        zoneTempBar("GPU", temp: gpuMax)
                        zoneTempBar("DDR", temp: ddrVal)
                        zoneTempBar("NSP", temp: nspMax)
                        zoneTempBar("电池", temp: batVal, maxScale: 60)
                    }
                    .frame(maxWidth: .infinity)

                    // 7x7 TSENS 49-sensor heatmap grid
                    LazyVGrid(columns: Array(repeating: GridItem(.fixed(20), spacing: 3), count: 7), spacing: 3) {
                        ForEach(0..<49, id: \.self) { idx in
                            let t = idx < vals.count ? vals[idx] : -100
                            let valid = t > -50 && t < 160
                            RoundedRectangle(cornerRadius: 4)
                                .fill(valid ? thermalColor(t) : Color.primary.opacity(0.08))
                                .frame(width: 20, height: 20)
                                .overlay(
                                    RoundedRectangle(cornerRadius: 4)
                                        .strokeBorder(hoveredTsensIdx == idx ? Color.primary : Color.clear, lineWidth: 1.5)
                                )
                                .onHover { inside in
                                    hoveredTsensIdx = inside ? idx : (hoveredTsensIdx == idx ? nil : hoveredTsensIdx)
                                }
                                .help(valid ? "\(OPDTelemetryBridge.tsensSensorName(at: idx)): \(String(format: "%.1f °C", t))" : "无效探头")
                        }
                    }
                }
            }
            .padding(14)
            .frame(maxWidth: .infinity)
            .opdMonitorCard(cornerRadius: 16)
        }
    }

    private func zoneTempBar(_ label: String, temp: Double, maxScale: Double = 100) -> some View {
        let valid = temp > -50 && temp < 160
        let frac = valid ? CGFloat(min(max((temp - 20) / (maxScale - 20), 0.05), 1.0)) : 0
        return VStack(alignment: .leading, spacing: 2) {
            HStack {
                Text(label).font(.caption2.weight(.medium)).lineLimit(1)
                Spacer()
                Text(valid ? String(format: "%.1f°C", temp) : "--")
                    .font(.caption2.weight(.semibold).monospacedDigit())
                    .foregroundStyle(valid ? thermalColor(temp) : .secondary)
                    .lineLimit(1)
                    .fixedSize()
            }
            GeometryReader { geo in
                ZStack(alignment: .leading) {
                    Capsule().fill(Color.primary.opacity(0.10)).frame(height: 6)
                    if valid {
                        Capsule().fill(thermalColor(temp)).frame(width: geo.size.width * frac, height: 6)
                    }
                }
            }
            .frame(height: 6)
        }
    }

    // MARK: - Row 3: 120Hz Frame Pacing | Wi-Fi & BT

    private var row3FrameAndWireless: some View {
        let cols = [GridItem(.adaptive(minimum: 320), spacing: 12, alignment: .top)]
        return LazyVGrid(columns: cols, spacing: 12) {
            // Frame pacing chart
            VStack(alignment: .leading, spacing: 8) {
                HStack(spacing: 6) {
                    Label("\(s.dpuRefreshHz) Hz 帧步调", systemImage: "waveform.path.ecg")
                        .font(.subheadline.weight(.semibold))
                        .lineLimit(1)
                    Spacer(minLength: 4)
                    if s.kernelAvailable {
                        Button {
                            telemetry.setFbPerfDeep(!telemetry.fbPerfDeep)
                        } label: {
                            Text(s.fbPerfFull ? "深度" : (s.fbPerfActive ? "轻量" : "未采样"))
                                .font(.system(size: 9.5, weight: .semibold))
                                .padding(.horizontal, 6)
                                .padding(.vertical, 2)
                                .background(
                                    (s.fbPerfFull ? Color.purple.opacity(0.20) : (s.fbPerfActive ? Color.green.opacity(0.18) : Color.secondary.opacity(0.16))),
                                    in: Capsule()
                                )
                                .foregroundStyle(s.fbPerfFull ? .purple : (s.fbPerfActive ? .green : .secondary))
                        }
                        .buttonStyle(.plain)
                        .help("切换轻量模式（仅 FPS/P50/P99，近零开销）与深度模式（含去重帧率 dFPS 与输入延迟 in2p）")
                    }
                    Text(String(format: "预算 %.2fms · ovl=%u", budgetMs, s.scanOvl))
                        .font(.caption.monospacedDigit())
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
                if s.fbPerfActive {
                    Chart {
                        RuleMark(y: .value("预算", budgetMs))
                            .foregroundStyle(.red.opacity(0.75))
                            .lineStyle(StrokeStyle(lineWidth: 1, dash: [4, 3]))
                        ForEach(Array(history.suffix(60).enumerated()), id: \.offset) { idx, pt in
                            let col: Color = pt.frameP99Ms > budgetMs * 1.3 ? .red : (pt.frameP99Ms > budgetMs * 1.05 ? .orange : .green)
                            BarMark(
                                x: .value("t", idx),
                                y: .value("ms", pt.frameP99Ms)
                            )
                            .foregroundStyle(col)
                        }
                    }
                    .chartXAxis(.hidden)
                    .chartYScale(domain: 0...max(budgetMs * 2.2, (history.suffix(60).map(\.frameP99Ms).max() ?? 16.0)))
                    .frame(height: 88)
                } else {
                    ZStack {
                        RoundedRectangle(cornerRadius: 8, style: .continuous)
                            .fill(Color.primary.opacity(0.04))
                        Text("帧步调采样未开启（需要内核 kern.opd2515.fb_perf 或串口 fb perf reset）")
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                            .multilineTextAlignment(.center)
                            .padding(.horizontal, 12)
                    }
                    .frame(height: 88)
                }

                HStack(spacing: 4) {
                    metricPill("P50", s.fbPerfActive ? String(format: "%.2fms", s.frameP50Ms) : "--")
                    metricPill("P99", s.fbPerfActive ? String(format: "%.2fms", s.frameP99Ms) : "--")
                    metricPill("FPS", s.fbPerfActive ? String(format: "%.1f", s.fps) : "--")
                    metricPill("dFPS", s.fbPerfFull ? String(format: "%.1f", s.distinctFps) : "--")
                    metricPill("in2p", s.fbPerfFull ? String(format: "%.1fms", s.in2photonP95Ms) : "--")
                }
            }
            .padding(14)
            .frame(maxWidth: .infinity)
            .opdMonitorCard(cornerRadius: 16)

            // Wi-Fi & Bluetooth
            wifiAndBtCard
        }
    }

    private var wifiAndBtCard: some View {
        let wifi = telemetry.subsys(id: "wifi")
        let bt = telemetry.subsys(id: "bt")
        return VStack(alignment: .leading, spacing: 8) {
                cardHeader("WCN7750 无线 & 蓝牙", icon: "wifi",
                           trailing: String(format: "↓%@ ↑%@", fmtRate(s.wifiRxBps / 1024), fmtRate(s.wifiTxBps / 1024)))
                Chart {
                    ForEach(Array(history.suffix(60).enumerated()), id: \.offset) { idx, pt in
                        AreaMark(x: .value("t", idx), y: .value("RX", pt.wifiRxKBps))
                            .foregroundStyle(.blue.opacity(0.25))
                        LineMark(x: .value("t", idx), y: .value("RX", pt.wifiRxKBps))
                            .foregroundStyle(.blue)
                        LineMark(x: .value("t", idx), y: .value("TX", pt.wifiTxKBps))
                            .foregroundStyle(.purple)
                    }
                }
                .chartXAxis(.hidden)
                .frame(height: 88)

                HStack {
                    legendDot(.blue, "RX")
                    legendDot(.purple, "TX")
                    Spacer()
                    Text(wifi?.summary ?? "Wi-Fi 等待数据")
                        .font(.caption2.monospacedDigit())
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
                if let bt {
                    Text("蓝牙：\(bt.summary)")
                        .font(.caption2.monospacedDigit())
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                }
            }
            .padding(14)
            .frame(maxWidth: .infinity)
            .opdMonitorCard(cornerRadius: 16)
    }

    // MARK: - Row 4: ADSP Sensors + IMU Level | UFS / Iris 4 / Audio

    private var row4SensorsAndMedia: some View {
        let cols = [GridItem(.adaptive(minimum: 320), spacing: 12, alignment: .top)]
        return LazyVGrid(columns: cols, spacing: 12) {
            VStack(alignment: .leading, spacing: 10) {
                cardHeader("ADSP 传感器与 RTC", icon: "gyroscope", trailing: s.rtcValid ? "RTC 已校时" : "RTC 未校时")
                HStack(spacing: 14) {
                    // IMU Spirit-Level Bubble
                    imuBubbleView
                        .frame(width: 72, height: 72)

                    VStack(alignment: .leading, spacing: 6) {
                        HStack {
                            Image(systemName: s.alsAutoOn ? "sun.max.fill" : "sun.max")
                                .foregroundStyle(.orange)
                            Text("ALS 光感：\(s.alsLux >= 0 ? "\(s.alsLux) lux" : "--") → 背光 \(s.blPct)%")
                                .font(.caption.monospacedDigit())
                        }
                        HStack {
                            Image(systemName: s.hallClosed ? "book.closed.fill" : "book.fill")
                                .foregroundStyle(s.hallClosed ? .orange : .green)
                            Text("霍尔皮套：\(s.hallClosed ? "合盖" : "展开")（\(s.hallEnable ? "已启用" : "已关")）")
                                .font(.caption)
                        }
                        HStack {
                            Image(systemName: "clock.badge.checkmark")
                                .foregroundStyle(s.rtcValid ? .green : .secondary)
                            Text("IMU 方向：\((0...3).contains(s.imuOrient) ? "\(Int(s.imuOrient) * 90)°" : "未知") · ACC [\(s.accelX), \(s.accelY), \(s.accelZ)]")
                                .font(.caption2.monospacedDigit())
                                .foregroundStyle(.secondary)
                                .lineLimit(1)
                        }
                    }
                }
            }
            .padding(14)
            .frame(maxWidth: .infinity)
            .opdMonitorCard(cornerRadius: 16)

            VStack(alignment: .leading, spacing: 10) {
                cardHeader("UFS 4.0 · Iris 4 · 音频", icon: "internaldrive", trailing: "QD=16")
                compactSubsysRow(icon: "internaldrive.fill", color: .blue, entry: telemetry.subsys(id: "ufs"), fallback: "UFS 4.0 等待数据")
                compactSubsysRow(icon: "film.fill", color: .purple, entry: telemetry.subsys(id: "video"), fallback: "Iris 4 等待数据")
                compactSubsysRow(icon: "hifispeaker.2.fill", color: .green, entry: telemetry.subsys(id: "audio"), fallback: "ADSP 音频等待数据")
            }
            .padding(14)
            .frame(maxWidth: .infinity)
            .opdMonitorCard(cornerRadius: 16)
        }
    }

    private var imuBubbleView: some View {
        Canvas { ctx, size in
            let r = min(size.width, size.height) * 0.48
            let center = CGPoint(x: size.width * 0.5, y: size.height * 0.5)
            ctx.stroke(Path(ellipseIn: CGRect(x: center.x - r, y: center.y - r, width: r * 2, height: r * 2)),
                       with: .color(.secondary.opacity(0.35)), lineWidth: 1.5)
            let innerR = r * 0.45
            ctx.stroke(Path(ellipseIn: CGRect(x: center.x - innerR, y: center.y - innerR, width: innerR * 2, height: innerR * 2)),
                       with: .color(.secondary.opacity(0.22)), lineWidth: 1)

            // Normalize accel (9806 mm/s^2 ~= 1g)
            let nx = min(max(Double(s.accelX) / 9806.0, -1.0), 1.0)
            let ny = min(max(Double(s.accelY) / 9806.0, -1.0), 1.0)
            let dist = hypot(nx, ny)
            let scale = dist > 1.0 ? (1.0 / dist) : 1.0
            let bx = center.x + CGFloat(nx * scale) * (r - 9)
            let by = center.y - CGFloat(ny * scale) * (r - 9)
            let isLevel = dist < 0.08
            ctx.fill(Path(ellipseIn: CGRect(x: bx - 8, y: by - 8, width: 16, height: 16)),
                     with: .color(isLevel ? .green : .blue))
        }
    }

    private func compactSubsysRow(icon: String, color: Color, entry: OPDSubsysEntry?, fallback: String) -> some View {
        HStack(spacing: 8) {
            Image(systemName: icon)
                .foregroundStyle(color)
                .frame(width: 18)
            Text(entry?.summary ?? fallback)
                .font(.caption.monospacedDigit())
                .lineLimit(1)
            Spacer()
            if let entry {
                healthBadge(entry.health)
            }
        }
    }

    // MARK: - Row 5: SMMU 7-Channel LED Ledger + Dynamic Subsystem Auto-Discovery

    private var row5SmmuAndSubsystems: some View {
        let sortedSubs = telemetry.subsystems.sorted { a, b in
            let af = a.health == 2 ? 0 : (a.health == 1 ? 1 : 2)
            let bf = b.health == 2 ? 0 : (b.health == 1 ? 1 : 2)
            if af != bf { return af < bf }
            return a.subsysId < b.subsysId
        }
        return VStack(alignment: .leading, spacing: 10) {
            cardHeader("SMMU 7 路总账 & 子系统自动发现",
                       icon: "shield.checkered",
                       trailing: "错误=\(s.smmuErrCount) · 已注册 \(telemetry.subsystems.count)/32 · 新 .ips=\(s.newIpsCount)")

            // 7-channel SMMU LED capsules
            HStack(spacing: 8) {
                ForEach(0..<kOPDSmmuCbs.count, id: \.self) { i in
                    let cb = kOPDSmmuCbs[i]
                    let fsr: UInt32 = i < s.smmuCbFsr.count ? s.smmuCbFsr[i].uint32Value : 0xFFFF_FFFF
                    let present = OPDTelemetryBridge.smmuFsrIsPresent(fsr)
                    let fault = OPDTelemetryBridge.smmuFsrIsFault(fsr, forCb: Int32(cb))
                    HStack(spacing: 5) {
                        Circle()
                            .fill(!present ? Color.secondary.opacity(0.35) : (fault ? Color.red : Color.green))
                            .frame(width: 8, height: 8)
                        Text(kOPDSmmuLabels[i])
                            .font(.caption.weight(.semibold).monospacedDigit())
                        if fault {
                            Text("0x\(String(fsr, radix: 16))")
                                .font(.caption2.monospacedDigit())
                                .foregroundStyle(.red)
                        }
                    }
                    .padding(.horizontal, 10)
                    .padding(.vertical, 5)
                    .background((fault ? Color.red.opacity(0.18) : Color.primary.opacity(0.06)), in: Capsule())
                }
                Spacer(minLength: 0)
            }

            if sortedSubs.isEmpty {
                Text("暂无已注册子系统（请确认内核已启用 Opd2515HwMon）。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            } else {
                LazyVGrid(columns: [GridItem(.adaptive(minimum: 220), spacing: 10)], spacing: 10) {
                    ForEach(sortedSubs, id: \.subsysId) { e in
                        VStack(alignment: .leading, spacing: 4) {
                            HStack {
                                Text(e.name)
                                    .font(.caption.weight(.semibold))
                                    .lineLimit(1)
                                Spacer()
                                healthBadge(e.health)
                            }
                            Text(e.summary)
                                .font(.caption2.monospacedDigit())
                                .foregroundStyle(.secondary)
                                .lineLimit(2)
                            if e.health == 2 && e.faultUptimeMs > 0 {
                                Text("Fault @ \(String(format: "%.1fs", Double(e.faultUptimeMs) / 1000.0)) · CB\(e.smmuCb) 0x\(String(e.smmuFsr, radix: 16))")
                                    .font(.system(size: 10, weight: .semibold).monospacedDigit())
                                    .foregroundStyle(.red)
                            }
                        }
                        .padding(10)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .background((e.health == 2 ? Color.red.opacity(0.14) : Color.primary.opacity(0.05)),
                                    in: RoundedRectangle(cornerRadius: 12, style: .continuous))
                    }
                }
            }
        }
        .padding(14)
        .opdMonitorCard(cornerRadius: 16)
    }

    // MARK: - Helpers

    private func cardHeader(_ title: String, icon: String, trailing: String) -> some View {
        HStack {
            Label(title, systemImage: icon)
                .font(.subheadline.weight(.semibold))
            Spacer()
            Text(trailing)
                .font(.caption.monospacedDigit())
                .foregroundStyle(.secondary)
                .lineLimit(1)
        }
    }

    private func legendDot(_ color: Color, _ label: String) -> some View {
        HStack(spacing: 3) {
            Circle().fill(color).frame(width: 6, height: 6)
            Text(label).lineLimit(1).fixedSize()
        }
    }

    private func metricPill(_ k: String, _ v: String) -> some View {
        HStack(spacing: 3) {
            Text(k).foregroundStyle(.secondary)
            Text(v).fontWeight(.semibold).monospacedDigit()
        }
        .font(.caption2)
        .lineLimit(1)
        .minimumScaleFactor(0.8)
        .padding(.horizontal, 7)
        .padding(.vertical, 3)
        .background(Color.primary.opacity(0.06), in: Capsule())
    }

    private func healthBadge(_ h: UInt8) -> some View {
        let (txt, col): (String, Color) = {
            switch h {
            case 0: return ("OK", .green)
            case 1: return ("WARN", .orange)
            case 2: return ("FAULT", .red)
            case 3: return ("SLEEP", .mint)
            default: return ("OFF", .secondary)
            }
        }()
        return Text(txt)
            .font(.system(size: 9.5, weight: .bold))
            .foregroundStyle(col)
            .padding(.horizontal, 6)
            .padding(.vertical, 2)
            .background(col.opacity(0.16), in: Capsule())
    }

    private func gradientFor(value: Double, warn: Double, crit: Double, base: Color) -> Color {
        if value >= crit { return .red }
        if value >= warn { return .orange }
        return base
    }

    private func thermalColor(_ c: Double) -> Color {
        if c >= 85 { return .red }
        if c >= 70 { return .orange }
        if c >= 55 { return .yellow }
        if c >= 40 { return .green }
        return .blue
    }

    private func sliceMax(_ arr: [Double], _ range: Range<Int>) -> Double {
        var best = -100.0
        for i in range where i < arr.count {
            let v = arr[i]
            if v > -50 && v < 160 && v > best { best = v }
        }
        return best
    }

    private func fmtRate(_ kbps: Double) -> String {
        if kbps >= 1024 { return String(format: "%.1f MB/s", kbps / 1024.0) }
        return String(format: "%.0f KB/s", kbps)
    }
}

/// Lightweight native macOS card chrome for scrolling monitor content.
/// Avoids spawning 11 live CABackdropLayer GPU blur passes inside ScrollView
/// (reserving Liquid Glass for window sidebar & toolbar chrome per macOS 27 HIG).
private extension View {
    func opdMonitorCard(cornerRadius: CGFloat) -> some View {
        let shape = RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
        return self
            .background(Color.primary.opacity(0.055), in: shape)
            .overlay(shape.strokeBorder(Color.primary.opacity(0.09), lineWidth: 0.75))
    }
}
