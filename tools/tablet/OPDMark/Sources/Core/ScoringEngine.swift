// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Deterministic scoring engine, checksum helpers, certification & comparison reporter.

import Foundation
import CryptoKit

public enum ScoringEngine {
    public static let categoryWeights: [BenchmarkCategory: Double] = [
        .cpu: 0.15,
        .compute: 0.12,
        .memory: 0.10,
        .gpu: 0.18,
        .web: 0.10,
        .display: 0.10,
        .media: 0.08,
        .aiVision: 0.08,
        .network: 0.04,
        .system: 0.05
    ]

    /// Higher-is-better normalized score (referenceValue => 1000.0 points).
    public static func scoreHigherIsBetter(measured: Double, reference: Double, clampMax: Double = 50000.0) -> Double {
        guard measured.isFinite, reference.isFinite, reference > 0, measured > 0 else { return 0.0 }
        let raw = 1000.0 * (measured / reference)
        return min(clampMax, max(0.0, (raw * 10.0).rounded() / 10.0))
    }

    /// Lower-is-better normalized score (referenceValue => 1000.0 points).
    public static func scoreLowerIsBetter(measured: Double, reference: Double, clampMax: Double = 10000.0) -> Double {
        guard measured.isFinite, reference.isFinite, reference > 0, measured > 0 else { return 0.0 }
        let raw = 1000.0 * (reference / measured)
        return min(clampMax, max(0.0, (raw * 10.0).rounded() / 10.0))
    }

    /// Compute geometric mean of positive numbers.
    public static func geometricMean(_ values: [Double]) -> Double {
        let pos = values.filter { $0.isFinite && $0 > 0 }
        guard !pos.isEmpty else { return 0.0 }
        let sumLog = pos.reduce(0.0) { $0 + log($1) }
        return exp(sumLog / Double(pos.count))
    }

    /// Compute stability percentage = (steady / peak) * 100, clamped to [0, 100].
    public static func computeStabilityPct(samples: [Double]) -> (peak: Double, steady: Double, stabilityPct: Double) {
        let valid = samples.filter { $0.isFinite && $0 > 0 }
        guard !valid.isEmpty else { return (0, 0, 0) }
        let peak = valid.max() ?? 0
        let tailCount = max(1, min(3, valid.count))
        let tail = valid.suffix(tailCount)
        let steady = tail.reduce(0.0, +) / Double(tail.count)
        let pct = peak > 0 ? min(100.0, max(0.0, (steady / peak) * 100.0)) : 0.0
        return (peak, steady, (pct * 10.0).rounded() / 10.0)
    }

