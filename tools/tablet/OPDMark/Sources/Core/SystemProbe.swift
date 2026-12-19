// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — System probing, read-only IOKit inspection, and safe subprocess helper with hard timeouts.

import Foundation
import Metal
import AppKit
import CoreGraphics
import ColorSync
import IOKit
import IOKit.ps

public enum SystemProbe {

    // MARK: - sysctl helpers

    public static func sysctlString(_ name: String) -> String? {
        var size: size_t = 0
        guard sysctlbyname(name, nil, &size, nil, 0) == 0, size > 0 else { return nil }
        var buf = [CChar](repeating: 0, count: size)
        guard sysctlbyname(name, &buf, &size, nil, 0) == 0 else { return nil }
        return String(cString: buf)
    }

    public static func sysctlInt(_ name: String) -> Int? {
        var val: Int64 = 0
        var size = MemoryLayout<Int64>.size
        if sysctlbyname(name, &val, &size, nil, 0) == 0 {
            if size == 4 {
                var v32: Int32 = 0
                var s32 = MemoryLayout<Int32>.size
                if sysctlbyname(name, &v32, &s32, nil, 0) == 0 { return Int(v32) }
            }
            return Int(val)
        }
        var v32: Int32 = 0
        var s32 = MemoryLayout<Int32>.size
        if sysctlbyname(name, &v32, &s32, nil, 0) == 0 { return Int(v32) }
        return nil
    }

    public static func sysctlUInt64(_ name: String) -> UInt64? {
        var val: UInt64 = 0
        var size = MemoryLayout<UInt64>.size
        guard sysctlbyname(name, &val, &size, nil, 0) == 0 else { return nil }
        return val
    }

    public static func thermalStateString(_ state: ProcessInfo.ThermalState = ProcessInfo.processInfo.thermalState) -> String {
        switch state {
        case .nominal: return "nominal"
        case .fair: return "fair"
        case .serious: return "serious"
        case .critical: return "critical"
        @unknown default: return "unknown"
        }
    }

