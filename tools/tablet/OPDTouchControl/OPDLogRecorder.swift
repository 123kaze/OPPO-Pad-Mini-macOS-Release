// SPDX-License-Identifier: BSD-2-Clause-Patent
// Local-first, sanitized flight-recorder & diagnostic bundle exporter for OPDTouchControl.
// All file I/O, compression (`ditto`), and optional `log show` run off the main thread.
// Strictly never uploads anything; explicitly excludes /tmp/opd-rime-logs for typing privacy.

import AppKit
import CommonCrypto
import Foundation

enum OPDDiagCategory: String, CaseIterable, Identifiable {
    case wifi = "Wi-Fi / AirDrop"
    case bluetooth = "蓝牙"
    case touchKbd = "触控 / 虚拟键盘 / 手写笔"
    case display = "画面 / 掉帧 / 旋屏"
    case audio = "音频 / 麦克风"
    case power = "快充 / 电池 / 发热"
    case crash = "崩溃 / 重启 / 卡死"
    case other = "其他"

    var id: String { rawValue }
}

struct OPDReproBaseline {
    let startedAt: Date
    let startIso: String
    let klogHead: UInt64
    let klogTailSnapshot: String
    let smmuErrCount: UInt32
    let subsysFaultMask: UInt32
    let existingIpsNames: Set<String>
    let existingHangNames: Set<String>
}

struct OPDDiagExportResult {
    let zipURL: URL
    let summary: String
    let sizeBytes: Int64
    let buildInfo: String
    let githubIssueURL: URL?
    let reproDurationSec: Int?
    let reproNewReportsCount: Int
}

struct OPDDiagRecorderStatus {
    let hasPreviousBoot: Bool
    let autoEventCount: Int
    let klogAvailable: Bool
}

final class OPDLogRecorder {
    static let shared = OPDLogRecorder()

    let logsDirectoryURL: URL
    private let autoEventsURL: URL
    private let ioQueue = DispatchQueue(label: "org.unixnu.opd.logrecorder", qos: .utility)

    /// Active T0 repro capture baseline (persists if user closes & reopens export sheet during repro).
    private(set) var activeReproBaseline: OPDReproBaseline? = nil

    private var initialized = false
    private var lastPersistTs: TimeInterval = 0
    private var lastKlogHead: UInt64 = 0
    private var prevSmmuErr: UInt32 = 0
    private var prevFaultMask: UInt32 = 0
    private var prevNewIps: Int = 0
    private var hasAnomalyBaseline = false
    private var lastAutoFreezeTs: TimeInterval = 0
    private var cachedKlogAvailable = false

    private let maxTelemetryBytes: Int64 = 1_536 * 1024 // 1.5 MiB
    private let maxKlogBytes: Int64 = 2_048 * 1024      // 2.0 MiB
    private let maxAutoEvents = 5

    private init() {
        let base = FileManager.default.homeDirectoryForCurrentUser
            .appendingPathComponent("Library/Logs/OPD2515", isDirectory: true)
        self.logsDirectoryURL = base
        self.autoEventsURL = base.appendingPathComponent("auto-events", isDirectory: true)
    }

    private func ensureInitialized(bootEpoch: UInt64) {
        if initialized { return }
        initialized = true
        let fm = FileManager.default
        try? fm.createDirectory(at: logsDirectoryURL, withIntermediateDirectories: true,
                                attributes: [.posixPermissions: 0o700])
        try? fm.createDirectory(at: autoEventsURL, withIntermediateDirectories: true,
                                attributes: [.posixPermissions: 0o700])

        let markerURL = logsDirectoryURL.appendingPathComponent("boot-id.txt")
        let prevBoot = (try? String(contentsOf: markerURL, encoding: .utf8))?
            .trimmingCharacters(in: .whitespacesAndNewlines) ?? ""
        let curBoot = bootEpoch > 0 ? String(bootEpoch) : "unknown"
        if !prevBoot.isEmpty && prevBoot != curBoot {
            rotateFile(stem: "klog", ext: "log")
            rotateFile(stem: "telemetry", ext: "jsonl")
            archiveCompanionLogsAsPrevious()
        }
        if bootEpoch > 0 {
            try? curBoot.write(to: markerURL, atomically: true, encoding: .utf8)
        }
    }

    private func rotateFile(stem: String, ext: String) {
        let fm = FileManager.default
        let cur = logsDirectoryURL.appendingPathComponent("\(stem)-current.\(ext)")
        let p1 = logsDirectoryURL.appendingPathComponent("\(stem)-prev-1.\(ext)")
        let p2 = logsDirectoryURL.appendingPathComponent("\(stem)-prev-2.\(ext)")
        try? fm.removeItem(at: p2)
        if fm.fileExists(atPath: p1.path) { try? fm.moveItem(at: p1, to: p2) }
        if fm.fileExists(atPath: cur.path) { try? fm.moveItem(at: cur, to: p1) }
    }

    private func archiveCompanionLogsAsPrevious() {
        let cur = logsDirectoryURL.appendingPathComponent("companion-current.log")
        let p1 = logsDirectoryURL.appendingPathComponent("companion-prev-1.log")
        let fm = FileManager.default
        try? fm.removeItem(at: p1)
        if fm.fileExists(atPath: cur.path) { try? fm.moveItem(at: cur, to: p1) }
    }

    /// Lightweight telemetry snapshot struct so we never retain ObjC objects across queues.
    struct TickSnapshot {
        let uptimeMs: UInt64
        let kernelAvailable: Bool
        let cpuPerfMhz: UInt32
        let cpuPrimeMhz: UInt32
        let cpuUsagePct: Double
        let tsensMaxC: Double
        let thermalPressure: UInt8
        let gpuMhz: UInt32
        let gpuBusyPct: UInt8
        let gpuIfpcPct: UInt8
        let fps: Double
        let frameP99Ms: Double
        let socPct: UInt8
        let powerMw: Int32
        let vbatMv: Int32
        let ibatMa: Int32
        let smmuErrCount: UInt32
        let subsysFaultMask: UInt32
        let newIpsCount: Int
    }

