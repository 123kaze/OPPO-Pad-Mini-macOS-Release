// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure Foundation diagnostic crash/hang scene analyzer, per-process .ips deduplicator,
// multi-process .spin/.hang/.diag stack summarizer, process snapshot formatter, and
// noise-filtered unified log predicates. Shared directly by OPDTouchControl
// and host-side Gate C Swift unit tests (privacy redaction lives in OPDLogSanitizer.swift).

import Foundation

struct OPDDiagReportInput {
    let fileName: String
    let content: String
}

struct OPDDiagSummaryBundle {
    let headlines: [String]
    let summaryText: String
    let totalReports: Int
    let distinctGroups: Int
    let panicCount: Int
    let selectedRawFiles: [String]
}

enum OPDDiagCore {
    /// Noise-filtered macOS unified log predicate for 5-minute diagnostic bundles:
    /// - Captures errors/faults, kernel logs, AdrenoMetal (`native-metal:` / `NativeAdrenoMetal`),
    ///   and `spindump` hang detector notices.
    /// - Suppresses high-rate SkyLight `hid_event_callback: Invalid event type` touch digitizer spam,
    ///   repetitive `powerd` batteryHealth errors, and default-level TCP/UDP flow spam that otherwise
    ///   evict >4 minutes of logs from bounded buffers.
    static func unifiedLogPredicate() -> String {
        return "eventType == logEvent AND ("
            + "messageType >= 16 OR senderImagePath CONTAINS \"kernel\" "
            + "OR eventMessage CONTAINS \"native-metal:\" "
            + "OR eventMessage CONTAINS \"NativeAdrenoMetal\" "
            + "OR process == \"spindump\""
            + ") AND NOT ("
            + "process == \"WindowServer\" AND eventMessage CONTAINS \"hid_event_callback: Invalid event type\""
            + ") AND NOT ("
            + "process == \"powerd\" AND subsystem == \"com.apple.powerd\" AND (category == \"batteryHealth\" OR category == \"battery\")"
            + ") AND NOT ("
            + "(subsystem == \"com.apple.xnu.net.tcp\" OR subsystem == \"com.apple.xnu.net.udp\") AND messageType < 16"
            + ")"
    }

    /// Focused 15-minute GPU / AdrenoMetal / hang predicate for `gpu-metal-log.txt`.
    /// Intended to be invoked WITHOUT `--no-info` so informational Metal diagnostics are preserved.
    static func gpuMetalLogPredicate() -> String {
        return "eventType == logEvent AND ("
            + "eventMessage CONTAINS \"native-metal:\" "
            + "OR eventMessage CONTAINS \"NativeAdrenoMetal\" "
            + "OR process == \"spindump\" "
            + "OR (process == \"WindowServer\" AND (eventMessage CONTAINS \"Clearing datagram\" OR eventMessage CONTAINS \"NULL color space\" OR eventMessage CONTAINS \"GPU\"))"
            + ")"
    }

