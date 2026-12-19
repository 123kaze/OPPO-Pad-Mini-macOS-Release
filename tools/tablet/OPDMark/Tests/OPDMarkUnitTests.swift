// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Shared-source host unit tests covering scoring, checksums, JSON round-trip,
// comparison diff, hard timeouts, and SKIP non-penalization.

import Foundation

private var failures = 0
private var passed = 0

private func expect(_ cond: Bool, _ msg: String, file: String = #file, line: Int = #line) {
    if cond {
        passed += 1
    } else {
        failures += 1
        fputs("FAIL [\(URL(fileURLWithPath: file).lastPathComponent):\(line)]: \(msg)\n", stderr)
    }
}

private func makeMockSysInfo(model: String = "MacBookPro18,3", isOpd: Bool = false) -> SystemInfo {
    SystemInfo(
        hostname: "test-host",
        model_identifier: model,
        cpu_brand: "Apple M1 Pro",
        os_version: "27.0.1",
        os_build: "26A434",
        arch: "arm64",
        physical_cpu: 8,
        logical_cpu: 8,
        nperflevels: 2,
        perflevel0_cpus: 6,
        perflevel1_cpus: 2,
        perflevel0_name: "Performance",
        perflevel1_name: "Efficiency",
        memory_bytes: 16 * 1024 * 1024 * 1024,
        gpu_name: "Apple M1 Pro",
        gpu_has_unified_memory: true,
        gpu_recommended_max_working_set_bytes: 10 * 1024 * 1024 * 1024,
        gpu_max_threads_per_threadgroup: 1024,
        display_width: 3024,
        display_height: 1964,
        display_scale: 2.0,
        display_max_fps: 120,
        display_color_space: "Display P3",
        display_is_p3: true,
        is_opd2515: isOpd,
        opd_hw_check_path: isOpd ? "/Users/macos/bin/opd-hw-check" : nil
    )
}

