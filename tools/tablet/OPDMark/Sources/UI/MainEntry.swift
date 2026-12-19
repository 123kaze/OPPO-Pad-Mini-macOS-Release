// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Dual-mode Entry Point (Unattended CLI + Native SwiftUI Desktop App).

import Foundation
import AppKit
import SwiftUI

struct CLIOptions {
    var isCLI: Bool = false
    var autoRunGUI: Bool = false
    var quitAfterAutoRun: Bool = false
    var mode: BenchmarkMode = .standard
    var jsonOutPath: String? = nil
    var compareBaselinePath: String? = nil
    var compareJsonOutPath: String? = nil
    var compareOnlyPair: (String, String)? = nil
    var netTarget: String? = nil
    var onlyCategories: Set<BenchmarkCategory>? = nil
    var noStageWindow: Bool = false
    var showHelp: Bool = false

    static func parse(_ args: [String]) -> CLIOptions {
        var opt = CLIOptions()
        var i = 1
        while i < args.count {
            let a = args[i]
            switch a {
            case "--cli":
                opt.isCLI = true
            case "--auto-run":
                opt.autoRunGUI = true
            case "--quit-after":
                opt.quitAfterAutoRun = true
            case "--mode":
                if i + 1 < args.count, let m = BenchmarkMode(rawValue: args[i + 1].lowercased()) {
                    opt.mode = m
                    i += 1
                }
            case "--json":
                if i + 1 < args.count {
                    opt.jsonOutPath = args[i + 1]
                    i += 1
                }
            case "--compare":
                if i + 1 < args.count {
                    opt.compareBaselinePath = args[i + 1]
                    i += 1
                }
            case "--compare-json":
                if i + 1 < args.count {
                    opt.compareJsonOutPath = args[i + 1]
                    i += 1
                }
            case "--compare-only":
                if i + 2 < args.count {
                    opt.compareOnlyPair = (args[i + 1], args[i + 2])
                    i += 2
                }
            case "--net-target":
                if i + 1 < args.count {
                    opt.netTarget = args[i + 1]
                    i += 1
                }
            case "--only":
                if i + 1 < args.count {
                    let cats = args[i + 1].split(separator: ",").compactMap { BenchmarkCategory(rawValue: String($0).trimmingCharacters(in: .whitespaces)) }
                    if !cats.isEmpty { opt.onlyCategories = Set(cats) }
                    i += 1
                }
            case "--no-stage":
                opt.noStageWindow = true
            case "-h", "--help":
                opt.showHelp = true
            default:
                break
            }
            i += 1
        }
        return opt
    }
}

final class OPDMarkAppDelegate: NSObject, NSApplicationDelegate {
    let options: CLIOptions
    let runner = BenchmarkRunner()
    var mainWindow: NSWindow?

    init(options: CLIOptions) {
        self.options = options
    }