    /// Summarize `.ips` crash and kernel panic reports deduplicated by process name
    /// (preserving per-process counts, prioritizing kernel `panic-*.ips`, and preserving full
    /// crash scene details: faulting address/codes, ARM64 threadState, ASI, lastExceptionBacktrace,
    /// triggered frames, and referenced binary image UUID/version/path for offline symbolication).
    static func summarizeIpsReports(
        _ entries: [OPDDiagReportInput],
        maxDistinctProcesses: Int = 10,
        maxFramesPerReport: Int = 25,
        maxRawPanics: Int = 2,
        maxRawUserCrashes: Int = 5
    ) -> OPDDiagSummaryBundle {
        guard !entries.isEmpty else {
            return OPDDiagSummaryBundle(
                headlines: [],
                summaryText: "(no .ips crash reports found)\n",
                totalReports: 0,
                distinctGroups: 0,
                panicCount: 0,
                selectedRawFiles: []
            )
        }

        struct Group {
            let procName: String
            let isPanic: Bool
            var count: Int
            let latestFileName: String
            let excSummary: String
            let detailBlock: String
        }

        var panicEntries: [OPDDiagReportInput] = []
        var userEntries: [OPDDiagReportInput] = []
        for e in entries {
            if isKernelPanicFile(fileName: e.fileName, content: e.content) {
                panicEntries.append(e)
            } else {
                userEntries.append(e)
            }
        }

        var order: [String] = []
        var groups: [String: Group] = [:]
        var selectedRaw: [String] = []

        for entry in panicEntries {
            let parsed = parsePanicIps(fileName: entry.fileName, text: entry.content)
            if selectedRaw.count < maxRawPanics {
                selectedRaw.append(entry.fileName)
            }
            let key = "KERNEL_PANIC::\(entry.fileName)"
            order.append(key)
            groups[key] = Group(
                procName: "KERNEL_PANIC",
                isPanic: true,
                count: 1,
                latestFileName: entry.fileName,
                excSummary: parsed.excSummary,
                detailBlock: parsed.detailBlock
            )
        }

        var rawUserCount = 0
        for entry in userEntries {
            let parsed = parseSingleIps(fileName: entry.fileName, text: entry.content, maxFrames: maxFramesPerReport)
            if var existing = groups[parsed.procName] {
                existing.count += 1
                groups[parsed.procName] = existing
            } else {
                order.append(parsed.procName)
                groups[parsed.procName] = Group(
                    procName: parsed.procName,
                    isPanic: false,
                    count: 1,
                    latestFileName: entry.fileName,
                    excSummary: parsed.excSummary,
                    detailBlock: parsed.detailBlock
                )
                if rawUserCount < maxRawUserCrashes {
                    selectedRaw.append(entry.fileName)
                    rawUserCount += 1
                }
            }
        }

        var headlines: [String] = []
        var out = "=== .ips Crash Overview (total=\(entries.count), panics=\(panicEntries.count), distinct_groups=\(order.count)) ===\n"
        for key in order {
            guard let g = groups[key] else { continue }
            let countTag = g.count > 1 ? " ×\(g.count)" : ""
            out += String(format: "  - %-28s count=%-3d latest=%@ (%@)\n",
                          (g.procName as NSString).utf8String!, g.count, g.latestFileName, g.excSummary)
            headlines.append("`\(g.procName)`\(countTag) — latest `\(g.latestFileName)` (\(g.excSummary))")
        }
        out += "\n"

        for key in order.prefix(maxDistinctProcesses + panicEntries.count) {
            guard let g = groups[key] else { continue }
            out += g.detailBlock
            if !g.detailBlock.hasSuffix("\n") { out += "\n" }
            out += "\n"
        }

        return OPDDiagSummaryBundle(
            headlines: headlines,
            summaryText: out,
            totalReports: entries.count,
            distinctGroups: order.count,
            panicCount: panicEntries.count,
            selectedRawFiles: selectedRaw
        )
    }

    private struct ParsedIps {
        let procName: String
        let excSummary: String
        let detailBlock: String
    }

    private static func isKernelPanicFile(fileName: String, content: String) -> Bool {
        let lower = fileName.lowercased()
        if lower.hasPrefix("panic-") || lower.hasPrefix("panic_") {
            return true
        }
        return content.prefix(512).contains("\"bug_type\":\"210\"") || content.prefix(512).contains("\"bug_type\" : \"210\"")
    }

