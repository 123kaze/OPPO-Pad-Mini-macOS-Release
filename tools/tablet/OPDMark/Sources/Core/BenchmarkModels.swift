// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Core data models & unified JSON report schema.

import Foundation

public enum BenchmarkStatus: String, Codable, CaseIterable {
    case pass = "PASS"
    case fallback = "FALLBACK"
    case skip = "SKIP"
    case fail = "FAIL"
}

public enum BenchmarkMode: String, Codable, CaseIterable {
    case standard = "standard"
    case stress = "stress"
}

public enum BenchmarkCategory: String, Codable, CaseIterable {
    case cpu = "cpu"
    case compute = "compute"
    case memory = "memory"
    case gpu = "gpu"
    case web = "web"
    case display = "display"
    case media = "media"
    case aiVision = "ai_vision"
    case network = "network"
    case system = "system"
    case stress = "stress"

    public var displayName: String {
        switch self {
        case .cpu: return "CPU & Scheduling"
        case .compute: return "Vector, Crypto & Office"
        case .memory: return "Memory & Cache Hierarchy"
        case .gpu: return "GPU Metal Full Stack"
        case .web: return "Browser, WebGPU & WebGL2"
        case .display: return "Display & 120 Hz ProMotion"
        case .media: return "VideoToolbox 4K Media"
        case .aiVision: return "On-Device AI & CoreImage"
        case .network: return "Network & Wireless"
        case .system: return "Storage, Audio & Health"
        case .stress: return "Sustained Thermal Stress"
        }
    }

    public static var scoredCategories: [BenchmarkCategory] {
        [.cpu, .compute, .memory, .gpu, .web, .display, .media, .aiVision, .network, .system]
    }
}

public enum MetricValue: Codable, Equatable {
    case number(Double)
    case text(String)
    case bool(Bool)
    case numberArray([Double])

    public init(from decoder: Decoder) throws {
        let c = try decoder.singleValueContainer()
        if let b = try? c.decode(Bool.self) {
            self = .bool(b)
        } else if let n = try? c.decode(Double.self) {
            self = .number(n)
        } else if let a = try? c.decode([Double].self) {
            self = .numberArray(a)
        } else if let s = try? c.decode(String.self) {
            self = .text(s)
        } else {
            throw DecodingError.typeMismatch(
                MetricValue.self,
                DecodingError.Context(codingPath: decoder.codingPath, debugDescription: "Unsupported MetricValue")
            )
        }
    }

    public func encode(to encoder: Encoder) throws {
        var c = encoder.singleValueContainer()
        switch self {
        case .number(let v):
            if v.isFinite {
                try c.encode(v)
            } else {
                try c.encode(0.0)
            }
        case .text(let s):
            try c.encode(s)
        case .bool(let b):
            try c.encode(b)
        case .numberArray(let arr):
            try c.encode(arr.map { $0.isFinite ? $0 : 0.0 })
        }
    }

    public var doubleValue: Double? {
        if case .number(let v) = self { return v }
        return nil
    }

    public var stringValue: String {
        switch self {
        case .number(let v): return String(format: "%.2f", v)
        case .text(let s): return s
        case .bool(let b): return b ? "true" : "false"
        case .numberArray(let arr): return arr.map { String(format: "%.1f", $0) }.joined(separator: ",")
        }
    }
}

public struct BenchmarkItemResult: Codable, Identifiable, Equatable {
    public let id: String
    public let name: String
    public let category: String
    public let status: BenchmarkStatus
    public let score: Double
    public let metrics: [String: MetricValue]
    public let checksum: String
    public let duration_s: Double
    public let notes: String

    public init(
        id: String,
        name: String,
        category: BenchmarkCategory,
        status: BenchmarkStatus,
        score: Double,
        metrics: [String: MetricValue] = [:],
        checksum: String = "",
        duration_s: Double,
        notes: String = ""
    ) {
        self.id = id
        self.name = name
        self.category = category.rawValue
        self.status = status
        self.score = score.isFinite ? max(0.0, (score * 10.0).rounded() / 10.0) : 0.0
        self.metrics = metrics
        self.checksum = checksum
        self.duration_s = duration_s.isFinite ? (duration_s * 1000.0).rounded() / 1000.0 : 0.0
        self.notes = notes
    }
}