    /// Compute per-category scores and weighted overall score.
    /// SKIP items are excluded so they never penalize category or overall score.
    /// FAIL items reduce the category score (treated as 1.0 floor in geo mean or penalized).
    public static func summarize(
        results: [BenchmarkItemResult],
        telemetry: [TelemetrySample],
        systemInfo: SystemInfo
    ) -> ReportSummary {
        var passed = 0
        var fallback = 0
        var skipped = 0
        var failed = 0

        for r in results {
            switch r.status {
            case .pass: passed += 1
            case .fallback: fallback += 1
            case .skip: skipped += 1
            case .fail: failed += 1
            }
        }

        var categoryScores: [String: Double] = [:]
        var weightedLogSum = 0.0
        var weightSum = 0.0

        for cat in BenchmarkCategory.scoredCategories {
            let items = results.filter { $0.category == cat.rawValue && $0.status != .skip }
            let scoredItems = items.filter { $0.score > 0 || $0.status == .fail }
            guard !scoredItems.isEmpty else { continue }

            // Non-scored informational PASS items (score == 0) don't dilute scored items.
            let values: [Double] = scoredItems.map { item in
                if item.status == .fail { return 1.0 }
                return max(1.0, item.score)
            }
            let catScore = (geometricMean(values) * 10.0).rounded() / 10.0
            categoryScores[cat.rawValue] = catScore

            let w = categoryWeights[cat] ?? 0.05
            if catScore > 0 {
                weightedLogSum += w * log(catScore)
                weightSum += w
            }
        }

        let overall = weightSum > 0 ? (exp(weightedLogSum / weightSum) * 10.0).rounded() / 10.0 : 0.0

        // Compute efficiency & health metrics from telemetry
        let efficiency = computeEfficiency(overallScore: overall, telemetry: telemetry, systemInfo: systemInfo)

        // Certification checks
        let hwFallbackItems = results.filter {
            $0.status == .fallback && ($0.category == BenchmarkCategory.gpu.rawValue
                || $0.category == BenchmarkCategory.media.rawValue
                || $0.category == BenchmarkCategory.aiVision.rawValue)
        }
        let hwAccelVerified = hwFallbackItems.isEmpty

        let audioItem = results.first { $0.id == "system.coreaudio_output" }
        let zeroAudioLeak: Bool
        if let a = audioItem, a.status != .skip {
            zeroAudioLeak = (a.metrics["sleep_assertion_leak"] == .bool(false)) && a.status != .fail
        } else {
            zeroAudioLeak = true
        }

        let vmItem = results.first { $0.id == "memory.vm_pressure" }
        let zeroMemLeak: Bool
        if let v = vmItem, v.status != .skip {
            zeroMemLeak = (v.metrics["memory_leak_detected"] == .bool(false)) && v.status != .fail
        } else {
            zeroMemLeak = true
        }

        let zeroSmmu: Bool? = efficiency.smmu_err_delta.map { delta in
            delta == 0 && (efficiency.smmu_err_end ?? 0) == 0
        }

        let failedChecksums = results.filter { $0.status == .fail }
        let allChecksumsValid = failedChecksums.isEmpty

        var certNotes: [String] = []
        if !hwAccelVerified {
            certNotes.append("Hardware acceleration fallback detected in: \(hwFallbackItems.map { $0.id }.joined(separator: ", "))")
        }
        if let z = zeroSmmu, !z {
            certNotes.append("SMMU errors detected (start=\(efficiency.smmu_err_start ?? -1), end=\(efficiency.smmu_err_end ?? -1))")
        }
        if !zeroAudioLeak {
            certNotes.append("CoreAudio sleep assertion leak detected")
        }
        if !zeroMemLeak {
            certNotes.append("VM memory pressure test reported residual memory growth")
        }
        if !allChecksumsValid {
            certNotes.append("Failed items: \(failedChecksums.map { $0.id }.joined(separator: ", "))")
        }

        let verdict: String
        if failed > 0 || zeroSmmu == false || !zeroAudioLeak {
            verdict = "FAILED"
        } else if !hwAccelVerified || fallback > 0 {
            verdict = "CERTIFIED_WITH_FALLBACK"
        } else {
            verdict = "CERTIFIED"
        }

        let grade: String
        if verdict == "FAILED" {
            grade = "FAIL"
        } else if overall >= 1200 {
            grade = "S+"
        } else if overall >= 950 {
            grade = "S"
        } else if overall >= 750 {
            grade = "A"
        } else if overall >= 550 {
            grade = "B"
        } else {
            grade = "C"
        }

        let cert = CertificationStatus(
            hardware_accel_verified: hwAccelVerified,
            zero_smmu_errors: zeroSmmu,
            zero_audio_sleep_leak: zeroAudioLeak,
            zero_memory_leak: zeroMemLeak,
            all_checksums_valid: allChecksumsValid,
            verdict: verdict,
            grade: grade,
            notes: certNotes
        )

        return ReportSummary(
            overall_score: overall,
            category_scores: categoryScores,
            passed_count: passed,
            fallback_count: fallback,
            skip_count: skipped,
            fail_count: failed,
            total_count: results.count,
            certification: cert,
            efficiency: efficiency
        )
    }