    func recordTick(sample: OPDCoreTelemetrySample, bridge: OPDTelemetryBridge, enabled: Bool) {
        let snap = TickSnapshot(
            uptimeMs: sample.uptimeMs,
            kernelAvailable: sample.kernelAvailable,
            cpuPerfMhz: sample.cpuPerfMhz,
            cpuPrimeMhz: sample.cpuPrimeMhz,
            cpuUsagePct: sample.cpuTotalUsage * 100.0,
            tsensMaxC: sample.tsensMaxC,
            thermalPressure: sample.thermalPressure,
            gpuMhz: sample.gpuMhz,
            gpuBusyPct: sample.gpuBusyPct,
            gpuIfpcPct: sample.gpuIfpcPct,
            fps: sample.fps,
            frameP99Ms: sample.frameP99Ms,
            socPct: sample.socPct,
            powerMw: sample.powerMw,
            vbatMv: sample.vbatMv,
            ibatMa: sample.ibatMa,
            smmuErrCount: sample.smmuErrCount,
            subsysFaultMask: sample.subsysFaultMask,
            newIpsCount: sample.newIpsCount
        )
        ioQueue.async { [weak self] in
            self?.processTickLocked(snap, bridge: bridge, enabled: enabled)
        }
    }

    private func processTickLocked(_ s: TickSnapshot, bridge: OPDTelemetryBridge, enabled: Bool) {
        guard enabled else { return }
        let now = Date().timeIntervalSince1970
        ensureInitialized(bootEpoch: bridge.readBootTimeEpochSec())

        // Always watch for sudden anomalies (even between 10s flush intervals).
        var anomalyReason: String? = nil
        if hasAnomalyBaseline {
            if s.smmuErrCount > prevSmmuErr {
                anomalyReason = "smmu-err-\(s.smmuErrCount)"
            } else if prevFaultMask == 0 && s.subsysFaultMask != 0 {
                anomalyReason = String(format: "subsys-fault-0x%x", s.subsysFaultMask)
            } else if s.newIpsCount > prevNewIps {
                anomalyReason = "new-ips-\(s.newIpsCount)"
            }
        }
        prevSmmuErr = s.smmuErrCount
        prevFaultMask = s.subsysFaultMask
        prevNewIps = s.newIpsCount
        hasAnomalyBaseline = true

        let shouldFlush = (now - lastPersistTs >= 10.0) || (anomalyReason != nil)
        guard shouldFlush else { return }
        lastPersistTs = now

        // 1. Append compact telemetry JSONL line.
        let line = String(
            format: "{\"ts\":%.0f,\"upMs\":%llu,\"cpuP\":%u,\"cpuX\":%u,\"cpuPct\":%.1f,\"tMax\":%.1f,\"tPres\":%u,\"gpuMhz\":%u,\"gpuPct\":%u,\"ifpc\":%u,\"fps\":%.1f,\"p99\":%.2f,\"soc\":%u,\"pMw\":%d,\"vMv\":%d,\"iMa\":%d,\"smmu\":%u,\"fMask\":%u,\"ips\":%ld}\n",
            now, s.uptimeMs, s.cpuPerfMhz, s.cpuPrimeMhz, s.cpuUsagePct,
            s.tsensMaxC, s.thermalPressure, s.gpuMhz, s.gpuBusyPct, s.gpuIfpcPct,
            s.fps, s.frameP99Ms, s.socPct, s.powerMw, s.vbatMv, s.ibatMa,
            s.smmuErrCount, s.subsysFaultMask, s.newIpsCount
        )
        let telURL = logsDirectoryURL.appendingPathComponent("telemetry-current.jsonl")
        appendCapped(Data(line.utf8), to: telURL, maxBytes: maxTelemetryBytes)

        // 2. Incrementally drain kern.opd2515.klog when head advanced.
        drainKlogLocked(bridge: bridge)

        // 3. Auto-freeze anomaly snapshot (throttled to >= 30s).
        if let reason = anomalyReason, now - lastAutoFreezeTs >= 30.0 {
            lastAutoFreezeTs = now
            freezeAnomalyEventLocked(reason: reason, snap: s, bridge: bridge)
        }
    }

    private func drainKlogLocked(bridge: OPDTelemetryBridge) {
        let ringSize = UInt64(bridge.readKlogRingSize())
        let head = bridge.readKlogHead()
        guard ringSize > 0 else {
            cachedKlogAvailable = false
            return
        }
        cachedKlogAvailable = true
        if head <= lastKlogHead { return }
        let klogURL = logsDirectoryURL.appendingPathComponent("klog-current.log")
        let oldest = (head > ringSize) ? (head - ringSize) : 0
        var ask: UInt64 = head - lastKlogHead
        var dropped: UInt64 = 0
        if lastKlogHead > 0 && lastKlogHead < oldest {
            dropped = oldest - lastKlogHead
            ask = ringSize
        } else if lastKlogHead == 0 {
            ask = min(head, ringSize)
        }
        guard ask > 0, let data = bridge.readKlogTailBytes(UInt(ask)) else { return }
        if dropped > 0 {
            let note = "\n[opd-recorder] --- ring wrapped: skipped \(dropped) bytes ---\n"
            appendCapped(Data(note.utf8), to: klogURL, maxBytes: maxKlogBytes)
        }
        appendCapped(data, to: klogURL, maxBytes: maxKlogBytes)
        lastKlogHead = head
    }

    private func freezeAnomalyEventLocked(reason: String, snap: TickSnapshot, bridge: OPDTelemetryBridge) {
        let stamp = Self.timestampString()
        let outURL = autoEventsURL.appendingPathComponent("event-\(stamp)-\(reason).txt")
        var body = "OPD2515 Auto-Frozen Anomaly Event\n"
        body += "Time: \(stamp)\nReason: \(reason)\n"
        body += "UptimeMs: \(snap.uptimeMs) | SMMU: \(snap.smmuErrCount) | FaultMask: 0x\(String(snap.subsysFaultMask, radix: 16)) | NewIPS: \(snap.newIpsCount)\n"
        body += String(format: "TempMax: %.1f C | Power: %d mW | VBAT: %d mV | SOC: %u%% | FPS: %.1f (P99 %.2f ms)\n",
                       snap.tsensMaxC, snap.powerMw, snap.vbatMv, snap.socPct, snap.fps, snap.frameP99Ms)
        if let wifi = bridge.readSysctlString("kern.opd2515.wifi_diag", maxBytes: 4096) {
            body += "\n--- wifi_diag ---\n\(wifi)\n"
        }
        if let kdata = bridge.readKlogTailBytes(32 * 1024),
           let kstr = String(data: kdata, encoding: .utf8) ?? String(data: kdata, encoding: .isoLatin1) {
            body += "\n--- klog tail (32 KiB) ---\n\(kstr)\n"
        }
        let sanitized = OPDLogSanitizer.sanitize(body)
        try? sanitized.write(to: outURL, atomically: true, encoding: .utf8)
        pruneAutoEventsLocked()
    }