public struct SystemInfo: Codable, Equatable {
    public var hostname: String
    public var model_identifier: String
    public var cpu_brand: String
    public var os_version: String
    public var os_build: String
    public var arch: String
    public var physical_cpu: Int
    public var logical_cpu: Int
    public var nperflevels: Int
    public var perflevel0_cpus: Int
    public var perflevel1_cpus: Int
    public var perflevel0_name: String
    public var perflevel1_name: String
    public var memory_bytes: UInt64
    public var gpu_name: String
    public var gpu_has_unified_memory: Bool
    public var gpu_recommended_max_working_set_bytes: UInt64
    public var gpu_max_threads_per_threadgroup: Int
    public var display_width: Int
    public var display_height: Int
    public var display_scale: Double
    public var display_max_fps: Int
    public var display_color_space: String
    public var display_is_p3: Bool
    public var is_opd2515: Bool
    public var opd_hw_check_path: String?
}

public struct TelemetrySample: Codable, Equatable {
    public var t_s: Double
    public var phase: String
    public var thermal_state: String
    public var rss_mb: Double
    public var battery_pct: Int?
    public var power_mw: Int?
    public var die_temp_c: Double?
    public var battery_temp_c: Double?
    public var cpu_perf_mhz: Int?
    public var cpu_prime_mhz: Int?
    public var gpu_mhz: Int?
    public var gpu_busy_pct: Int?
    public var smmu_err_count: Int?
}

public struct StressWindowSample: Codable, Equatable {
    public var window_index: Int
    public var elapsed_s: Double
    public var throughput: Double
    public var unit: String
    public var thermal_state: String
    public var power_mw: Int?
    public var die_temp_c: Double?
    public var cpu_prime_mhz: Int?
    public var gpu_mhz: Int?
}

public struct StressTrackResult: Codable, Equatable {
    public var id: String
    public var name: String
    public var unit: String
    public var peak_value: Double
    public var steady_value: Double
    public var stability_pct: Double
    public var duration_s: Double
    public var samples: [StressWindowSample]
}

public struct StressSummary: Codable, Equatable {
    public var cpu_track: StressTrackResult?
    public var gpu_track: StressTrackResult?
    public var dual_track: StressTrackResult?
    public var overall_stability_pct: Double
}

public struct EfficiencyMetrics: Codable, Equatable {
    public var avg_power_w: Double?
    public var peak_power_w: Double?
    public var score_per_watt: Double?
    public var battery_capacity_wh: Double?
    public var estimated_light_office_hours: Double?
    public var peak_die_temp_c: Double?
    public var peak_battery_temp_c: Double?
    public var smmu_err_start: Int?
    public var smmu_err_end: Int?
    public var smmu_err_delta: Int?
}

public struct CertificationStatus: Codable, Equatable {
    public var hardware_accel_verified: Bool
    public var zero_smmu_errors: Bool?
    public var zero_audio_sleep_leak: Bool
    public var zero_memory_leak: Bool
    public var all_checksums_valid: Bool
    public var verdict: String
    public var grade: String
    public var notes: [String]
}

public struct ReportSummary: Codable, Equatable {
    public var overall_score: Double
    public var category_scores: [String: Double]
    public var passed_count: Int
    public var fallback_count: Int
    public var skip_count: Int
    public var fail_count: Int
    public var total_count: Int
    public var certification: CertificationStatus
    public var efficiency: EfficiencyMetrics
}

public struct OPDMarkReport: Codable, Equatable {
    public var schema_version: String
    public var tool_version: String
    public var mode: BenchmarkMode
    public var timestamp_iso8601: String
    public var total_duration_s: Double
    public var system_info: SystemInfo
    public var summary: ReportSummary
    public var results: [BenchmarkItemResult]
    public var stress: StressSummary?
    public var telemetry_samples: [TelemetrySample]
}

public struct ItemComparison: Codable, Equatable {
    public let id: String
    public let category: String
    public let current_status: BenchmarkStatus
    public let baseline_status: BenchmarkStatus
    public let current_score: Double
    public let baseline_score: Double
    public let ratio_pct: Double?
    public let checksum_match: Bool?
    public let note: String
}

public struct ReportComparison: Codable, Equatable {
    public let current_model: String
    public let baseline_model: String
    public let current_overall: Double
    public let baseline_overall: Double
    public let overall_ratio_pct: Double
    public let category_ratios_pct: [String: Double]
    public let items: [ItemComparison]
    public let regressions: [String]
    public let checksum_mismatches: [String]
}
