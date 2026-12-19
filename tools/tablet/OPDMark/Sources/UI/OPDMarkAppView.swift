// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Native macOS SwiftUI Desktop App Interface.

import SwiftUI
import AppKit
import Charts
import UniformTypeIdentifiers

public struct OPDMarkAppView: View {
    @ObservedObject var runner: BenchmarkRunner
    @State private var selectedMode: BenchmarkMode = .standard
    @State private var selectedCategoryFilter: String = "all"
    @State private var baselineReport: OPDMarkReport? = nil
    @State private var comparison: ReportComparison? = nil
    @State private var statusBanner: String? = nil

    let autoRun: Bool
    let autoMode: BenchmarkMode
    let autoJsonPath: String?
    let autoBaselinePath: String?
    let quitAfterAutoRun: Bool

    public init(
        runner: BenchmarkRunner,
        autoRun: Bool = false,
        autoMode: BenchmarkMode = .standard,
        autoJsonPath: String? = nil,
        autoBaselinePath: String? = nil,
        quitAfterAutoRun: Bool = false
    ) {
        self.runner = runner
        self.autoRun = autoRun
        self.autoMode = autoMode
        self.autoJsonPath = autoJsonPath
        self.autoBaselinePath = autoBaselinePath
        self.quitAfterAutoRun = quitAfterAutoRun
    }