    private func pruneAutoEventsLocked() {
        let fm = FileManager.default
        guard let files = try? fm.contentsOfDirectory(at: autoEventsURL, includingPropertiesForKeys: [.contentModificationDateKey]) else {
            return
        }
        let sorted = files.sorted { a, b in
            let da = (try? a.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
            let db = (try? b.resourceValues(forKeys: [.contentModificationDateKey]).contentModificationDate) ?? .distantPast
            return da > db
        }
        if sorted.count > maxAutoEvents {
            for old in sorted.dropFirst(maxAutoEvents) {
                try? fm.removeItem(at: old)
            }
        }
    }

    private func appendCapped(_ data: Data, to url: URL, maxBytes: Int64) {
        guard !data.isEmpty else { return }
        let fm = FileManager.default
        if !fm.fileExists(atPath: url.path) {
            try? data.write(to: url, options: .atomic)
            return
        }
        if let attrs = try? fm.attributesOfItem(atPath: url.path),
           let sz = attrs[.size] as? Int64, sz + Int64(data.count) > maxBytes {
            // Keep the newest ~70% to avoid trimming on every tick.
            let keep = Int(maxBytes * 7 / 10)
            if let existing = try? Data(contentsOf: url) {
                var combined = Data()
                if existing.count + data.count > keep {
                    let drop = (existing.count + data.count) - keep
                    if drop < existing.count {
                        combined.append(existing.subdata(in: drop..<existing.count))
                    }
                    combined.append(data)
                } else {
                    combined.append(existing)
                    combined.append(data)
                }
                try? combined.write(to: url, options: .atomic)
                return
            }
        }
        if let fh = try? FileHandle(forWritingTo: url) {
            _ = try? fh.seekToEnd()
            try? fh.write(contentsOf: data)
            try? fh.close()
        }
    }

    func fetchStatus(bridge: OPDTelemetryBridge, completion: @escaping (OPDDiagRecorderStatus) -> Void) {
        ioQueue.async { [weak self] in
            guard let self else { return }
            self.ensureInitialized(bootEpoch: bridge.readBootTimeEpochSec())
            let fm = FileManager.default
            let hasPrev = fm.fileExists(atPath: self.logsDirectoryURL.appendingPathComponent("klog-prev-1.log").path)
                || fm.fileExists(atPath: self.logsDirectoryURL.appendingPathComponent("telemetry-prev-1.jsonl").path)
            let cnt = (try? fm.contentsOfDirectory(atPath: self.autoEventsURL.path).count) ?? 0
            let klogOk = bridge.readKlogRingSize() > 0 || self.cachedKlogAvailable
            let st = OPDDiagRecorderStatus(hasPreviousBoot: hasPrev, autoEventCount: cnt, klogAvailable: klogOk)
            DispatchQueue.main.async { completion(st) }
        }
    }

    func startReproCapture(bridge: OPDTelemetryBridge, completion: @escaping (OPDReproBaseline) -> Void) {
        ioQueue.async { [weak self] in
            guard let self else { return }
            self.ensureInitialized(bootEpoch: bridge.readBootTimeEpochSec())
            self.drainKlogLocked(bridge: bridge)
            let now = Date()
            let iso = Self.logShowTimestampString(now)
            let head = bridge.readKlogHead()
            let klogSnap: String
            if let raw = bridge.readKlogTailBytes(512 * 1024) {
                klogSnap = String(data: raw, encoding: .utf8) ?? String(data: raw, encoding: .isoLatin1) ?? ""
            } else {
                klogSnap = ""
            }
            var ipsNames = Set<String>()
            var hangNames = Set<String>()
            var smmuErr: UInt32 = 0
            var faultMask: UInt32 = 0
            DispatchQueue.main.sync {
                for p in bridge.recentIpsPaths(withLimit: 64) {
                    ipsNames.insert(URL(fileURLWithPath: p).lastPathComponent)
                }
                for p in bridge.recentHangDiagPaths(withLimit: 32) {
                    hangNames.insert(URL(fileURLWithPath: p).lastPathComponent)
                }
                let snap = bridge.buildSanitizedSnapshotDictionary()
                let core = (snap["core"] as? [String: Any]) ?? [:]
                smmuErr = UInt32(max(0, core["smmuErrCount"] as? Int ?? 0))
                if let hex = core["subsysFaultMask"] as? String {
                    let cleanHex = hex.hasPrefix("0x") ? String(hex.dropFirst(2)) : hex
                    faultMask = UInt32(cleanHex, radix: 16) ?? 0
                }
            }
            let baseline = OPDReproBaseline(
                startedAt: now,
                startIso: iso,
                klogHead: head,
                klogTailSnapshot: klogSnap,
                smmuErrCount: smmuErr,
                subsysFaultMask: faultMask,
                existingIpsNames: ipsNames,
                existingHangNames: hangNames
            )
            DispatchQueue.main.async {
                self.activeReproBaseline = baseline
                completion(baseline)
            }
        }
    }

    func cancelReproCapture() {
        activeReproBaseline = nil
    }

    func exportDiagnosticBundle(
        bridge: OPDTelemetryBridge,
        category: OPDDiagCategory,
        note: String,
        triggerSteps: String = "",
        reproBaseline: OPDReproBaseline? = nil,
        includePreviousBoot: Bool,
        includeUnifiedLog: Bool,
        completion: @escaping (Result<OPDDiagExportResult, Error>) -> Void
    ) {
        ioQueue.async { [weak self] in
            guard let self else { return }
            do {
                let result = try self.performExportLocked(
                    bridge: bridge,
                    category: category,
                    note: note,
                    triggerSteps: triggerSteps,
                    reproBaseline: reproBaseline,
                    includePreviousBoot: includePreviousBoot,
                    includeUnifiedLog: includeUnifiedLog
                )
                DispatchQueue.main.async {
                    if reproBaseline != nil {
                        self.activeReproBaseline = nil
                    }
                    completion(.success(result))
                }
            } catch {
                DispatchQueue.main.async { completion(.failure(error)) }
            }
        }
    }

    private func performExportLocked(
        bridge: OPDTelemetryBridge,
        category: OPDDiagCategory,
        note: String,
        triggerSteps: String,
        reproBaseline: OPDReproBaseline?,
        includePreviousBoot: Bool,
        includeUnifiedLog: Bool
    ) throws -> OPDDiagExportResult {
        ensureInitialized(bootEpoch: bridge.readBootTimeEpochSec())
        drainKlogLocked(bridge: bridge)

        let fm = FileManager.default
        let stamp = Self.timestampString()
        let folderName = "opd2515-diag-\(stamp)"
        let stageParent = fm.temporaryDirectory.appendingPathComponent("opd-diag-\(UUID().uuidString)", isDirectory: true)
        let stage = stageParent.appendingPathComponent(folderName, isDirectory: true)
        try fm.createDirectory(at: stage, withIntermediateDirectories: true)
        defer { try? fm.removeItem(at: stageParent) }

        // 1. Hardware snapshot on main/bridge (safe sysctl reads).
        var snapDict: [String: Any] = [:]
        var snapMd = ""
        var ipsPaths: [String] = []
        var hangPaths: [String] = []
        DispatchQueue.main.sync {
            snapDict = bridge.buildSanitizedSnapshotDictionary()
            snapMd = bridge.buildSanitizedSnapshotMarkdown()
            ipsPaths = bridge.recentIpsPaths(withLimit: 64)
            hangPaths = bridge.recentHangDiagPaths(withLimit: 32)
        }
        if let jdata = try? JSONSerialization.data(withJSONObject: snapDict, options: [.prettyPrinted, .sortedKeys]),
           let jstr = String(data: jdata, encoding: .utf8) {
            try OPDLogSanitizer.sanitize(jstr).write(to: stage.appendingPathComponent("hardware.json"), atomically: true, encoding: .utf8)
        }
        try OPDLogSanitizer.sanitize(snapMd).write(to: stage.appendingPathComponent("hardware.md"), atomically: true, encoding: .utf8)

        // 2. Diagnostic sysctls (non-root safe).
        let sysctlNames = [
            "kern.opd2515.build_info",
            "kern.version",
            "kern.bootargs",
            "hw.model",
            "kern.opd2515.wifi_diag",
            "kern.opd2515.usb_status",
            "kern.opd2515_fastchg_log",
            "kern.opd2515_penchg_status",
            "kern.qbt_firmware"
        ]
        var sysOut = ""
        var buildInfo = "unavailable"
        for name in sysctlNames {
            let val = bridge.readSysctlString(name, maxBytes: 32 * 1024) ?? "<unavailable>"
            if name == "kern.opd2515.build_info" && val != "<unavailable>" { buildInfo = val }
            sysOut += "=== \(name) ===\n\(val)\n\n"
        }
        sysOut += "=== kern.qbt_boot ===\n\(Self.readSysctlInt("kern.qbt_boot").map(String.init) ?? "<unavailable>")\n\n"
        sysOut += "=== kern.qbt_power_on ===\n\(Self.readSysctlInt("kern.qbt_power_on").map(String.init) ?? "<unavailable>")\n\n"
        sysOut += "=== kern.opd2515.klog_ring_size ===\n\(bridge.readKlogRingSize())\n"
        sysOut += "=== kern.opd2515.klog_head ===\n\(bridge.readKlogHead())\n"
        try OPDLogSanitizer.sanitize(sysOut).write(to: stage.appendingPathComponent("sysctls.txt"), atomically: true, encoding: .utf8)

        // 3. External firmware inventory & SHA-256.
        let fwDir = fm.homeDirectoryForCurrentUser.appendingPathComponent("Library/Firmware", isDirectory: true)
        let fwNames = ["vpu40_1v.mbn", "sensors_registry.bin"]
        var fwReport: [[String: Any]] = []
        var missingFw: [String] = []
        for fn in fwNames {
            let p = fwDir.appendingPathComponent(fn)
            if fm.fileExists(atPath: p.path),
               let attrs = try? fm.attributesOfItem(atPath: p.path),
               let sz = attrs[.size] as? Int64 {
                let hash = Self.sha256File(p) ?? "error"
                fwReport.append(["name": fn, "exists": true, "bytes": sz, "sha256": hash])
            } else {
                fwReport.append(["name": fn, "exists": false])
                missingFw.append(fn)
            }
        }
        if let fdata = try? JSONSerialization.data(withJSONObject: fwReport, options: [.prettyPrinted]) {
            try fdata.write(to: stage.appendingPathComponent("firmware.json"))
        }

        // 4. Kernel log ring (current + optional prev-1).
        let klogCur = logsDirectoryURL.appendingPathComponent("klog-current.log")
        if fm.fileExists(atPath: klogCur.path) {
            copySanitizedTail(from: klogCur, to: stage.appendingPathComponent("klog-current.log"), maxBytes: 1_024 * 1024)
        } else if let live = bridge.readKlogTailBytes(512 * 1024),
                  let str = String(data: live, encoding: .utf8) ?? String(data: live, encoding: .isoLatin1) {
            try OPDLogSanitizer.sanitize(str).write(to: stage.appendingPathComponent("klog-current.log"), atomically: true, encoding: .utf8)
        }
        let telCur = logsDirectoryURL.appendingPathComponent("telemetry-current.jsonl")
        if fm.fileExists(atPath: telCur.path) {
            copySanitizedTail(from: telCur, to: stage.appendingPathComponent("telemetry-current.jsonl"), maxBytes: 1_024 * 1024)
        }
        if includePreviousBoot {
            for fn in ["klog-prev-1.log", "telemetry-prev-1.jsonl"] {
                let src = logsDirectoryURL.appendingPathComponent(fn)
                if fm.fileExists(atPath: src.path) {
                    copySanitizedTail(from: src, to: stage.appendingPathComponent(fn), maxBytes: 1_024 * 1024)
                }
            }
        }

        // 5. Companion logs tails (explicitly excluding /tmp/opd-rime-logs!).
        let companionSources: [(String, String)] = [
            ("/tmp/opd-touch-ui.log", "opd-touch-ui.log"),
            ("/var/log/opd-unlockd.err", "opd-unlockd.err"),
            ("/tmp/opd-pen-bridge.log", "opd-pen-bridge.log"),
            ("/tmp/opd-pen-bridge-stdout.log", "opd-pen-bridge-stdout.log")
        ]
        var compCombined = ""
        for (srcPath, label) in companionSources {
            let u = URL(fileURLWithPath: srcPath)
            if fm.fileExists(atPath: u.path) {
                let tail = readTailString(u, maxBytes: 200 * 1024)
                let clean = OPDLogSanitizer.sanitize(tail)
                try? clean.write(to: stage.appendingPathComponent(label), atomically: true, encoding: .utf8)
                compCombined += "=== \(label) ===\n\(clean.suffix(4096))\n"
            }
        }
        if !compCombined.isEmpty {
            try? compCombined.write(to: logsDirectoryURL.appendingPathComponent("companion-current.log"), atomically: true, encoding: .utf8)
        }

        // 6. Recent .ips crash & kernel panic summaries (read up to 8 MiB per file so large multi-thread
        //    Electron/Chromium/WeChat .ips JSONs are never truncated mid-parse) + sanitized raw copies in crashes/.
        var ipsContentByName: [String: String] = [:]
        var ipsInputs: [OPDDiagReportInput] = []
        for path in ipsPaths {
            let name = URL(fileURLWithPath: path).lastPathComponent
            let text = Self.readHeadString(URL(fileURLWithPath: path), maxBytes: 8 * 1024 * 1024)
            ipsContentByName[name] = text
            ipsInputs.append(OPDDiagReportInput(fileName: name, content: text))
        }
        let ipsBundle = OPDDiagCore.summarizeIpsReports(
            ipsInputs,
            maxDistinctProcesses: 10,
            maxFramesPerReport: 25,
            maxRawPanics: 2,
            maxRawUserCrashes: 5
        )
        try OPDLogSanitizer.sanitize(ipsBundle.summaryText).write(to: stage.appendingPathComponent("ips-summary.txt"), atomically: true, encoding: .utf8)

        if !ipsBundle.selectedRawFiles.isEmpty {
            let crashesDir = stage.appendingPathComponent("crashes", isDirectory: true)
            try? fm.createDirectory(at: crashesDir, withIntermediateDirectories: true)
            for name in ipsBundle.selectedRawFiles {
                guard let rawText = ipsContentByName[name], !rawText.isEmpty else { continue }
                let capped = rawText.utf8.count > 2 * 1024 * 1024
                    ? String(rawText.prefix(2 * 1024 * 1024))
                    : rawText
                try? OPDLogSanitizer.sanitize(capped).write(to: crashesDir.appendingPathComponent(name), atomically: true, encoding: .utf8)
            }
        }

        // 6b. Recent .spin / .hang / .diag freeze & high-load reports (read up to 2 MiB; multi-process stacks)
        //     + up to 2 deduplicated sanitized raw excerpts in hangs/.
        var hangContentByName: [String: String] = [:]
        var hangInputs: [OPDDiagReportInput] = []
        for path in hangPaths {
            let name = URL(fileURLWithPath: path).lastPathComponent
            let text = Self.readHeadString(URL(fileURLWithPath: path), maxBytes: 2 * 1024 * 1024)
            hangContentByName[name] = text
            hangInputs.append(OPDDiagReportInput(fileName: name, content: text))
        }
        let hangBundle = OPDDiagCore.summarizeHangReports(
            hangInputs,
            maxDistinctReports: 8,
            maxStackLinesPerReport: 90,
            maxProcessesPerReport: 3,
            maxRawHangs: 2
        )
        try OPDLogSanitizer.sanitize(hangBundle.summaryText).write(to: stage.appendingPathComponent("hang-summary.txt"), atomically: true, encoding: .utf8)

        if !hangBundle.selectedRawFiles.isEmpty {
            let hangsDir = stage.appendingPathComponent("hangs", isDirectory: true)
            try? fm.createDirectory(at: hangsDir, withIntermediateDirectories: true)
            for name in hangBundle.selectedRawFiles {
                guard let rawText = hangContentByName[name], !rawText.isEmpty else { continue }
                let capped = rawText.utf8.count > 512 * 1024
                    ? String(rawText.prefix(512 * 1024))
                    : rawText
                try? OPDLogSanitizer.sanitize(capped).write(to: hangsDir.appendingPathComponent(name), atomically: true, encoding: .utf8)
            }
        }

        // 6c. Sanitized live process + memory snapshot (comm only, no CLI args).
        let psOut = Self.runBoundedCommand("/bin/ps", arguments: ["-axo", "pid,ppid,state,%cpu,%mem,rss,etime,comm"], maxBytes: 256 * 1024, timeoutSec: 2.0)
        let vmOut = Self.runBoundedCommand("/usr/bin/vm_stat", arguments: [], maxBytes: 32 * 1024, timeoutSec: 2.0)
        let procSnap = OPDDiagCore.formatProcessSnapshot(psOutput: psOut, vmStatOutput: vmOut)
        try OPDLogSanitizer.sanitize(procSnap).write(to: stage.appendingPathComponent("process-snapshot.txt"), atomically: true, encoding: .utf8)

        // 7. Auto-frozen anomaly events (already sanitized on write).
        if let evs = try? fm.contentsOfDirectory(at: autoEventsURL, includingPropertiesForKeys: nil), !evs.isEmpty {
            let evDst = stage.appendingPathComponent("auto-events", isDirectory: true)
            try? fm.createDirectory(at: evDst, withIntermediateDirectories: true)
            for ev in evs {
                try? fm.copyItem(at: ev, to: evDst.appendingPathComponent(ev.lastPathComponent))
            }
        }

        // 8. Optional macOS unified log (last 5m noise-filtered error+fault/kernel/Metal/spindump, 6s & 512 KiB)
        //    plus a focused 15m GPU/AdrenoMetal/spindump excerpt (preserving Info-level Metal messages).
        if includeUnifiedLog {
            let ulog = Self.captureUnifiedLog(
                window: "5m",
                predicate: OPDDiagCore.unifiedLogPredicate(),
                includeInfo: false,
                maxBytes: 512 * 1024,
                timeoutSec: 6.0
            )
            try OPDLogSanitizer.sanitize(ulog).write(to: stage.appendingPathComponent("unified-log-5m.txt"), atomically: true, encoding: .utf8)

            let gpuLog = Self.captureUnifiedLog(
                window: "15m",
                predicate: OPDDiagCore.gpuMetalLogPredicate(),
                includeInfo: true,
                maxBytes: 256 * 1024,
                timeoutSec: 3.5
            )
            try OPDLogSanitizer.sanitize(gpuLog).write(to: stage.appendingPathComponent("gpu-metal-log.txt"), atomically: true, encoding: .utf8)
        }

        // 8b. Repro T0 -> T1 differential window capture (when active) & structured repro.json.
        var reproDurationSec: Int? = nil
        var reproNewReports: [String] = []
        if let base = reproBaseline {
            let endDate = Date()
            let endIso = Self.logShowTimestampString(endDate)
            let dur = max(0, Int(endDate.timeIntervalSince(base.startedAt)))
            reproDurationSec = dur
            let endHead = bridge.readKlogHead()
            let liveAfter: String
            if let raw = bridge.readKlogTailBytes(512 * 1024) {
                liveAfter = String(data: raw, encoding: .utf8) ?? String(data: raw, encoding: .isoLatin1) ?? ""
            } else {
                liveAfter = ""
            }
            let klogDelta = OPDDiagCore.computeKlogDelta(
                before: base.klogTailSnapshot,
                after: liveAfter,
                beforeHead: base.klogHead,
                afterHead: endHead
            )
            try OPDLogSanitizer.sanitize(klogDelta).write(
                to: stage.appendingPathComponent("klog-delta.log"),
                atomically: true,
                encoding: .utf8
            )

            let curIpsSet = Set(ipsPaths.map { URL(fileURLWithPath: $0).lastPathComponent })
            let curHangSet = Set(hangPaths.map { URL(fileURLWithPath: $0).lastPathComponent })
            let newIps = curIpsSet.subtracting(base.existingIpsNames)
            let newHangs = curHangSet.subtracting(base.existingHangNames)
            reproNewReports = Array(newIps.union(newHangs)).sorted()

            let coreNow = (snapDict["core"] as? [String: Any]) ?? [:]
            let smmuNow = coreNow["smmuErrCount"] as? Int ?? 0
            let fMaskNow = coreNow["subsysFaultMask"] as? String ?? "0x0"
            var diffTxt = "=== Repro Capture Window (T0 -> T1) ===\n"
            diffTxt += "T0: \(base.startIso) (klog_head=\(base.klogHead), smmu_err=\(base.smmuErrCount), fault_mask=0x\(String(base.subsysFaultMask, radix: 16)))\n"
            diffTxt += "T1: \(endIso) (klog_head=\(endHead), smmu_err=\(smmuNow), fault_mask=\(fMaskNow))\n"
            diffTxt += "Duration: \(dur)s\n"
            diffTxt += "klog_delta_bytes: \(klogDelta.utf8.count)\n"
            diffTxt += "New DiagnosticReports (\(reproNewReports.count)): \(reproNewReports.isEmpty ? "(none)" : reproNewReports.joined(separator: ", "))\n"
            try OPDLogSanitizer.sanitize(diffTxt).write(
                to: stage.appendingPathComponent("repro-diff.txt"),
                atomically: true,
                encoding: .utf8
            )

            let uRepro = Self.captureUnifiedLogRange(
                startIso: base.startIso,
                endIso: endIso,
                predicate: OPDDiagCore.unifiedLogPredicate(),
                includeInfo: false,
                maxBytes: 256 * 1024,
                timeoutSec: 5.0
            )
            try OPDLogSanitizer.sanitize(uRepro).write(
                to: stage.appendingPathComponent("unified-log-repro.txt"),
                atomically: true,
                encoding: .utf8
            )
            let gRepro = Self.captureUnifiedLogRange(
                startIso: base.startIso,
                endIso: endIso,
                predicate: OPDDiagCore.gpuMetalLogPredicate(),
                includeInfo: true,
                maxBytes: 128 * 1024,
                timeoutSec: 3.5
            )
            try OPDLogSanitizer.sanitize(gRepro).write(
                to: stage.appendingPathComponent("gpu-metal-log-repro.txt"),
                atomically: true,
                encoding: .utf8
            )
        }

        let cleanSteps = OPDLogSanitizer.sanitize(triggerSteps.trimmingCharacters(in: .whitespacesAndNewlines))
        let stepLines = cleanSteps
            .components(separatedBy: .newlines)
            .map { $0.trimmingCharacters(in: .whitespaces) }
            .filter { !$0.isEmpty }
        let reproJsonObj: [String: Any] = [
            "schema": "opd2515-repro-v1",
            "timestamp": stamp,
            "category": category.rawValue,
            "note": OPDLogSanitizer.sanitize(note.trimmingCharacters(in: .whitespacesAndNewlines)),
            "trigger_steps": stepLines,
            "repro_window_used": reproBaseline != nil,
            "repro_duration_sec": reproDurationSec ?? 0,
            "repro_new_reports": reproNewReports,
        ]
        if let rData = try? JSONSerialization.data(withJSONObject: reproJsonObj, options: [.prettyPrinted, .sortedKeys]) {
            try rData.write(to: stage.appendingPathComponent("repro.json"))
        }

        // 9. Auto-triage SUMMARY.md.
        let summary = buildSummaryMarkdown(
            stamp: stamp,
            category: category,
            note: note,
            triggerSteps: stepLines,
            reproDurationSec: reproDurationSec,
            reproNewReports: reproNewReports,
            buildInfo: buildInfo,
            snapDict: snapDict,
            missingFw: missingFw,
            ipsHeadlines: ipsBundle.headlines,
            panicCount: ipsBundle.panicCount,
            hangHeadlines: hangBundle.headlines,
            hasKlog: fm.fileExists(atPath: stage.appendingPathComponent("klog-current.log").path)
        )
        try summary.write(to: stage.appendingPathComponent("SUMMARY.md"), atomically: true, encoding: .utf8)

        // 10. Compress to ~/Desktop/opd2515-diag-<stamp>.zip via ditto.
        let desktop = fm.homeDirectoryForCurrentUser.appendingPathComponent("Desktop", isDirectory: true)
        try? fm.createDirectory(at: desktop, withIntermediateDirectories: true)
        let zipURL = desktop.appendingPathComponent("\(folderName).zip")
        try? fm.removeItem(at: zipURL)

        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/ditto")
        proc.arguments = ["-c", "-k", "--norsrc", "--keepParent", stage.path, zipURL.path]
        try proc.run()
        proc.waitUntilExit()
        guard proc.terminationStatus == 0, fm.fileExists(atPath: zipURL.path) else {
            throw NSError(domain: "OPDLogRecorder", code: Int(proc.terminationStatus),
                          userInfo: [NSLocalizedDescriptionKey: "ditto 打包失败 (exit \(proc.terminationStatus))"])
        }
        let sz = (try? fm.attributesOfItem(atPath: zipURL.path)[.size] as? Int64) ?? 0
        let ghTitle = note.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            ? "[Bug] \(category.rawValue)"
            : "[Bug] \(category.rawValue): \(note.trimmingCharacters(in: .whitespacesAndNewlines))"
        let ghURL = OPDDiagCore.buildGitHubIssueURL(
            title: ghTitle,
            category: category.rawValue,
            buildInfo: buildInfo,
            summary: summary,
            triggerSteps: cleanSteps
        )
        return OPDDiagExportResult(
            zipURL: zipURL,
            summary: summary,
            sizeBytes: sz,
            buildInfo: buildInfo,
            githubIssueURL: ghURL,
            reproDurationSec: reproDurationSec,
            reproNewReportsCount: reproNewReports.count
        )
    }

    private func buildSummaryMarkdown(
        stamp: String,
        category: OPDDiagCategory,
        note: String,
        triggerSteps: [String],
        reproDurationSec: Int?,
        reproNewReports: [String],
        buildInfo: String,
        snapDict: [String: Any],
        missingFw: [String],
        ipsHeadlines: [String],
        panicCount: Int,
        hangHeadlines: [String],
        hasKlog: Bool
    ) -> String {
        let core = (snapDict["core"] as? [String: Any]) ?? [:]
        let uptimeSec = (snapDict["uptimeMs"] as? Double ?? 0) / 1000.0
        let smmuErr = core["smmuErrCount"] as? Int ?? 0
        let fMask = core["subsysFaultMask"] as? String ?? "0x0"
        let tMax = core["tsensMaxC"] as? Double ?? 0
        let tPres = core["thermalPressure"] as? Int ?? 0
        let soc = core["socPct"] as? Int ?? 0
        let pMw = core["powerMw"] as? Int ?? 0
        let vMv = core["vbatMv"] as? Int ?? 0
        let fps = core["fps"] as? Double ?? 0
        let p99 = core["frameP99Ms"] as? Double ?? 0
        let newIps = snapDict["newIpsCount"] as? Int ?? 0

        var flags: [String] = []
        if smmuErr > 0 {
            var badCbs: [String] = []
            if let smmu = snapDict["smmu"] as? [[String: Any]] {
                for row in smmu where (row["fault"] as? Bool) == true {
                    badCbs.append("CB\(row["cb"] ?? "?")=\(row["fsr"] ?? "?")")
                }
            }
            flags.append("`SMMU_ERR=\(smmuErr)` (\(badCbs.joined(separator: ", ")))")
        }
        if fMask != "0x0" { flags.append("`SUBSYS_FAULT=\(fMask)`") }
        if !missingFw.isEmpty { flags.append("缺少外置固件: `\(missingFw.joined(separator: ", "))`") }
        if tMax >= 85.0 || tPres > 0 { flags.append(String(format: "高温/温控压力: `%.1f°C` (pressure=%d)", tMax, tPres)) }
        if vMv > 0 && vMv < 3450 { flags.append("电池电压偏低: `\(vMv) mV`") }
        if panicCount > 0 { flags.append("**检测到内核 Panic 报告: `\(panicCount)`**") }
        if newIps > 0 { flags.append("本次启动新增 `.ips` 崩溃: `\(newIps)`") }
        if !hasKlog { flags.append("未获取到内核 `klog`（请升级至支持 `kern.opd2515.klog` 的内核）") }

        let cleanNote = OPDLogSanitizer.sanitize(note.trimmingCharacters(in: .whitespacesAndNewlines))
        var md = "# OPD2515 诊断摘要 (\(stamp))\n\n"
        md += "- **分类**: \(category.rawValue)\n"
        if !cleanNote.isEmpty { md += "- **用户备注**: \(cleanNote)\n" }
        if let dur = reproDurationSec {
            let nr = reproNewReports.isEmpty ? "无新增崩溃" : "新增报告: `\(reproNewReports.joined(separator: ", "))`"
            md += "- **复现录制窗口 (T0→T1)**: `\(dur)s` · \(nr)\n"
        }
        md += "- **构建指纹**: `\(OPDLogSanitizer.sanitize(buildInfo))`\n"
        md += "- **脱敏状态**: 已自动脱敏（SSID/BSSID/MAC/IP/用户名/序列号/邮箱；已排除输入法日志）\n"
        md += String(format: "- **运行态**: uptime `%.0fs` | 电量 `%d%%` (`%d mW`, `%d mV`) | 峰值温度 `%.1f°C` | `%.1f fps` (`P99 %.2f ms`)\n",
                     uptimeSec, soc, pMw, vMv, tMax, fps, p99)
        md += "- **健康标记**: \(flags.isEmpty ? "无自动告警（`smmu_err=0`, `fault_mask=0x0`）" : flags.joined(separator: " · "))\n"
        if !triggerSteps.isEmpty {
            md += "\n## 触发操作步骤\n"
            for (idx, step) in triggerSteps.enumerated() {
                md += "\(idx + 1). \(step)\n"
            }
        }
        if !ipsHeadlines.isEmpty {
            md += "\n## 最近崩溃 / Panic 报告 (`.ips`, 按进程去重)\n"
            for h in ipsHeadlines.prefix(12) { md += "- \(OPDLogSanitizer.sanitize(h))\n" }
        }
        if !hangHeadlines.isEmpty {
            md += "\n## 最近卡死 / 高负载报告 (`.spin` / `.hang` / `.diag`)\n"
            for h in hangHeadlines.prefix(8) { md += "- \(OPDLogSanitizer.sanitize(h))\n" }
        }
        return md
    }

    private func copySanitizedTail(from src: URL, to dst: URL, maxBytes: Int) {
        let str = readTailString(src, maxBytes: maxBytes)
        try? OPDLogSanitizer.sanitize(str).write(to: dst, atomically: true, encoding: .utf8)
    }

    private func readTailString(_ url: URL, maxBytes: Int) -> String {
        guard let fh = try? FileHandle(forReadingFrom: url) else { return "" }
        defer { try? fh.close() }
        let end = (try? fh.seekToEnd()) ?? 0
        if end == 0 { return "" }
        let want = UInt64(maxBytes)
        if end > want { _ = try? fh.seek(toOffset: end - want) } else { _ = try? fh.seek(toOffset: 0) }
        let data = (try? fh.readToEnd()) ?? Data()
        return String(data: data, encoding: .utf8) ?? String(data: data, encoding: .isoLatin1) ?? ""
    }

    private static func readSysctlInt(_ name: String) -> Int32? {
        var v: Int32 = 0
        var sz = MemoryLayout<Int32>.size
        guard sysctlbyname(name, &v, &sz, nil, 0) == 0 else { return nil }
        return v
    }

    private static func sha256File(_ url: URL) -> String? {
        guard let fh = try? FileHandle(forReadingFrom: url) else { return nil }
        defer { try? fh.close() }
        var ctx = CC_SHA256_CTX()
        CC_SHA256_Init(&ctx)
        while true {
            let chunk = (try? fh.read(upToCount: 65536)) ?? Data()
            if chunk.isEmpty { break }
            chunk.withUnsafeBytes { ptr in
                _ = CC_SHA256_Update(&ctx, ptr.baseAddress, CC_LONG(chunk.count))
            }
        }
        var digest = [UInt8](repeating: 0, count: Int(CC_SHA256_DIGEST_LENGTH))
        CC_SHA256_Final(&digest, &ctx)
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    private static func readHeadString(_ url: URL, maxBytes: Int) -> String {
        guard let fh = try? FileHandle(forReadingFrom: url) else { return "" }
        defer { try? fh.close() }
        let data = (try? fh.read(upToCount: maxBytes)) ?? Data()
        return String(data: data, encoding: .utf8) ?? String(data: data, encoding: .isoLatin1) ?? ""
    }

    private static func runBoundedCommand(
        _ executable: String,
        arguments: [String],
        maxBytes: Int,
        timeoutSec: TimeInterval
    ) -> String {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: executable)
        proc.arguments = arguments
        let pipe = Pipe()
        proc.standardOutput = pipe
        proc.standardError = FileHandle.nullDevice
        var collected = Data()
        let sem = DispatchSemaphore(value: 0)
        DispatchQueue.global(qos: .utility).async {
            collected = (try? pipe.fileHandleForReading.readToEnd()) ?? Data()
            sem.signal()
        }
        do {
            try proc.run()
        } catch {
            return "(\(executable) failed to launch: \(error.localizedDescription))\n"
        }
        let deadline = Date().addingTimeInterval(timeoutSec)
        while proc.isRunning && Date() < deadline {
            Thread.sleep(forTimeInterval: 0.05)
        }
        if proc.isRunning {
            proc.terminate()
        }
        _ = sem.wait(timeout: .now() + 0.5)
        if collected.count > maxBytes {
            collected = collected.subdata(in: (collected.count - maxBytes)..<collected.count)
        }
        return String(data: collected, encoding: .utf8) ?? String(data: collected, encoding: .isoLatin1) ?? ""
    }

    private static func captureUnifiedLog(
        window: String,
        predicate: String,
        includeInfo: Bool,
        maxBytes: Int,
        timeoutSec: TimeInterval
    ) -> String {
        var args = ["show", "--last", window, "--style", "compact", "--no-debug"]
        if !includeInfo {
            args.append("--no-info")
        }
        args.append(contentsOf: ["--predicate", predicate])
        let str = runBoundedCommand("/usr/bin/log", arguments: args, maxBytes: maxBytes, timeoutSec: timeoutSec)
        return str.isEmpty ? "(no recent unified log entries matching filter)\n" : str
    }

    private static func captureUnifiedLogRange(
        startIso: String,
        endIso: String,
        predicate: String,
        includeInfo: Bool,
        maxBytes: Int,
        timeoutSec: TimeInterval
    ) -> String {
        var args = ["show", "--start", startIso, "--end", endIso, "--style", "compact", "--no-debug"]
        if !includeInfo {
            args.append("--no-info")
        }
        args.append(contentsOf: ["--predicate", predicate])
        let str = runBoundedCommand("/usr/bin/log", arguments: args, maxBytes: maxBytes, timeoutSec: timeoutSec)
        return str.isEmpty ? "(no unified log entries in repro window)\n" : str
    }

    private static func logShowTimestampString(_ date: Date) -> String {
        let df = DateFormatter()
        df.dateFormat = "yyyy-MM-dd HH:mm:ss"
        return df.string(from: date)
    }

    private static func timestampString() -> String {
        let df = DateFormatter()
        df.dateFormat = "yyyyMMdd-HHmmss"
        return df.string(from: Date())
    }
}