    private static func parsePanicIps(fileName: String, text: String) -> ParsedIps {
        let lines = text.split(separator: "\n", maxSplits: 1, omittingEmptySubsequences: false)
        let bodyStr = lines.count == 2 ? String(lines[1]) : text
        if let bdata = bodyStr.data(using: .utf8),
           let obj = try? JSONSerialization.jsonObject(with: bdata) as? [String: Any] {
            let build = obj["build"] as? String ?? "?"
            let date = obj["date"] as? String ?? obj["captureTime"] as? String ?? "?"
            let panicStr = obj["panicString"] as? String ?? ""
            let firstLine = panicStr.split(separator: "\n", maxSplits: 1).first.map(String.init) ?? "kernel panic"
            var out = "=== [KERNEL PANIC] \(fileName) ===\n"
            out += "date=\(date) build=\(build)\n"
            if !panicStr.isEmpty {
                let excerpt = panicStr.split(separator: "\n", omittingEmptySubsequences: false).prefix(60).joined(separator: "\n")
                out += "--- panicString ---\n\(excerpt)\n"
            }
            return ParsedIps(procName: "KERNEL_PANIC", excSummary: String(firstLine.prefix(120)), detailBlock: out)
        }
        let excerpt = text.split(separator: "\n", omittingEmptySubsequences: false).prefix(60).joined(separator: "\n")
        return ParsedIps(
            procName: "KERNEL_PANIC",
            excSummary: "kernel panic",
            detailBlock: "=== [KERNEL PANIC] \(fileName) ===\n\(excerpt)\n"
        )
    }