    public static func currentProcessMemoryMB() -> (rssMB: Double, footprintMB: Double) {
        var info = task_vm_info_data_t()
        var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.size) / 4
        let kr = withUnsafeMutablePointer(to: &info) { ptr in
            ptr.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
                task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), $0, &count)
            }
        }
        guard kr == KERN_SUCCESS else { return (0, 0) }
        let rss = Double(info.resident_size) / (1024.0 * 1024.0)
        let fp = Double(info.phys_footprint) / (1024.0 * 1024.0)
        return ((rss * 10.0).rounded() / 10.0, (fp * 10.0).rounded() / 10.0)
    }

    /// Returns total user + system CPU time (in seconds) consumed by this process across all threads.
    public static func currentProcessCPUTimeSeconds() -> Double {
        var r = rusage()
        guard getrusage(RUSAGE_SELF, &r) == 0 else { return 0 }
        let u = Double(r.ru_utime.tv_sec) + Double(r.ru_utime.tv_usec) / 1_000_000.0
        let s = Double(r.ru_stime.tv_sec) + Double(r.ru_stime.tv_usec) / 1_000_000.0
        return u + s
    }

    /// Detect opd-hw-check binary path on OPD2515 tablets.
    public static func findOpdHwCheck() -> String? {
        let candidates = [
            "/Users/macos/bin/opd-hw-check",
            "/usr/local/bin/opd-hw-check",
            "/opt/opd/bin/opd-hw-check"
        ]
        let fm = FileManager.default
        for c in candidates where fm.isExecutableFile(atPath: c) {
            return c
        }
        return nil
    }

    public static func isOpd2515Hardware() -> Bool {
        if findOpdHwCheck() != nil { return true }
        var sz: size_t = 0
        if sysctlbyname("kern.opd2515.telemetry", nil, &sz, nil, 0) == 0 && sz > 0 {
            return true
        }
        if let model = sysctlString("hw.model"), model.lowercased().contains("opd2515") {
            return true
        }
        return false
    }

    // MARK: - Subprocess execution with hard timeout

    public struct CommandResult {
        public let exitCode: Int32
        public let stdout: String
        public let stderr: String
        public let timedOut: Bool
    }

    public static func runCommand(
        _ executable: String,
        args: [String],
        timeoutSeconds: Double = 4.0
    ) -> CommandResult {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: executable)
        proc.arguments = args
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe

        let sem = DispatchSemaphore(value: 0)
        proc.terminationHandler = { _ in sem.signal() }

        var outData = Data()
        var errData = Data()
        let readGroup = DispatchGroup()

        do {
            try proc.run()
        } catch {
            return CommandResult(exitCode: -1, stdout: "", stderr: error.localizedDescription, timedOut: false)
        }

        readGroup.enter()
        DispatchQueue.global(qos: .utility).async {
            outData = outPipe.fileHandleForReading.readDataToEndOfFile()
            readGroup.leave()
        }
        readGroup.enter()
        DispatchQueue.global(qos: .utility).async {
            errData = errPipe.fileHandleForReading.readDataToEndOfFile()
            readGroup.leave()
        }

        let waitRes = sem.wait(timeout: .now() + timeoutSeconds)
        var timedOut = false
        if waitRes == .timedOut {
            timedOut = true
            proc.terminate()
            _ = sem.wait(timeout: .now() + 0.5)
            if proc.isRunning {
                kill(proc.processIdentifier, SIGKILL)
            }
        }
        _ = readGroup.wait(timeout: .now() + 1.0)
        return CommandResult(
            exitCode: timedOut ? -1 : proc.terminationStatus,
            stdout: String(data: outData, encoding: .utf8) ?? "",
            stderr: String(data: errData, encoding: .utf8) ?? "",
            timedOut: timedOut
        )
    }

    // MARK: - Display & SystemInfo collection

    public static func collectSystemInfo() -> SystemInfo {
        let pi = ProcessInfo.processInfo
        let model = sysctlString("hw.model") ?? "Unknown"
        let cpuBrand = sysctlString("machdep.cpu.brand_string") ?? sysctlString("hw.machine") ?? "arm64"
        let osBuild = sysctlString("kern.osversion") ?? "unknown"
        let osVer = "\(pi.operatingSystemVersion.majorVersion).\(pi.operatingSystemVersion.minorVersion).\(pi.operatingSystemVersion.patchVersion)"
        let physCPU = sysctlInt("hw.physicalcpu") ?? pi.processorCount
        let logCPU = sysctlInt("hw.logicalcpu") ?? pi.processorCount
        let nperf = sysctlInt("hw.nperflevels") ?? 1
        let p0Cpus = sysctlInt("hw.perflevel0.physicalcpu") ?? physCPU
        let p1Cpus = sysctlInt("hw.perflevel1.physicalcpu") ?? 0
        let p0Name = sysctlString("hw.perflevel0.name") ?? "Performance"
        let p1Name = sysctlString("hw.perflevel1.name") ?? (p1Cpus > 0 ? "Efficiency" : "None")
        let memBytes = sysctlUInt64("hw.memsize") ?? pi.physicalMemory

        let mtlDev = MTLCreateSystemDefaultDevice()
        let gpuName = mtlDev?.name ?? "None"
        let gpuUnified = mtlDev?.hasUnifiedMemory ?? false
        let gpuMaxWS = mtlDev?.recommendedMaxWorkingSetSize ?? 0
        let gpuMaxThreads = mtlDev?.maxThreadsPerThreadgroup.width ?? 0

        var dispW = 0
        var dispH = 0
        var dispScale = 1.0
        var dispFPS = 60
        var dispCSName = "Unknown"
        var dispIsP3 = false

        let gatherDisplay = {
            if let screen = NSScreen.main ?? NSScreen.screens.first {
                dispScale = Double(screen.backingScaleFactor)
                dispW = Int((screen.frame.width * screen.backingScaleFactor).rounded())
                dispH = Int((screen.frame.height * screen.backingScaleFactor).rounded())
                dispFPS = screen.maximumFramesPerSecond
                if let cs = screen.colorSpace?.cgColorSpace {
                    dispCSName = (cs.name as String?) ?? "Custom"
                    let lower = dispCSName.lowercased()
                    dispIsP3 = lower.contains("p3") || lower.contains("2020")
                }
                if let num = screen.deviceDescription[NSDeviceDescriptionKey("NSScreenNumber")] as? NSNumber {
                    let cgId = CGDirectDisplayID(num.uint32Value)
                    let cgCS = CGDisplayCopyColorSpace(cgId)
                    if let name = cgCS.name as String? {
                        dispCSName = name
                        if name.lowercased().contains("p3") || name.lowercased().contains("2020") {
                            dispIsP3 = true
                        }
                    }
                    // Also inspect ColorSync ICC profile description if display uses custom calibrated profile
                    if !dispIsP3, let iccData = cgCS.copyICCData() {
                        if let profile = ColorSyncProfileCreate(iccData, nil)?.takeRetainedValue(),
                           let desc = ColorSyncProfileCopyDescriptionString(profile)?.takeRetainedValue() as String? {
                            if dispCSName == "Unknown" || dispCSName == "Custom" {
                                dispCSName = desc
                            }
                            let lower = desc.lowercased()
                            if lower.contains("p3") || lower.contains("liquid retina") || lower.contains("color lcd") || lower.contains("opd") {
                                // Verify wide gamut via red primary x coordinate (> 0.65 indicates P3/wide gamut vs sRGB ~0.64)
                                if let wideCheck = isWideGamutProfile(profile) {
                                    dispIsP3 = wideCheck
                                } else if lower.contains("p3") {
                                    dispIsP3 = true
                                }
                            }
                        }
                    }
                }
            }
        }
        if Thread.isMainThread {
            gatherDisplay()
        } else {
            DispatchQueue.main.sync(execute: gatherDisplay)
        }

        let opdCheck = findOpdHwCheck()
        let isOpd = isOpd2515Hardware()

        return SystemInfo(
            hostname: Host.current().localizedName ?? pi.hostName,
            model_identifier: model,
            cpu_brand: cpuBrand,
            os_version: osVer,
            os_build: osBuild,
            arch: "arm64",
            physical_cpu: physCPU,
            logical_cpu: logCPU,
            nperflevels: nperf,
            perflevel0_cpus: p0Cpus,
            perflevel1_cpus: p1Cpus,
            perflevel0_name: p0Name,
            perflevel1_name: p1Name,
            memory_bytes: memBytes,
            gpu_name: gpuName,
            gpu_has_unified_memory: gpuUnified,
            gpu_recommended_max_working_set_bytes: gpuMaxWS,
            gpu_max_threads_per_threadgroup: gpuMaxThreads,
            display_width: dispW,
            display_height: dispH,
            display_scale: dispScale,
            display_max_fps: dispFPS,
            display_color_space: dispCSName,
            display_is_p3: dispIsP3,
            is_opd2515: isOpd,
            opd_hw_check_path: opdCheck
        )
    }

    /// Inspects ICC rXYZ tag red primary X coordinate to confirm wide-gamut (Display P3 ~0.5151 in D50 PCS vs sRGB ~0.4361).
    private static func isWideGamutProfile(_ profile: ColorSyncProfile) -> Bool? {
        guard let rXYZ = ColorSyncProfileCopyTag(profile, "rXYZ" as CFString)?.takeRetainedValue() as Data?,
              rXYZ.count >= 20 else {
            return nil
        }
        // ICC XYZType: bytes 8..11 = X (s15Fixed16Number big-endian)
        let rawX = rXYZ.withUnsafeBytes { ptr -> Int32 in
            let b0 = Int32(ptr[8]) << 24
            let b1 = Int32(ptr[9]) << 16
            let b2 = Int32(ptr[10]) << 8
            let b3 = Int32(ptr[11])
            return b0 | b1 | b2 | b3
        }
        let pcsX = Double(rawX) / 65536.0
        // sRGB D50 red X ≈ 0.436; Display P3 D50 red X ≈ 0.515
        return pcsX >= 0.48
    }

    // MARK: - Battery via IOPowerSources (zero TCC)

    public static func readIOPowerBattery() -> (pct: Int?, isCharging: Bool?, powerMw: Int?) {
        guard let blob = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
              let list = IOPSCopyPowerSourcesList(blob)?.takeRetainedValue() as? [CFTypeRef] else {
            return (nil, nil, nil)
        }
        for ps in list {
            guard let desc = IOPSGetPowerSourceDescription(blob, ps)?.takeUnretainedValue() as? [String: Any] else {
                continue
            }
            if let type = desc[kIOPSTypeKey] as? String, type == kIOPSInternalBatteryType {
                let cap = desc[kIOPSCurrentCapacityKey] as? Int
                let charging = desc[kIOPSIsChargingKey] as? Bool
                var powerMw: Int? = nil
                if let voltageMv = desc["Voltage"] as? Int, let currentMa = desc["Current"] as? Int {
                    powerMw = (voltageMv * currentMa) / 1000
                }
                return (cap, charging, powerMw)
            }
        }
        return (nil, nil, nil)
    }
}