    public static func computeEfficiency(
        overallScore: Double,
        telemetry: [TelemetrySample],
        systemInfo: SystemInfo
    ) -> EfficiencyMetrics {
        let powerW: [Double] = telemetry.compactMap { s in
            guard let mw = s.power_mw, mw != 0 else { return nil }
            return abs(Double(mw)) / 1000.0
        }
        let avgPowerW = powerW.isEmpty ? nil : (powerW.reduce(0, +) / Double(powerW.count) * 100.0).rounded() / 100.0
        let peakPowerW = powerW.max().map { ($0 * 100.0).rounded() / 100.0 }

        let scorePerWatt: Double? = avgPowerW.flatMap { p in
            p > 0.2 ? ((overallScore / p) * 10.0).rounded() / 10.0 : nil
        }

        let peakDie = telemetry.compactMap { $0.die_temp_c }.max().map { ($0 * 10.0).rounded() / 10.0 }
        let peakBat = telemetry.compactMap { $0.battery_temp_c }.max().map { ($0 * 10.0).rounded() / 10.0 }

        let smmuVals = telemetry.compactMap { $0.smmu_err_count }
        let smmuStart = smmuVals.first
        let smmuEnd = smmuVals.last
        let smmuDelta: Int? = (smmuStart != nil && smmuEnd != nil) ? (smmuEnd! - smmuStart!) : nil

        // Estimate light-office battery life:
        // OPD2515 has ~25.0 Wh battery (6430 mAh @ 3.89V); MacBook Pro 14" ~70 Wh.
        let capWh: Double? = systemInfo.is_opd2515 ? 25.0 : nil
        var estHours: Double? = nil
        if let cap = capWh, let avg = avgPowerW, avg > 0.5 {
            // Active benchmark load is heavy (~2.8x typical light office/browsing draw on mobile SoC, floored at 2.2W)
            let estLightOfficeW = max(2.2, avg * 0.35)
            estHours = ((cap / estLightOfficeW) * 10.0).rounded() / 10.0
        }

        return EfficiencyMetrics(
            avg_power_w: avgPowerW,
            peak_power_w: peakPowerW,
            score_per_watt: scorePerWatt,
            battery_capacity_wh: capWh,
            estimated_light_office_hours: estHours,
            peak_die_temp_c: peakDie,
            peak_battery_temp_c: peakBat,
            smmu_err_start: smmuStart,
            smmu_err_end: smmuEnd,
            smmu_err_delta: smmuDelta
        )
    }

    // MARK: - Deterministic Hashing Helpers