    func applicationDidFinishLaunching(_ notification: Notification) {
        if options.isCLI {
            runCLIWorkflow()
        } else {
            openMainGUIWindow()
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        return !options.isCLI
    }

    private func openMainGUIWindow() {
        let rootView = OPDMarkAppView(
            runner: runner,
            autoRun: options.autoRunGUI,
            autoMode: options.mode,
            autoJsonPath: options.jsonOutPath,
            autoBaselinePath: options.compareBaselinePath,
            quitAfterAutoRun: options.quitAfterAutoRun
        )
        let hosting = NSHostingController(rootView: rootView)
        let win = NSWindow(contentViewController: hosting)
        win.title = "OPDMark — Native macOS Full-Stack Hardware Certification"
        win.setContentSize(NSSize(width: 1060, height: 760))
        win.center()
        win.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        self.mainWindow = win
    }

    private func runCLIWorkflow() {
        var cfg = RunConfiguration()
        cfg.mode = options.mode
        cfg.netTarget = options.netTarget
        cfg.onlyCategories = options.onlyCategories
        cfg.useStageWindow = !options.noStageWindow

        let info = runner.systemInfo
        print("================================================================================")
        print("OPDMark v1.0 (CLI unattended mode: \(cfg.mode.rawValue))")
        print("Device : \(info.model_identifier) (\(info.cpu_brand)) | macOS \(info.os_version) (\(info.os_build))")
        print("CPU/GPU: \(info.physical_cpu)C/\(info.logical_cpu)T (P0=\(info.perflevel0_cpus), P1=\(info.perflevel1_cpus)) | \(info.gpu_name)")
        print("Display: \(info.display_width)x\(info.display_height) @ \(info.display_max_fps) Hz | P3=\(info.display_is_p3) (\(info.display_color_space))")
        if info.is_opd2515 {
            print("Target : OPD2515 Native macOS (opd-hw-check=\(info.opd_hw_check_path ?? "none"))")
        }
        print("================================================================================")
        fflush(stdout)

        runner.runAsync(config: cfg, logHandler: { line in
            print(line)
            fflush(stdout)
        }) { report in
            self.printFinalSummary(report)
            var exitCode: Int32 = (report.summary.certification.verdict == "FAILED") ? 2 : 0

            if let outPath = self.options.jsonOutPath {
                do {
                    let url = URL(fileURLWithPath: outPath)
                    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
                    let data = try BenchmarkRunner.encodeReportJSON(report)
                    try data.write(to: url)
                    print("JSON report written to: \(outPath)")
                } catch {
                    fputs("ERROR writing JSON report: \(error.localizedDescription)\n", stderr)
                    exitCode = 1
                }
            }

            if let basePath = self.options.compareBaselinePath {
                do {
                    let baseData = try Data(contentsOf: URL(fileURLWithPath: basePath))
                    let baseReport = try BenchmarkRunner.decodeReportJSON(baseData)
                    let comp = ScoringEngine.compare(current: report, baseline: baseReport)
                    print("")
                    print(ScoringEngine.formatComparisonTable(comp))
                    if let cOut = self.options.compareJsonOutPath {
                        let enc = JSONEncoder()
                        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
                        try enc.encode(comp).write(to: URL(fileURLWithPath: cOut))
                        print("Comparison JSON written to: \(cOut)")
                    }
                } catch {
                    fputs("ERROR loading baseline \(basePath): \(error.localizedDescription)\n", stderr)
                    exitCode = 1
                }
            }

            fflush(stdout)
            fflush(stderr)
            exit(exitCode)
        }
    }

    private func printFinalSummary(_ report: OPDMarkReport) {
        let s = report.summary
        let c = s.certification
        let e = s.efficiency
        print("================================================================================")
        print(String(format: "OVERALL SCORE : %.1f  (Grade: %@ | Verdict: %@)", s.overall_score, c.grade, c.verdict))
        print(String(format: "ITEMS         : PASS=%d  FALLBACK=%d  SKIP=%d  FAIL=%d  (Total %d, %.1fs)",
                     s.passed_count, s.fallback_count, s.skip_count, s.fail_count, s.total_count, report.total_duration_s))
        print("CATEGORY SCORES:")
        for cat in BenchmarkCategory.scoredCategories {
            if let sc = s.category_scores[cat.rawValue] {
                let namePad = ScoringEngine.padRight(cat.displayName, to: 28)
                let scPad = ScoringEngine.padLeft(String(format: "%.1f", sc), to: 8)
                print("  \(namePad) : \(scPad)")
            }
        }
        print("CERTIFICATION:")
        print("  HW Accel Verified   : \(c.hardware_accel_verified ? "YES" : "NO (FALLBACK DETECTED)")")
        print("  Audio 0 Sleep Leak  : \(c.zero_audio_sleep_leak ? "YES" : "NO")")
        print("  VM 0 Memory Leak    : \(c.zero_memory_leak ? "YES" : "NO")")
        if let smmu = c.zero_smmu_errors {
            print("  SMMU 0 Errors       : \(smmu ? "YES" : "NO") (start=\(e.smmu_err_start ?? -1), end=\(e.smmu_err_end ?? -1), delta=\(e.smmu_err_delta ?? -1))")
        }
        if let avgW = e.avg_power_w {
            print(String(format: "  Power / Efficiency  : avg=%.2f W, peak=%.2f W, Score/W=%.1f",
                         avgW, e.peak_power_w ?? avgW, e.score_per_watt ?? 0.0))
        }
        if let hrs = e.estimated_light_office_hours {
            print(String(format: "  Est. Light Office   : %.1f hours (%.1f Wh battery)", hrs, e.battery_capacity_wh ?? 25.0))
        }
        if let die = e.peak_die_temp_c {
            print(String(format: "  Peak Die / Bat Temp : %.1f C / %.1f C", die, e.peak_battery_temp_c ?? 0.0))
        }
        if let stress = report.stress {
            print(String(format: "STRESS STABILITY      : Overall=%.1f%% (CPU=%.1f%%, GPU=%.1f%%, Dual=%.1f%%)",
                         stress.overall_stability_pct,
                         stress.cpu_track?.stability_pct ?? 0.0,
                         stress.gpu_track?.stability_pct ?? 0.0,
                         stress.dual_track?.stability_pct ?? 0.0))
        }
        if !c.notes.isEmpty {
            print("NOTES:")
            for n in c.notes { print("  - \(n)") }
        }
        print("================================================================================")
    }
}

@main
struct OPDMarkMain {
    static func printHelp() {
        print("""
        OPDMark — Unattended Native macOS Full-Stack Hardware API Benchmark & Certification

        Usage:
          OPDMark                                            Launch native SwiftUI desktop app
          OPDMark --cli [options]                            Run 100% unattended CLI suite

        Options:
          --cli                                              Run headless/accessory CLI mode and exit on completion
          --mode standard|stress                             Benchmark profile (default: standard ~2-3m; stress ~5m)
          --json <out.json>                                  Write structured JSON report to path
          --compare <baseline.json>                          Compare results against a reference JSON (e.g. Mac golden)
          --compare-json <diff.json>                         Write structured comparison diff JSON
          --compare-only <current.json> <baseline.json>      Compare two existing JSON reports without running tests
          --net-target <host:port>                           Optional explicit TCP target for network RTT test
          --only <cat1,cat2,...>                             Run subset of categories (cpu,compute,memory,gpu,web,display,media,ai_vision,network,system)
          --no-stage                                         Disable floating visual stage window (skips CADisplayLink/WKWebView)
          --auto-run [--quit-after]                          In GUI mode, automatically start suite on launch
          -h, --help                                         Show this help text
        """)
    }

    static func main() {
        let opts = CLIOptions.parse(CommandLine.arguments)
        if opts.showHelp {
            printHelp()
            exit(0)
        }

        if let (curPath, basePath) = opts.compareOnlyPair {
            do {
                let cur = try BenchmarkRunner.decodeReportJSON(Data(contentsOf: URL(fileURLWithPath: curPath)))
                let base = try BenchmarkRunner.decodeReportJSON(Data(contentsOf: URL(fileURLWithPath: basePath)))
                let comp = ScoringEngine.compare(current: cur, baseline: base)
                print(ScoringEngine.formatComparisonTable(comp))
                if let cOut = opts.compareJsonOutPath {
                    let enc = JSONEncoder()
                    enc.outputFormatting = [.prettyPrinted, .sortedKeys]
                    try enc.encode(comp).write(to: URL(fileURLWithPath: cOut))
                }
                exit(0)
            } catch {
                fputs("ERROR comparing reports: \(error.localizedDescription)\n", stderr)
                exit(1)
            }
        }

        let app = NSApplication.shared
        app.setActivationPolicy(opts.isCLI ? .accessory : .regular)
        let delegate = OPDMarkAppDelegate(options: opts)
        app.delegate = delegate
        app.run()
    }
}