    public var body: some View {
        VStack(spacing: 0) {
            headerBar
            Divider()
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                    if runner.isRunning {
                        liveProgressCard
                    }
                    if let rep = runner.report {
                        summaryHeroCard(report: rep)
                        categoryGridCard(report: rep)
                        if let stress = rep.stress {
                            stressCurveCard(stress: stress)
                        }
                    }
                    resultsTableCard
                }
                .padding(20)
            }
        }
        .frame(minWidth: 960, minHeight: 680)
        .onAppear {
            selectedMode = autoMode
            if let bp = autoBaselinePath, let data = try? Data(contentsOf: URL(fileURLWithPath: bp)),
               let base = try? BenchmarkRunner.decodeReportJSON(data) {
                baselineReport = base
            }
            if autoRun && !runner.isRunning && runner.report == nil {
                startRun()
            }
        }
    }

    // MARK: - Header

    private var headerBar: some View {
        HStack(spacing: 14) {
            VStack(alignment: .leading, spacing: 3) {
                HStack(spacing: 8) {
                    Text("OPDMark")
                        .font(.system(size: 22, weight: .bold, design: .rounded))
                    Text("v1.0")
                        .font(.caption.monospaced())
                        .padding(.horizontal, 6)
                        .padding(.vertical, 2)
                        .background(Color.accentColor.opacity(0.15))
                        .cornerRadius(4)
                    if runner.systemInfo.is_opd2515 {
                        Text("OPD2515 Native macOS")
                            .font(.caption.weight(.semibold))
                            .foregroundColor(.green)
                            .padding(.horizontal, 7)
                            .padding(.vertical, 2)
                            .background(Color.green.opacity(0.14))
                            .cornerRadius(4)
                    }
                }
                Text("\(runner.systemInfo.model_identifier) · \(runner.systemInfo.gpu_name) · \(runner.systemInfo.logical_cpu) CPU · \(runner.systemInfo.memory_bytes / (1024*1024*1024)) GB RAM · \(runner.systemInfo.display_max_fps) Hz")
                    .font(.caption)
                    .foregroundColor(.secondary)
            }

            Spacer()

            Picker("Mode", selection: $selectedMode) {
                Text("Standard (~2m)").tag(BenchmarkMode.standard)
                Text("Stress (~5m)").tag(BenchmarkMode.stress)
            }
            .pickerStyle(.segmented)
            .frame(width: 240)
            .disabled(runner.isRunning)

            Button(action: loadBaselineDialog) {
                Label(baselineReport == nil ? "Baseline..." : "Baseline Loaded", systemImage: "doc.text.magnifyingglass")
            }
            .disabled(runner.isRunning)

            Button(action: exportJsonDialog) {
                Label("Export JSON", systemImage: "square.and.arrow.up")
            }
            .disabled(runner.report == nil || runner.isRunning)

            Button(action: startRun) {
                Label(runner.isRunning ? "Running..." : "Start Suite", systemImage: runner.isRunning ? "hourglass" : "play.fill")
            }
            .buttonStyle(.borderedProminent)
            .disabled(runner.isRunning)
        }
        .padding(.horizontal, 20)
        .padding(.vertical, 12)
        .background(Color(NSColor.windowBackgroundColor))
    }

    // MARK: - Live Progress Card

    private var liveProgressCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                ProgressView(value: runner.progressFraction)
                    .progressViewStyle(.linear)
                Text("\(Int(runner.progressFraction * 100))%")
                    .font(.caption.monospacedDigit())
                    .frame(width: 38, alignment: .trailing)
            }
            HStack {
                Text(runner.currentStatusText)
                    .font(.subheadline.weight(.medium))
                Spacer()
                if let tel = runner.latestTelemetry {
                    HStack(spacing: 12) {
                        Label(tel.thermal_state, systemImage: "thermometer")
                        if let die = tel.die_temp_c {
                            Text(String(format: "Die %.1f°C", die))
                        }
                        if let mw = tel.power_mw, mw != 0 {
                            Text(String(format: "%.2f W", abs(Double(mw)) / 1000.0))
                        }
                        if let smmu = tel.smmu_err_count {
                            Text("SMMU err: \(smmu)")
                                .foregroundColor(smmu == 0 ? .green : .red)
                        }
                        Text(String(format: "Mem %.0f MB", tel.rss_mb))
                    }
                    .font(.caption.monospacedDigit())
                    .foregroundColor(.secondary)
                }
            }
        }
        .padding(14)
        .background(Color(NSColor.controlBackgroundColor))
        .cornerRadius(10)
    }

    // MARK: - Summary Hero Card

    private func summaryHeroCard(report: OPDMarkReport) -> some View {
        let cert = report.summary.certification
        let eff = report.summary.efficiency
        return HStack(spacing: 20) {
            VStack(alignment: .leading, spacing: 6) {
                Text("OVERALL SCORE")
                    .font(.caption.weight(.semibold))
                    .foregroundColor(.secondary)
                HStack(alignment: .firstTextBaseline, spacing: 10) {
                    Text(String(format: "%.0f", report.summary.overall_score))
                        .font(.system(size: 44, weight: .heavy, design: .rounded))
                    Text(cert.grade)
                        .font(.title2.bold())
                        .foregroundColor(cert.verdict == "FAILED" ? .red : .accentColor)
                        .padding(.horizontal, 8)
                        .padding(.vertical, 2)
                        .background((cert.verdict == "FAILED" ? Color.red : Color.accentColor).opacity(0.14))
                        .cornerRadius(6)
                }
                if let comp = comparison {
                    Text(String(format: "%.1f%% of baseline (%@ · %.0f)", comp.overall_ratio_pct, comp.baseline_model, comp.baseline_overall))
                        .font(.subheadline.weight(.medium))
                        .foregroundColor(.accentColor)
                } else {
                    Text("Mode: \(report.mode.rawValue.uppercased()) · Duration: \(String(format: "%.1fs", report.total_duration_s))")
                        .font(.caption)
                        .foregroundColor(.secondary)
                }
            }

            Divider().frame(height: 82)

            VStack(alignment: .leading, spacing: 6) {
                Text("CERTIFICATION")
                    .font(.caption.weight(.semibold))
                    .foregroundColor(.secondary)
                HStack(spacing: 8) {
                    certBadge("HW Accel", ok: cert.hardware_accel_verified)
                    certBadge("Audio 0-Leak", ok: cert.zero_audio_sleep_leak)
                    certBadge("VM 0-Leak", ok: cert.zero_memory_leak)
                    if let smmu = cert.zero_smmu_errors {
                        certBadge("SMMU 0-Err", ok: smmu)
                    }
                }
                Text("PASS \(report.summary.passed_count) · FALLBACK \(report.summary.fallback_count) · SKIP \(report.summary.skip_count) · FAIL \(report.summary.fail_count)")
                    .font(.caption.monospacedDigit())
                    .foregroundColor(.secondary)
            }

            Spacer()

            if eff.avg_power_w != nil || eff.peak_die_temp_c != nil {
                Divider().frame(height: 82)
                VStack(alignment: .trailing, spacing: 4) {
                    Text("EFFICIENCY & THERMAL")
                        .font(.caption.weight(.semibold))
                        .foregroundColor(.secondary)
                    if let spw = eff.score_per_watt, let pw = eff.avg_power_w {
                        Text(String(format: "%.1f pts/W (avg %.2f W)", spw, pw))
                            .font(.subheadline.monospacedDigit().bold())
                    }
                    if let hrs = eff.estimated_light_office_hours {
                        Text(String(format: "Est. Light Office: %.1f h", hrs))
                            .font(.caption.monospacedDigit())
                    }
                    if let die = eff.peak_die_temp_c {
                        Text(String(format: "Peak Die: %.1f°C", die))
                            .font(.caption.monospacedDigit())
                            .foregroundColor(.secondary)
                    }
                }
            }
        }
        .padding(18)
        .background(Color(NSColor.controlBackgroundColor))
        .cornerRadius(12)
    }

    private func certBadge(_ title: String, ok: Bool) -> some View {
        Label(title, systemImage: ok ? "checkmark.seal.fill" : "exclamationmark.triangle.fill")
            .font(.caption.weight(.semibold))
            .foregroundColor(ok ? .green : .orange)
            .padding(.horizontal, 8)
            .padding(.vertical, 4)
            .background((ok ? Color.green : Color.orange).opacity(0.13))
            .cornerRadius(6)
    }

    // MARK: - Category Scores Grid

    private func categoryGridCard(report: OPDMarkReport) -> some View {
        let cols = [GridItem(.adaptive(minimum: 170), spacing: 10)]
        return VStack(alignment: .leading, spacing: 10) {
            Text("Module Scores")
                .font(.headline)
            LazyVGrid(columns: cols, spacing: 10) {
                ForEach(BenchmarkCategory.scoredCategories, id: \.rawValue) { cat in
                    if let sc = report.summary.category_scores[cat.rawValue] {
                        let ratio = comparison?.category_ratios_pct[cat.rawValue]
                        VStack(alignment: .leading, spacing: 4) {
                            Text(cat.displayName)
                                .font(.caption)
                                .foregroundColor(.secondary)
                                .lineLimit(1)
                            HStack(alignment: .firstTextBaseline) {
                                Text(String(format: "%.0f", sc))
                                    .font(.title3.bold().monospacedDigit())
                                Spacer()
                                if let r = ratio {
                                    Text(String(format: "%.0f%%", r))
                                        .font(.caption.monospacedDigit().bold())
                                        .foregroundColor(r >= 70 ? .green : .orange)
                                }
                            }
                        }
                        .padding(10)
                        .background(Color(NSColor.windowBackgroundColor))
                        .cornerRadius(8)
                    }
                }
            }
        }
        .padding(14)
        .background(Color(NSColor.controlBackgroundColor))
        .cornerRadius(10)
    }

    // MARK: - Stress Curves

    private func stressCurveCard(stress: StressSummary) -> some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Text("Thermal Steady-State Stability")
                    .font(.headline)
                Spacer()
                Text(String(format: "Overall Stability: %.1f%%", stress.overall_stability_pct))
                    .font(.subheadline.bold().monospacedDigit())
                    .foregroundColor(stress.overall_stability_pct >= 85 ? .green : .orange)
            }
            HStack(spacing: 12) {
                if let cpu = stress.cpu_track { trackChart(cpu) }
                if let gpu = stress.gpu_track { trackChart(gpu) }
                if let dual = stress.dual_track { trackChart(dual) }
            }
        }
        .padding(14)
        .background(Color(NSColor.controlBackgroundColor))
        .cornerRadius(10)
    }

    private func trackChart(_ track: StressTrackResult) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            Text("\(track.name) (\(String(format: "%.1f%%", track.stability_pct)))")
                .font(.caption.weight(.semibold))
                .lineLimit(1)
            Chart(track.samples, id: \.window_index) { s in
                LineMark(
                    x: .value("Window", s.elapsed_s),
                    y: .value(track.unit, s.throughput)
                )
                .interpolationMethod(.catmullRom)
            }
            .frame(height: 110)
        }
        .padding(10)
        .background(Color(NSColor.windowBackgroundColor))
        .cornerRadius(8)
    }

    // MARK: - Detailed Results Table

    private var filteredResults: [BenchmarkItemResult] {
        let src = runner.report?.results ?? runner.liveResults
        if selectedCategoryFilter == "all" { return src }
        return src.filter { $0.category == selectedCategoryFilter }
    }

    private var resultsTableCard: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Text("Detailed Test Results (\(filteredResults.count))")
                    .font(.headline)
                Spacer()
                Picker("Category", selection: $selectedCategoryFilter) {
                    Text("All Modules").tag("all")
                    ForEach(BenchmarkCategory.allCases, id: \.rawValue) { cat in
                        Text(cat.displayName).tag(cat.rawValue)
                    }
                }
                .frame(width: 220)
            }

            if filteredResults.isEmpty {
                Text("Click 'Start Suite' to execute all 10 hardware API modules unattended (zero popups, zero external peripherals required).")
                    .font(.subheadline)
                    .foregroundColor(.secondary)
                    .padding(.vertical, 24)
            } else {
                VStack(spacing: 4) {
                    ForEach(filteredResults) { item in
                        HStack(spacing: 10) {
                            statusPill(item.status)
                                .frame(width: 78, alignment: .leading)
                            VStack(alignment: .leading, spacing: 2) {
                                Text(item.name)
                                    .font(.subheadline.weight(.medium))
                                Text(item.notes)
                                    .font(.caption)
                                    .foregroundColor(.secondary)
                                    .lineLimit(2)
                            }
                            Spacer()
                            if !item.checksum.isEmpty {
                                Text(String(item.checksum.prefix(12)))
                                    .font(.caption2.monospaced())
                                    .foregroundColor(.secondary)
                            }
                            Text(String(format: "%.1f", item.score))
                                .font(.subheadline.bold().monospacedDigit())
                                .frame(width: 66, alignment: .trailing)
                            Text(String(format: "%.2fs", item.duration_s))
                                .font(.caption.monospacedDigit())
                                .foregroundColor(.secondary)
                                .frame(width: 52, alignment: .trailing)
                        }
                        .padding(.horizontal, 10)
                        .padding(.vertical, 6)
                        .background(Color(NSColor.windowBackgroundColor))
                        .cornerRadius(6)
                    }
                }
            }
            if let banner = statusBanner {
                Text(banner)
                    .font(.caption)
                    .foregroundColor(.secondary)
            }
        }
        .padding(14)
        .background(Color(NSColor.controlBackgroundColor))
        .cornerRadius(10)
    }

    private func statusPill(_ status: BenchmarkStatus) -> some View {
        let col: Color
        switch status {
        case .pass: col = .green
        case .fallback: col = .orange
        case .skip: col = .gray
        case .fail: col = .red
        }
        return Text(status.rawValue)
            .font(.caption2.bold().monospaced())
            .foregroundColor(col)
            .padding(.horizontal, 6)
            .padding(.vertical, 2)
            .background(col.opacity(0.15))
            .cornerRadius(4)
    }

    // MARK: - Actions

    private func startRun() {
        var cfg = RunConfiguration()
        cfg.mode = selectedMode
        runner.runAsync(config: cfg) { rep in
            if let base = baselineReport {
                comparison = ScoringEngine.compare(current: rep, baseline: base)
            }
            if let outPath = autoJsonPath, let data = try? BenchmarkRunner.encodeReportJSON(rep) {
                try? FileManager.default.createDirectory(at: URL(fileURLWithPath: outPath).deletingLastPathComponent(), withIntermediateDirectories: true)
                try? data.write(to: URL(fileURLWithPath: outPath))
                statusBanner = "Saved JSON report to \(outPath)"
            }
            if quitAfterAutoRun {
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.5) {
                    NSApp.terminate(nil)
                }
            }
        }
    }

    private func loadBaselineDialog() {
        let panel = NSOpenPanel()
        panel.allowedContentTypes = [.json]
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        if panel.runModal() == .OK, let url = panel.url,
           let data = try? Data(contentsOf: url),
           let base = try? BenchmarkRunner.decodeReportJSON(data) {
            baselineReport = base
            if let cur = runner.report {
                comparison = ScoringEngine.compare(current: cur, baseline: base)
            }
            statusBanner = "Loaded baseline: \(base.system_info.model_identifier) (overall \(String(format: "%.1f", base.summary.overall_score)))"
        }
    }

    private func exportJsonDialog() {
        guard let rep = runner.report, let data = try? BenchmarkRunner.encodeReportJSON(rep) else { return }
        let panel = NSSavePanel()
        panel.allowedContentTypes = [.json]
        panel.nameFieldStringValue = "opdmark-\(rep.system_info.model_identifier)-\(rep.mode.rawValue).json"
        if panel.runModal() == .OK, let url = panel.url {
            try? data.write(to: url)
            statusBanner = "Exported report to \(url.path)"
        }
    }
}