@main
struct OPDMarkUnitTestsMain {
    static func main() {
        // 1. Scoring formulas & numerical guardrails
        expect(abs(ScoringEngine.scoreHigherIsBetter(measured: 100, reference: 100) - 1000.0) < 0.01, "HigherIsBetter reference should be 1000")
        expect(abs(ScoringEngine.scoreHigherIsBetter(measured: 200, reference: 100) - 2000.0) < 0.01, "HigherIsBetter 2x should be 2000")
        expect(ScoringEngine.scoreHigherIsBetter(measured: -5, reference: 100) == 0.0, "Negative measured -> 0")
        expect(ScoringEngine.scoreHigherIsBetter(measured: .nan, reference: 100) == 0.0, "NaN measured -> 0")
        expect(ScoringEngine.scoreHigherIsBetter(measured: .infinity, reference: 100) == 0.0, "Inf measured -> 0")
        expect(abs(ScoringEngine.scoreLowerIsBetter(measured: 5.0, reference: 10.0) - 2000.0) < 0.01, "LowerIsBetter half latency -> 2000")
        expect(ScoringEngine.scoreLowerIsBetter(measured: 0.0, reference: 10.0) == 0.0, "LowerIsBetter zero -> 0")

        // 2. Geometric mean & thermal stability
        let gm = ScoringEngine.geometricMean([100.0, 400.0])
        expect(abs(gm - 200.0) < 0.01, "Geomean(100,400) == 200")
        let stab = ScoringEngine.computeStabilityPct(samples: [1000, 980, 950, 900, 900, 900])
        expect(abs(stab.peak - 1000.0) < 0.01, "Peak should be 1000")
        expect(abs(stab.steady - 900.0) < 0.01, "Steady tail avg should be 900")
        expect(abs(stab.stabilityPct - 90.0) < 0.01, "Stability should be 90.0%")

        // 3. Deterministic Checksums
        let shaAbc = ScoringEngine.sha256Hex(Data("abc".utf8))
        expect(shaAbc == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "SHA-256('abc') NIST vector")
        expect(ScoringEngine.fnv1a64String("OPD2515") == ScoringEngine.fnv1a64String("OPD2515"), "FNV1a deterministic")
        expect(ScoringEngine.fnv1a64String("OPD2515") != ScoringEngine.fnv1a64String("OPD2516"), "FNV1a distinct")

        // 4. SKIP exclusion rule (optional skipped tests must NEVER lower category or overall score!)
        let sysMac = makeMockSysInfo()
        let baseItems: [BenchmarkItemResult] = [
            BenchmarkItemResult(id: "cpu.single_core", name: "CPU SC", category: .cpu, status: .pass, score: 1000.0, checksum: "aaaa1111", duration_s: 1.0),
            BenchmarkItemResult(id: "network.loopback_stack", name: "Loopback", category: .network, status: .pass, score: 1000.0, duration_s: 1.0),
            BenchmarkItemResult(id: "system.coreaudio_output", name: "Audio", category: .system, status: .pass, score: 1000.0, metrics: ["sleep_assertion_leak": .bool(false)], duration_s: 0.5),
            BenchmarkItemResult(id: "memory.vm_pressure", name: "VM", category: .memory, status: .pass, score: 1000.0, metrics: ["memory_leak_detected": .bool(false)], duration_s: 0.5)
        ]
        let itemsWithSkips = baseItems + [
            BenchmarkItemResult(id: "network.bluetooth_probe", name: "BT", category: .network, status: .skip, score: 0.0, duration_s: 0.01, notes: "TCC skipped"),
            BenchmarkItemResult(id: "network.wireless_rtt", name: "RTT", category: .network, status: .skip, score: 0.0, duration_s: 0.01, notes: "Offline"),
            BenchmarkItemResult(id: "web.webgpu", name: "WebGPU", category: .web, status: .skip, score: 0.0, duration_s: 0.01, notes: "Unsupported")
        ]
        let sumBase = ScoringEngine.summarize(results: baseItems, telemetry: [], systemInfo: sysMac)
        let sumSkip = ScoringEngine.summarize(results: itemsWithSkips, telemetry: [], systemInfo: sysMac)
        expect(abs(sumBase.overall_score - 1000.0) < 0.1, "Base overall should be 1000.0, got \(sumBase.overall_score)")
        expect(abs(sumBase.overall_score - sumSkip.overall_score) < 0.01, "SKIP items must not alter overall score (\(sumBase.overall_score) vs \(sumSkip.overall_score))")
        expect(sumSkip.skip_count == 3, "Skip count should be 3")
        expect(sumSkip.certification.verdict == "CERTIFIED", "Verdict should be CERTIFIED despite SKIPs")

        // 5. HW fallback & SMMU error certification detection
        let fallbackItems = baseItems + [
            BenchmarkItemResult(id: "media.videotoolbox_hevc", name: "HEVC", category: .media, status: .fallback, score: 400.0, duration_s: 2.0, notes: "CPU_FALLBACK")
        ]
        let sumFb = ScoringEngine.summarize(results: fallbackItems, telemetry: [], systemInfo: sysMac)
        expect(!sumFb.certification.hardware_accel_verified, "FALLBACK in media should flip hardware_accel_verified=false")
        expect(sumFb.certification.verdict == "CERTIFIED_WITH_FALLBACK", "Verdict should be CERTIFIED_WITH_FALLBACK")

        let sysOpd = makeMockSysInfo(model: "OPD2515", isOpd: true)
        let goodTel = [
            TelemetrySample(t_s: 0, phase: "cpu", thermal_state: "nominal", rss_mb: 120, battery_pct: 80, power_mw: -6000, die_temp_c: 48.0, battery_temp_c: 32.0, cpu_perf_mhz: 2800, cpu_prime_mhz: 3802, gpu_mhz: 900, gpu_busy_pct: 60, smmu_err_count: 0),
            TelemetrySample(t_s: 1, phase: "gpu", thermal_state: "nominal", rss_mb: 150, battery_pct: 80, power_mw: -8000, die_temp_c: 55.0, battery_temp_c: 33.0, cpu_perf_mhz: 2800, cpu_prime_mhz: 3802, gpu_mhz: 1100, gpu_busy_pct: 95, smmu_err_count: 0)
        ]
        let sumOpdGood = ScoringEngine.summarize(results: baseItems, telemetry: goodTel, systemInfo: sysOpd)
        expect(sumOpdGood.certification.zero_smmu_errors == true, "OPD2515 0 SMMU err certified")
        expect(sumOpdGood.efficiency.avg_power_w == 7.0, "Avg power should be 7.0W")
        expect((sumOpdGood.efficiency.score_per_watt ?? 0) > 100.0, "Score/W should be computed")
        expect((sumOpdGood.efficiency.estimated_light_office_hours ?? 0) > 5.0, "Light office battery hours should be estimated")

        let badTel = [goodTel[0], TelemetrySample(t_s: 1, phase: "gpu", thermal_state: "fair", rss_mb: 150, battery_pct: 80, power_mw: -8000, die_temp_c: 60.0, battery_temp_c: 34.0, cpu_perf_mhz: 2800, cpu_prime_mhz: 3802, gpu_mhz: 1100, gpu_busy_pct: 95, smmu_err_count: 2)]
        let sumOpdBad = ScoringEngine.summarize(results: baseItems, telemetry: badTel, systemInfo: sysOpd)
        expect(sumOpdBad.certification.zero_smmu_errors == false, "SMMU delta > 0 must fail SMMU cert")
        expect(sumOpdBad.certification.verdict == "FAILED", "SMMU errors must mark verdict FAILED")

        // 6. JSON round-trip & CompareReporter diff
        let repBase = OPDMarkReport(
            schema_version: "1.0",
            tool_version: "1.0.0",
            mode: .standard,
            timestamp_iso8601: "2026-12-19T12:00:00Z",
            total_duration_s: 120.5,
            system_info: sysMac,
            summary: sumBase,
            results: baseItems,
            stress: nil,
            telemetry_samples: []
        )
        let curItems: [BenchmarkItemResult] = [
            BenchmarkItemResult(id: "cpu.single_core", name: "CPU SC", category: .cpu, status: .pass, score: 850.0, checksum: "bbbb2222", duration_s: 1.2),
            BenchmarkItemResult(id: "network.loopback_stack", name: "Loopback", category: .network, status: .fallback, score: 600.0, duration_s: 1.2),
            BenchmarkItemResult(id: "system.coreaudio_output", name: "Audio", category: .system, status: .pass, score: 1000.0, metrics: ["sleep_assertion_leak": .bool(false)], duration_s: 0.5),
            BenchmarkItemResult(id: "memory.vm_pressure", name: "VM", category: .memory, status: .pass, score: 900.0, metrics: ["memory_leak_detected": .bool(false)], duration_s: 0.5)
        ]
        let repCur = OPDMarkReport(
            schema_version: "1.0",
            tool_version: "1.0.0",
            mode: .standard,
            timestamp_iso8601: "2026-12-19T12:05:00Z",
            total_duration_s: 135.0,
            system_info: sysOpd,
            summary: ScoringEngine.summarize(results: curItems, telemetry: goodTel, systemInfo: sysOpd),
            results: curItems,
            stress: nil,
            telemetry_samples: goodTel
        )

        do {
            let data = try BenchmarkRunner.encodeReportJSON(repCur)
            let decoded = try BenchmarkRunner.decodeReportJSON(data)
            expect(decoded == repCur, "OPDMarkReport JSON encode/decode round-trip must be exact")
        } catch {
            expect(false, "JSON round-trip threw error: \(error)")
        }

        let comp = ScoringEngine.compare(current: repCur, baseline: repBase)
        expect(comp.checksum_mismatches.count == 1, "Bit-exact cpu.single_core checksum mismatch should be flagged")
        expect(comp.regressions.count == 1, "PASS -> FALLBACK regression should be flagged")
        let table = ScoringEngine.formatComparisonTable(comp)
        expect(table.contains("OPD2515") && table.contains("MacBookPro18,3"), "Comparison table should list both models")

        // 7. Hard timeout guard (fast path & timeout path)
        let fast = BenchmarkRunner.executeWithHardTimeout(timeoutSeconds: 1.0, fallback: -1) { 42 }
        expect(!fast.timedOut && fast.value == 42, "Fast task should return value without timeout")

        let tStart = CFAbsoluteTimeGetCurrent()
        let slow = BenchmarkRunner.executeWithHardTimeout(timeoutSeconds: 0.15, fallback: -99) {
            Thread.sleep(forTimeInterval: 1.5)
            return 123
        }
        let tElapsed = CFAbsoluteTimeGetCurrent() - tStart
        expect(slow.timedOut && slow.value == -99 && tElapsed < 0.8, "Slow task must time out cleanly within guard window")

        // 8. Subprocess hard timeout termination
        let cmdT0 = CFAbsoluteTimeGetCurrent()
        let cmdRes = SystemProbe.runCommand("/bin/sleep", args: ["5"], timeoutSeconds: 0.25)
        let cmdDt = CFAbsoluteTimeGetCurrent() - cmdT0
        expect(cmdRes.timedOut && cmdDt < 1.5, "runCommand must terminate runaway subprocess cleanly")

        if failures == 0 {
            print("PASS: OPDMarkUnitTests (\(passed) assertions passed, 0 failed)")
            exit(0)
        } else {
            fputs("FAILED: OPDMarkUnitTests (\(passed) passed, \(failures) failed)\n", stderr)
            exit(1)
        }
    }
}