    private static func parseSingleIps(fileName: String, text: String, maxFrames: Int) -> ParsedIps {
        let fallbackProc = fileName.split(separator: "-", maxSplits: 1).first.map(String.init) ?? fileName
        guard !text.isEmpty else {
            return ParsedIps(procName: fallbackProc, excSummary: "empty", detailBlock: "=== \(fileName) (empty) ===\n")
        }
        let lines = text.split(separator: "\n", maxSplits: 1, omittingEmptySubsequences: false)
        let bodyStr = lines.count == 2 ? String(lines[1]) : text
        guard let bdata = bodyStr.data(using: .utf8),
              let obj = try? JSONSerialization.jsonObject(with: bdata) as? [String: Any] else {
            return ParsedIps(
                procName: fallbackProc,
                excSummary: "non-json",
                detailBlock: "=== \(fileName) ===\n\(text.prefix(2048))\n"
            )
        }
        let proc = (obj["procName"] as? String).flatMap { $0.isEmpty ? nil : $0 } ?? fallbackProc
        let pid = obj["pid"] as? Int
        let captureTime = obj["captureTime"] as? String
        let procPath = obj["procPath"] as? String
        let exc = obj["exception"] as? [String: Any] ?? [:]
        let excType = exc["type"] as? String ?? "?"
        let excSignal = exc["signal"] as? String ?? ""
        let excSubtype = exc["subtype"] as? String ?? ""
        let excCodes = exc["codes"] as? String ?? ""
        let excSummary = excSignal.isEmpty ? excType : "\(excType) \(excSignal)"

        var out = "=== \(fileName) ===\n"
        out += "proc=\(proc)"
        if let pid { out += " pid=\(pid)" }
        if let captureTime { out += " time=\(captureTime)" }
        out += "\n"
        if let procPath, !procPath.isEmpty {
            out += "path=\(procPath)\n"
        }
        out += "exc=\(excSummary)"
        if !excSubtype.isEmpty { out += " subtype=\(excSubtype)" }
        if !excCodes.isEmpty { out += " codes=\(excCodes)" }
        out += "\n"

        if let term = obj["termination"] as? [String: Any] {
            var tparts: [String] = []
            if let ns = term["namespace"] as? String, !ns.isEmpty { tparts.append("namespace=\(ns)") }
            if let code = term["code"] { tparts.append("code=\(code)") }
            if let ind = term["indicator"] as? String, !ind.isEmpty { tparts.append("indicator=\(ind)") }
            if !tparts.isEmpty { out += "termination: \(tparts.joined(separator: " "))\n" }
            if let reasons = term["reasons"] as? [String], !reasons.isEmpty {
                out += "termination reasons: \(reasons.prefix(5).joined(separator: " | "))\n"
            }
        }

        if let asi = obj["asi"] as? [String: Any], !asi.isEmpty {
            out += "asi:\n"
            for key in asi.keys.sorted().prefix(8) {
                if let vals = asi[key] as? [String] {
                    for v in vals.prefix(4) {
                        out += "  [\(key)] \(v.replacingOccurrences(of: "\n", with: " "))\n"
                    }
                }
            }
        }

        if let vmInfo = obj["vmRegionInfo"] as? String, !vmInfo.isEmpty {
            let vmLines = vmInfo.split(separator: "\n").prefix(2).joined(separator: " | ")
            out += "vmRegionInfo: \(vmLines)\n"
        }

        let images = obj["usedImages"] as? [[String: Any]] ?? []
        var referencedImageIndices: [Int] = []
        var referencedSet = Set<Int>()

        func appendFrames(_ frames: [[String: Any]], title: String, limit: Int) {
            out += "\(title) (top \(min(frames.count, limit))):\n"
            for (i, f) in frames.prefix(limit).enumerated() {
                let idx = f["imageIndex"] as? Int ?? -1
                let off = (f["imageOffset"] as? NSNumber)?.uint64Value ?? 0
                let sym = f["symbol"] as? String
                let loc = (f["symbolLocation"] as? NSNumber)?.uint64Value ?? 0
                let imgName = (idx >= 0 && idx < images.count) ? (images[idx]["name"] as? String ?? "img\(idx)") : "img\(idx)"
                if idx >= 0 && idx < images.count && !referencedSet.contains(idx) {
                    referencedSet.insert(idx)
                    referencedImageIndices.append(idx)
                }
                if let sym {
                    out += String(format: "  #%02d %@ + 0x%llx (%@ + %llu)\n", i, imgName, off, sym, loc)
                } else {
                    out += String(format: "  #%02d %@ + 0x%llx\n", i, imgName, off)
                }
            }
        }

        if let lastExc = obj["lastExceptionBacktrace"] as? [[String: Any]], !lastExc.isEmpty {
            appendFrames(lastExc, title: "lastExceptionBacktrace", limit: min(maxFrames, 20))
        }

        if let threads = obj["threads"] as? [[String: Any]],
           let trig = threads.first(where: { ($0["triggered"] as? Bool) == true }) {
            if let qname = trig["queue"] as? String, !qname.isEmpty {
                out += "triggered queue: \(qname)\n"
            }
            if let ts = trig["threadState"] as? [String: Any] {
                let regSummary = formatArm64ThreadState(ts)
                if !regSummary.isEmpty {
                    out += "threadState: \(regSummary)\n"
                }
            }
            if let frames = trig["frames"] as? [[String: Any]] {
                appendFrames(frames, title: "triggered frames", limit: maxFrames)
            }
        }

        if !referencedImageIndices.isEmpty {
            out += "referenced images (\(referencedImageIndices.count)):\n"
            for idx in referencedImageIndices.prefix(20) {
                let im = images[idx]
                let name = im["name"] as? String ?? "img\(idx)"
                let uuid = im["uuid"] as? String ?? "?"
                let ver = im["CFBundleShortVersionString"] as? String ?? ""
                let path = im["path"] as? String ?? ""
                let verPart = ver.isEmpty ? "" : " v\(ver)"
                out += "  [\(idx)] \(name)\(verPart) uuid=\(uuid) path=\(path)\n"
            }
        }
        return ParsedIps(procName: proc, excSummary: excSummary, detailBlock: out)
    }

    private static func formatArm64ThreadState(_ ts: [String: Any]) -> String {
        func hexVal(_ key: String) -> String? {
            guard let entry = ts[key] as? [String: Any],
                  let num = entry["value"] as? NSNumber else { return nil }
            return String(format: "%@=0x%llx", key, num.uint64Value)
        }
        var parts: [String] = []
        for k in ["pc", "lr", "sp", "fp", "esr", "far"] {
            if let h = hexVal(k) { parts.append(h) }
        }
        if let xs = ts["x"] as? [[String: Any]] {
            for i in 0..<min(xs.count, 8) {
                if let num = xs[i]["value"] as? NSNumber {
                    parts.append(String(format: "x%d=0x%llx", i, num.uint64Value))
                }
            }
        }
        return parts.joined(separator: " ")
    }