    public static func sha256Hex(_ data: Data) -> String {
        let digest = SHA256.hash(data: data)
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    public static func sha256Short(_ data: Data) -> String {
        String(sha256Hex(data).prefix(16))
    }

    public static func fnv1a64Hex(_ bytes: UnsafeRawBufferPointer) -> String {
        var hash: UInt64 = 0xcbf29ce484222325
        for b in bytes {
            hash ^= UInt64(b)
            hash = hash &* 0x100000001b3
        }
        return String(format: "%016llx", hash)
    }

    public static func fnv1a64String(_ s: String) -> String {
        let data = Data(s.utf8)
        return data.withUnsafeBytes { fnv1a64Hex($0) }
    }

    // MARK: - Baseline Comparison

    /// Items whose checksum MUST be bit-exact across identical architecture/OS implementations.
    public static let bitExactChecksumIds: Set<String> = [
        "cpu.single_core",
        "cpu.multi_core",
        "cpu.background_qos",
        "compute.cryptokit_aes_sha",
        "compute.compression_mt",
        "compute.sqlite_oltp",
        "web.jsc_wasm"
    ]

    public static func compare(current: OPDMarkReport, baseline: OPDMarkReport) -> ReportComparison {
        let baseById = Dictionary(uniqueKeysWithValues: baseline.results.map { ($0.id, $0) })
        var itemComps: [ItemComparison] = []
        var regressions: [String] = []
        var mismatches: [String] = []

        for cur in current.results {
            guard let base = baseById[cur.id] else { continue }
            let ratio: Double?
            if cur.status != .skip && base.status != .skip && base.score > 0 {
                ratio = ((cur.score / base.score) * 1000.0).rounded() / 10.0
            } else {
                ratio = nil
            }

            var csMatch: Bool? = nil
            var note = ""
            if !cur.checksum.isEmpty && !base.checksum.isEmpty && cur.status != .skip && base.status != .skip {
                let exact = (cur.checksum == base.checksum)
                csMatch = exact
                if !exact && bitExactChecksumIds.contains(cur.id) {
                    mismatches.append("\(cur.id): cur=\(cur.checksum) vs base=\(base.checksum)")
                    note = "CHECKSUM_MISMATCH"
                } else if !exact {
                    note = "fp_tolerance_diff"
                }
            }

            if cur.status == .fail && base.status != .fail {
                regressions.append("\(cur.id): \(base.status.rawValue) -> FAIL")
            } else if cur.status == .fallback && base.status == .pass {
                regressions.append("\(cur.id): PASS -> FALLBACK")
            }

            itemComps.append(ItemComparison(
                id: cur.id,
                category: cur.category,
                current_status: cur.status,
                baseline_status: base.status,
                current_score: cur.score,
                baseline_score: base.score,
                ratio_pct: ratio,
                checksum_match: csMatch,
                note: note
            ))
        }

        var catRatios: [String: Double] = [:]
        for (cat, curScore) in current.summary.category_scores {
            if let baseScore = baseline.summary.category_scores[cat], baseScore > 0 {
                catRatios[cat] = ((curScore / baseScore) * 1000.0).rounded() / 10.0
            }
        }

        let overallRatio = baseline.summary.overall_score > 0
            ? ((current.summary.overall_score / baseline.summary.overall_score) * 1000.0).rounded() / 10.0
            : 0.0

        return ReportComparison(
            current_model: current.system_info.model_identifier,
            baseline_model: baseline.system_info.model_identifier,
            current_overall: current.summary.overall_score,
            baseline_overall: baseline.summary.overall_score,
            overall_ratio_pct: overallRatio,
            category_ratios_pct: catRatios,
            items: itemComps,
            regressions: regressions,
            checksum_mismatches: mismatches
        )
    }

    public static func padRight(_ s: String, to width: Int) -> String {
        if s.count >= width { return s }
        return s + String(repeating: " ", count: width - s.count)
    }

    public static func padLeft(_ s: String, to width: Int) -> String {
        if s.count >= width { return s }
        return String(repeating: " ", count: width - s.count) + s
    }

    public static func formatComparisonTable(_ comp: ReportComparison) -> String {
        var lines: [String] = []
        lines.append("================================================================================")
        lines.append("OPDMark Comparison: \(comp.current_model) vs Baseline \(comp.baseline_model)")
        lines.append("================================================================================")
        lines.append(String(format: "Overall Score: %.1f vs %.1f (%.1f%% of baseline)",
                            comp.current_overall, comp.baseline_overall, comp.overall_ratio_pct))
        lines.append("")
        lines.append("\(padRight("Item", to: 28)) \(padLeft("Current", to: 9)) \(padLeft("Baseline", to: 9)) \(padLeft("Ratio", to: 8)) \(padLeft("Status", to: 11)) Note")
        lines.append(String(repeating: "-", count: 80))
        for item in comp.items {
            let ratioStr = item.ratio_pct.map { String(format: "%.1f%%", $0) } ?? "N/A"
            let statusStr = "\(item.current_status.rawValue)/\(item.baseline_status.rawValue)"
            let curStr = String(format: "%.1f", item.current_score)
            let baseStr = String(format: "%.1f", item.baseline_score)
            lines.append("\(padRight(item.id, to: 28)) \(padLeft(curStr, to: 9)) \(padLeft(baseStr, to: 9)) \(padLeft(ratioStr, to: 8)) \(padLeft(statusStr, to: 11)) \(item.note)")
        }
        if !comp.regressions.isEmpty {
            lines.append("")
            lines.append("REGRESSIONS:")
            for r in comp.regressions { lines.append("  - \(r)") }
        }
        if !comp.checksum_mismatches.isEmpty {
            lines.append("")
            lines.append("BIT-EXACT CHECKSUM MISMATCHES:")
            for m in comp.checksum_mismatches { lines.append("  - \(m)") }
        }
        lines.append("================================================================================")
        return lines.joined(separator: "\n")
    }
}