    /// Summarize `.spin`, `.hang`, and `.diag` reports (Apple spindump / microstackshot text format),
    /// deduplicated by `(command, event/reason)`, extracting header metadata + heaviest stacks across
    /// up to 3 involved processes (so cross-process hangs like app -> OpenAndSavePanelService / WindowServer
    /// preserve all blocked stacks).
    static func summarizeHangReports(
        _ entries: [OPDDiagReportInput],
        maxDistinctReports: Int = 8,
        maxStackLinesPerReport: Int = 90,
        maxProcessesPerReport: Int = 3,
        maxRawHangs: Int = 2
    ) -> OPDDiagSummaryBundle {
        guard !entries.isEmpty else {
            return OPDDiagSummaryBundle(
                headlines: [],
                summaryText: "(no .spin/.hang/.diag reports found)\n",
                totalReports: 0,
                distinctGroups: 0,
                panicCount: 0,
                selectedRawFiles: []
            )
        }

        struct Group {
            let key: String
            let command: String
            let reason: String
            var count: Int
            let latestFileName: String
            let detailBlock: String
        }

        var order: [String] = []
        var groups: [String: Group] = [:]
        var selectedRaw: [String] = []

        for entry in entries {
            let parsed = parseSingleHangDiag(
                fileName: entry.fileName,
                text: entry.content,
                maxStackLines: maxStackLinesPerReport,
                maxProcesses: maxProcessesPerReport
            )
            let key = "\(parsed.command)|\(parsed.reason)"
            if var existing = groups[key] {
                existing.count += 1
                groups[key] = existing
            } else {
                order.append(key)
                groups[key] = Group(
                    key: key,
                    command: parsed.command,
                    reason: parsed.reason,
                    count: 1,
                    latestFileName: entry.fileName,
                    detailBlock: parsed.detailBlock
                )
                if selectedRaw.count < maxRawHangs && (entry.fileName.hasSuffix(".spin") || entry.fileName.hasSuffix(".hang")) {
                    selectedRaw.append(entry.fileName)
                }
            }
        }

        var headlines: [String] = []
        var out = "=== Hang / Spin / Resource Diag Overview (total=\(entries.count), distinct=\(order.count)) ===\n"
        for key in order {
            guard let g = groups[key] else { continue }
            let countTag = g.count > 1 ? " ×\(g.count)" : ""
            out += "  - \(g.command)\(countTag) | \(g.reason) | latest=\(g.latestFileName)\n"
            headlines.append("`\(g.command)`\(countTag) — \(g.reason) (`\(g.latestFileName)`)")
        }
        out += "\n"

        for key in order.prefix(maxDistinctReports) {
            guard let g = groups[key] else { continue }
            out += g.detailBlock
            if !g.detailBlock.hasSuffix("\n") { out += "\n" }
            out += "\n"
        }

        return OPDDiagSummaryBundle(
            headlines: headlines,
            summaryText: out,
            totalReports: entries.count,
            distinctGroups: order.count,
            panicCount: 0,
            selectedRawFiles: selectedRaw
        )
    }

    private struct ParsedHangDiag {
        let command: String
        let reason: String
        let detailBlock: String
    }

    private static func parseSingleHangDiag(
        fileName: String,
        text: String,
        maxStackLines: Int,
        maxProcesses: Int
    ) -> ParsedHangDiag {
        let fallbackCmd = fileName.split(separator: "_", maxSplits: 1).first
            .flatMap { $0.split(separator: "-", maxSplits: 1).first }
            .map(String.init) ?? fileName
        let headerPrefixes = [
            "Date/Time:", "End time:", "OS Version:", "Data Source:", "Reason:",
            "Command:", "Path:", "Identifier:", "PID:", "Parent:", "Event:",
            "Duration:", "Steps:", "Action taken:", "On Behalf Of:"
        ]

        var command = fallbackCmd
        var eventStr = ""
        var reasonStr = ""
        var headerLines: [String] = []
        var stackLines: [String] = []

        let allLines = text.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        var inStack = false
        var currentProcessHeader: String? = nil
        var processesCaptured = 0
        var linesInCurrentStack = 0
        let perProcCap = max(25, maxStackLines / max(1, maxProcesses))

        for (idx, line) in allLines.enumerated() {
            if idx < 80 {
                for prefix in headerPrefixes where line.hasPrefix(prefix) {
                    headerLines.append(line)
                    let val = line.dropFirst(prefix.count).trimmingCharacters(in: .whitespaces)
                    if prefix == "Command:", !val.isEmpty { command = val }
                    else if prefix == "Event:", !val.isEmpty { eventStr = val }
                    else if prefix == "Reason:", !val.isEmpty { reasonStr = val }
                    break
                }
            }
            if line.hasPrefix("Binary Images:") {
                break
            }
            if line.hasPrefix("Process:") {
                inStack = false
                linesInCurrentStack = 0
                currentProcessHeader = line
                continue
            }
            let isStackStart = line.hasPrefix("Heaviest stack for the main thread")
                || line.hasPrefix("Heaviest stack for the target process")
                || line.hasPrefix("Heaviest stack:")
                || line.hasPrefix("Powerstats for:")
                || (processesCaptured == 0 && !inStack && line.hasPrefix("  Thread 0x"))
            if isStackStart {
                if processesCaptured >= maxProcesses || stackLines.count >= maxStackLines {
                    break
                }
                processesCaptured += 1
                inStack = true
                linesInCurrentStack = 0
                if let ph = currentProcessHeader {
                    stackLines.append(ph)
                    currentProcessHeader = nil
                }
                stackLines.append(line)
                linesInCurrentStack += 1
                continue
            }
            if inStack {
                if stackLines.count >= maxStackLines || linesInCurrentStack >= perProcCap {
                    inStack = false
                    continue
                }
                stackLines.append(line)
                linesInCurrentStack += 1
            }
        }

        let summaryReason: String
        if !reasonStr.isEmpty && !eventStr.isEmpty {
            summaryReason = "\(eventStr) (\(reasonStr))"
        } else if !reasonStr.isEmpty {
            summaryReason = reasonStr
        } else if !eventStr.isEmpty {
            summaryReason = eventStr
        } else if fileName.hasSuffix(".spin") {
            summaryReason = "spin"
        } else if fileName.hasSuffix(".hang") {
            summaryReason = "hang"
        } else {
            summaryReason = "diag"
        }

        var block = "=== \(fileName) ===\n"
        if !headerLines.isEmpty {
            block += headerLines.joined(separator: "\n") + "\n"
        }
        if !stackLines.isEmpty {
            block += "--- stack excerpt ---\n"
            block += stackLines.joined(separator: "\n") + "\n"
        } else if !text.isEmpty {
            block += "--- head excerpt ---\n"
            block += allLines.prefix(25).joined(separator: "\n") + "\n"
        }
        return ParsedHangDiag(command: command, reason: summaryReason, detailBlock: block)
    }

    /// Format a sanitized process + memory pressure snapshot from `ps -axo pid,ppid,state,%cpu,%mem,rss,etime,comm`
    /// and `vm_stat`. Uses `comm` (executable path only, never CLI arguments) to avoid leaking secrets.
    static func formatProcessSnapshot(
        psOutput: String,
        vmStatOutput: String,
        topCpu: Int = 35,
        topRss: Int = 20
    ) -> String {
        struct ProcRow {
            let pid: Int
            let ppid: Int
            let state: String
            let cpu: Double
            let mem: Double
            let rssKb: Int64
            let etime: String
            let comm: String
            let rawLine: String
        }

        var rows: [ProcRow] = []
        let lines = psOutput.split(separator: "\n")
        for line in lines.dropFirst() {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.isEmpty { continue }
            var fields: [String] = []
            var rest = trimmed[...]
            for _ in 0..<7 {
                rest = rest.drop(while: { $0.isWhitespace })
                guard let sp = rest.firstIndex(where: { $0.isWhitespace }) else { break }
                fields.append(String(rest[..<sp]))
                rest = rest[sp...]
            }
            let comm = rest.trimmingCharacters(in: .whitespaces)
            guard fields.count == 7, !comm.isEmpty,
                  let pid = Int(fields[0]),
                  let ppid = Int(fields[1]),
                  let cpu = Double(fields[3]),
                  let mem = Double(fields[4]),
                  let rss = Int64(fields[5]) else {
                continue
            }
            rows.append(ProcRow(
                pid: pid,
                ppid: ppid,
                state: fields[2],
                cpu: cpu,
                mem: mem,
                rssKb: rss,
                etime: fields[6],
                comm: comm,
                rawLine: trimmed
            ))
        }

        var out = "=== Process Snapshot (total=\(rows.count)) ===\n"
        let header = "  PID   PPID STATE  %CPU  %MEM    RSS_MB      ETIME COMMAND\n"
        let fmtRow: (ProcRow) -> String = { r in
            let rssMb = Double(r.rssKb) / 1024.0
            return String(format: "%5d %6d %-5s %5.1f %5.1f %9.1f %10s %@\n",
                          r.pid, r.ppid, (r.state as NSString).utf8String!,
                          r.cpu, r.mem, rssMb, (r.etime as NSString).utf8String!, r.comm)
        }

        let blocked = rows.filter { $0.state.contains("U") || $0.state.contains("Z") || $0.state.contains("T") }
        if !blocked.isEmpty {
            out += "\n--- Uninterruptible / Stopped / Zombie Processes (\(blocked.count)) ---\n"
            out += header
            for r in blocked.prefix(30) { out += fmtRow(r) }
        }

        out += "\n--- Top \(min(topCpu, rows.count)) by CPU ---\n"
        out += header
        for r in rows.sorted(by: { $0.cpu > $1.cpu }).prefix(topCpu) { out += fmtRow(r) }

        out += "\n--- Top \(min(topRss, rows.count)) by RSS ---\n"
        out += header
        for r in rows.sorted(by: { $0.rssKb > $1.rssKb }).prefix(topRss) { out += fmtRow(r) }

        if !vmStatOutput.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            out += "\n=== vm_stat ===\n"
            out += vmStatOutput
            if !vmStatOutput.hasSuffix("\n") { out += "\n" }
        }
        return out
    }

    /// Compute newly appended klog content between T0 and T1.
    /// Uses `klog_head` byte delta when valid, falling back to trailing-line anchor matching.
    static func computeKlogDelta(
        before: String,
        after: String,
        beforeHead: UInt64,
        afterHead: UInt64
    ) -> String {
        guard !after.isEmpty else { return "" }
        guard !before.isEmpty else { return after }
        if afterHead > 0 && beforeHead > 0 && afterHead >= beforeHead {
            let delta = afterHead - beforeHead
            if delta == 0 { return "" }
            let afterData = Data(after.utf8)
            if delta < UInt64(afterData.count) {
                let start = afterData.count - Int(delta)
                return String(decoding: afterData.subdata(in: start..<afterData.count), as: UTF8.self)
            }
            return after
        }
        if after.hasPrefix(before) {
            return String(after.dropFirst(before.count))
        }
        let bLines = before.components(separatedBy: "\n")
        let aLines = after.components(separatedBy: "\n")
        var anchorLen = min(8, bLines.count)
        while anchorLen > 0 {
            let anchor = Array(bLines.suffix(anchorLen))
            if aLines.count >= anchorLen {
                for idx in stride(from: aLines.count - anchorLen, through: 0, by: -1) {
                    if Array(aLines[idx..<(idx + anchorLen)]) == anchor {
                        let tail = aLines[(idx + anchorLen)...]
                        return tail.joined(separator: "\n")
                    }
                }
            }
            anchorLen -= 1
        }
        return after
    }

    /// Build a length-bounded, sanitized GitHub Issue Form prefill URL targeting `bug_report.yml`.
    static func buildGitHubIssueURL(
        repo: String = "GuangYiDing/OPPO-Pad-Mini-macOS-Release",
        title: String,
        category: String,
        buildInfo: String,
        summary: String,
        triggerSteps: String,
        maxURLChars: Int = 6500
    ) -> URL? {
        let base = "https://github.com/\(repo)/issues/new"
        let cleanTitle = OPDLogSanitizer.sanitize(title.trimmingCharacters(in: .whitespacesAndNewlines))
        let finalTitle = cleanTitle.isEmpty
            ? "[Bug] \(category)"
            : (cleanTitle.hasPrefix("[") ? cleanTitle : "[Bug] \(cleanTitle)")
        let cleanBuild = OPDLogSanitizer.sanitize(buildInfo.trimmingCharacters(in: .whitespacesAndNewlines))
        let versionStr = cleanBuild.isEmpty
            ? "OPD2515 (see SUMMARY.md)"
            : "OPD2515 · \(String(cleanBuild.prefix(120)))"
        let stageVal = category.contains("崩溃") || category.contains("重启")
            ? "D. 脱线双系统日常使用中突发重启或卡死"
            : "E. 已进桌面，单个功能异常（Wi-Fi/蓝牙/触控/键盘/笔/显示/快充等）"

        let cleanSummary = OPDLogSanitizer.sanitize(summary)
        let cleanSteps = OPDLogSanitizer.sanitize(triggerSteps.trimmingCharacters(in: .whitespacesAndNewlines))
        let descBase = cleanSteps.isEmpty
            ? "（请补充具体触发步骤、复现频率、预期行为与实际现象；完整脱敏摘要已复制到剪贴板）"
            : "触发操作与现象：\n\(cleanSteps)"

        func truncate(_ s: String, maxLen: Int) -> String {
            guard s.count > maxLen else { return s }
            let marker = "\n... [truncated; full log in opd2515-diag-*.zip]"
            let keep = max(120, maxLen - marker.count)
            return String(s.prefix(keep)) + marker
        }

        var sumBudget = 1600
        var descBudget = 1800
        for _ in 0..<6 {
            var comps = URLComponents(string: base)
            comps?.queryItems = [
                URLQueryItem(name: "template", value: "bug_report.yml"),
                URLQueryItem(name: "title", value: String(finalTitle.prefix(140))),
                URLQueryItem(name: "stage", value: stageVal),
                URLQueryItem(name: "version", value: String(versionStr.prefix(160))),
                URLQueryItem(name: "summary", value: truncate(cleanSummary, maxLen: sumBudget)),
                URLQueryItem(name: "description", value: truncate(descBase, maxLen: descBudget)),
            ]
            if let url = comps?.url, url.absoluteString.count <= maxURLChars {
                return url
            }
            sumBudget = max(240, Int(Double(sumBudget) * 0.65))
            descBudget = max(240, Int(Double(descBudget) * 0.65))
        }

        var fallback = URLComponents(string: base)
        fallback?.queryItems = [
            URLQueryItem(name: "template", value: "bug_report.yml"),
            URLQueryItem(name: "title", value: String(finalTitle.prefix(100))),
            URLQueryItem(name: "stage", value: stageVal),
            URLQueryItem(name: "version", value: String(versionStr.prefix(120))),
            URLQueryItem(name: "summary", value: "（完整脱敏摘要已复制到剪贴板，请直接粘贴并拖入桌面 opd2515-diag-*.zip）"),
            URLQueryItem(name: "description", value: truncate(descBase, maxLen: 300)),
        ]
        return fallback?.url
    }
}
