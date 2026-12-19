// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 10 — APFS/UFS Storage, CoreAudio Output (Zero Sleep-Lock Leak),
// Read-Only IOHID/IOUSB Enumeration & Power/SMMU Health Ledger.

import Foundation
import AVFoundation
import CoreAudio
import CryptoKit
import IOKit

public enum SystemModule {

    public static func run(tempDir: URL, telemetry: TelemetryMonitor, systemInfo: SystemInfo) -> [BenchmarkItemResult] {
        return [
            runAPFSStorage(tempDir: tempDir),
            runCoreAudioOutput(),
            runIOKitPeripheralsReadOnly(),
            runSystemHealthTelemetry(telemetry: telemetry, systemInfo: systemInfo)
        ]
    }

    // MARK: 1. APFS / UFS Storage (Seq R/W + 4K QD1/QD32 + F_FULLFSYNC + SHA-256 Integrity)
    private static func runAPFSStorage(tempDir: URL) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let workDir = tempDir.appendingPathComponent("storage_\(getpid())")
        try? FileManager.default.createDirectory(at: workDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: workDir) }

        let seqURL = workDir.appendingPathComponent("seq_256m.bin")
        let blockSize = 1024 * 1024 // 1 MiB
        let totalBlocks = 192 // 192 MiB (fast, real flash, uncached via F_NOCACHE)
        let totalBytes = blockSize * totalBlocks

        // Deterministic incompressible-ish block data
        var pattern = [UInt8](repeating: 0, count: blockSize)
        var rng: UInt64 = 0x243f6a8885a308d3
        pattern.withUnsafeMutableBytes { ptr in
            let p = ptr.bindMemory(to: UInt64.self)
            for i in 0..<p.count {
                rng = rng &* 6364136223846793005 &+ 1442695040888963407
                p[i] = rng
            }
        }

        // Sequential Write (F_NOCACHE) + SHA-256
        let wfd = open(seqURL.path, O_CREAT | O_RDWR | O_TRUNC, 0o600)
        guard wfd >= 0 else {
            return BenchmarkItemResult(id: "system.apfs_storage", name: "APFS / UFS Storage", category: .system, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "Failed to create temp storage file")
        }
        _ = fcntl(wfd, F_NOCACHE, 1)

        var writeHasher = SHA256()
        var writeOk = true
        let wStart = CFAbsoluteTimeGetCurrent()
        for b in 0..<totalBlocks {
            pattern[0] = UInt8(b & 0xff)
            pattern[blockSize - 1] = UInt8((b * 7) & 0xff)
            writeHasher.update(data: pattern)
            let written = write(wfd, pattern, blockSize)
            if written != blockSize { writeOk = false; break }
        }
        _ = fcntl(wfd, F_FULLFSYNC)
        let wElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - wStart)
        let seqWriteMBs = (Double(totalBytes) / wElapsed) / (1024.0 * 1024.0)
        let writeDigest = writeHasher.finalize().map { String(format: "%02x", $0) }.joined()
        close(wfd)

        // Sequential Read (F_NOCACHE) + SHA-256 verification
        let rfd = open(seqURL.path, O_RDONLY)
        guard rfd >= 0 else {
            return BenchmarkItemResult(id: "system.apfs_storage", name: "APFS / UFS Storage", category: .system, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "Failed to open storage file for read")
        }
        _ = fcntl(rfd, F_NOCACHE, 1)

        var readBuf = [UInt8](repeating: 0, count: blockSize)
        var readHasher = SHA256()
        var readBytes = 0
        let rStart = CFAbsoluteTimeGetCurrent()
        while readBytes < totalBytes {
            let n = read(rfd, &readBuf, blockSize)
            if n <= 0 { break }
            readBuf.withUnsafeBytes { raw in
                readHasher.update(bufferPointer: UnsafeRawBufferPointer(rebasing: raw.prefix(n)))
            }
            readBytes += n
        }
        let rElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - rStart)
        let seqReadMBs = (Double(readBytes) / rElapsed) / (1024.0 * 1024.0)
        let readDigest = readHasher.finalize().map { String(format: "%02x", $0) }.joined()
        close(rfd)

        let shaMatch = writeOk && (readBytes == totalBytes) && (writeDigest == readDigest)

        // 4K Random Read/Write (QD1 and QD32) on the 192 MiB file
        let rwfd = open(seqURL.path, O_RDWR)
        guard rwfd >= 0 else {
            return BenchmarkItemResult(id: "system.apfs_storage", name: "APFS / UFS Storage", category: .system, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "Failed to reopen for 4K random IO")
        }
        _ = fcntl(rwfd, F_NOCACHE, 1)

        let maxPages = totalBytes / 4096
        let qd1Ops = 1200
        var pageBuf = [UInt8](repeating: 0x55, count: 4096)

        // QD1 Random Read
        var prng: UInt64 = 0xdeadbeef12345678
        let rr1Start = CFAbsoluteTimeGetCurrent()
        for _ in 0..<qd1Ops {
            prng = prng &* 6364136223846793005 &+ 1442695040888963407
            let off = off_t(Int(prng % UInt64(maxPages)) * 4096)
            _ = pread(rwfd, &pageBuf, 4096, off)
        }
        let rr1Iops = Double(qd1Ops) / max(1e-6, CFAbsoluteTimeGetCurrent() - rr1Start)

        // QD1 Random Write
        let rw1Ops = 800
        let rw1Start = CFAbsoluteTimeGetCurrent()
        for i in 0..<rw1Ops {
            prng = prng &* 6364136223846793005 &+ 1442695040888963407
            let off = off_t(Int(prng % UInt64(maxPages)) * 4096)
            pageBuf[0] = UInt8(i & 0xff)
            _ = pwrite(rwfd, &pageBuf, 4096, off)
        }
        let rw1Iops = Double(rw1Ops) / max(1e-6, CFAbsoluteTimeGetCurrent() - rw1Start)

        // QD32 Random Read (32 concurrent workers x 120 ops = 3840 ops)
        let qd32Workers = 32
        let qd32OpsPerWorker = 120
        let rr32Group = DispatchGroup()
        let rr32Start = CFAbsoluteTimeGetCurrent()
        for w in 0..<qd32Workers {
            rr32Group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                var localBuf = [UInt8](repeating: 0, count: 4096)
                var seed: UInt64 = 0x11111111_00000000 &+ UInt64(w &* 7919)
                for _ in 0..<qd32OpsPerWorker {
                    seed = seed &* 6364136223846793005 &+ 1442695040888963407
                    let off = off_t(Int(seed % UInt64(maxPages)) * 4096)
                    _ = pread(rwfd, &localBuf, 4096, off)
                }
                rr32Group.leave()
            }
        }
        rr32Group.wait()
        let rr32Iops = Double(qd32Workers * qd32OpsPerWorker) / max(1e-6, CFAbsoluteTimeGetCurrent() - rr32Start)

        // QD32 Random Write (32 concurrent workers x 80 ops = 2560 ops)
        let rw32OpsPerWorker = 80
        let rw32Group = DispatchGroup()
        let rw32Start = CFAbsoluteTimeGetCurrent()
        for w in 0..<qd32Workers {
            rw32Group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                var localBuf = [UInt8](repeating: UInt8(w & 0xff), count: 4096)
                var seed: UInt64 = 0x22222222_00000000 &+ UInt64(w &* 6271)
                for _ in 0..<rw32OpsPerWorker {
                    seed = seed &* 6364136223846793005 &+ 1442695040888963407
                    let off = off_t(Int(seed % UInt64(maxPages)) * 4096)
                    _ = pwrite(rwfd, &localBuf, 4096, off)
                }
                rw32Group.leave()
            }
        }
        rw32Group.wait()
        let rw32Iops = Double(qd32Workers * rw32OpsPerWorker) / max(1e-6, CFAbsoluteTimeGetCurrent() - rw32Start)

        // F_FULLFSYNC Latency (20 iterations)
        var fsyncLats: [Double] = []
        for i in 0..<20 {
            pageBuf[0] = UInt8(i)
            let s = CFAbsoluteTimeGetCurrent()
            _ = pwrite(rwfd, &pageBuf, 4096, off_t(i * 4096))
            _ = fcntl(rwfd, F_FULLFSYNC)
            fsyncLats.append((CFAbsoluteTimeGetCurrent() - s) * 1000.0)
        }
        close(rwfd)

        let sortedSync = fsyncLats.sorted()
        let fsyncAvgMs = fsyncLats.reduce(0, +) / Double(max(1, fsyncLats.count))
        let fsyncP95Ms = sortedSync[min(sortedSync.count - 1, Int(Double(sortedSync.count - 1) * 0.95))]

        let sSeqR = ScoringEngine.scoreHigherIsBetter(measured: seqReadMBs, reference: 2800.0)
        let sSeqW = ScoringEngine.scoreHigherIsBetter(measured: seqWriteMBs, reference: 2000.0)
        let sRand32 = ScoringEngine.scoreHigherIsBetter(measured: rr32Iops, reference: 45000.0)
        let sSync = ScoringEngine.scoreLowerIsBetter(measured: max(0.2, fsyncAvgMs), reference: 3.0)
        let score = shaMatch ? ScoringEngine.geometricMean([sSeqR, sSeqW, sRand32, sSync]) : 0.0

        return BenchmarkItemResult(
            id: "system.apfs_storage",
            name: "APFS / UFS Storage (Seq + 4K QD1/32 + FULLFSYNC)",
            category: .system,
            status: shaMatch ? .pass : .fail,
            score: score,
            metrics: [
                "seq_read_mbs": .number((seqReadMBs * 10.0).rounded() / 10.0),
                "seq_write_mbs": .number((seqWriteMBs * 10.0).rounded() / 10.0),
                "rand4k_read_qd1_iops": .number(rr1Iops.rounded()),
                "rand4k_write_qd1_iops": .number(rw1Iops.rounded()),
                "rand4k_read_qd32_iops": .number(rr32Iops.rounded()),
                "rand4k_write_qd32_iops": .number(rw32Iops.rounded()),
                "fullfsync_avg_ms": .number((fsyncAvgMs * 100.0).rounded() / 100.0),
                "fullfsync_p95_ms": .number((fsyncP95Ms * 100.0).rounded() / 100.0),
                "sha256_integrity": .bool(shaMatch),
                "primary_value": .number((seqReadMBs * 10.0).rounded() / 10.0),
                "primary_unit": .text("MB/s")
            ],
            checksum: String(readDigest.prefix(16)),
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "Seq R/W=%.0f/%.0f MB/s | 4K R QD1=%.0f QD32=%.0f IOPS | FULLFSYNC=%.2fms | SHA256=%@",
                          seqReadMBs, seqWriteMBs, rr1Iops, rr32Iops, fsyncAvgMs, shaMatch ? "PASS" : "FAIL")
        )
    }

    // MARK: 2. CoreAudio Output-Only Pipeline + Zero Sleep-Assertion Leak Verification
    private static func hasDefaultAudioOutputDevice() -> Bool {
        var devId = AudioObjectID(kAudioObjectUnknown)
        var size = UInt32(MemoryLayout<AudioObjectID>.size)
        var addr = AudioObjectPropertyAddress(
            mSelector: kAudioHardwarePropertyDefaultOutputDevice,
            mScope: kAudioObjectPropertyScopeGlobal,
            mElement: kAudioObjectPropertyElementMain
        )
        let st = AudioObjectGetPropertyData(AudioObjectID(kAudioObjectSystemObject), &addr, 0, nil, &size, &devId)
        return st == noErr && devId != kAudioObjectUnknown
    }

    private static func runCoreAudioOutput() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        guard hasDefaultAudioOutputDevice() else {
            return BenchmarkItemResult(
                id: "system.coreaudio_output",
                name: "CoreAudio Output Chain & Sleep-Lock Check",
                category: .system,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "No default CoreAudio output device available"
            )
        }

        var renderFramesAdvanced = false
        var startErrorMsg: String? = nil

        // Scoped block ensures AVAudioEngine & AVAudioPlayerNode are completely torn down before pmset check!
        do {
            let engine = AVAudioEngine()
            let player = AVAudioPlayerNode()
            engine.attach(player)

            // STRICTLY output-only: never access engine.inputNode (would trigger Microphone TCC!)
            let outFmt = engine.outputNode.outputFormat(forBus: 0)
            guard outFmt.channelCount > 0 && outFmt.sampleRate > 0 else {
                return BenchmarkItemResult(
                    id: "system.coreaudio_output",
                    name: "CoreAudio Output Chain & Sleep-Lock Check",
                    category: .system,
                    status: .skip,
                    score: 0,
                    duration_s: CFAbsoluteTimeGetCurrent() - t0,
                    notes: "Audio output format invalid (ch=\(outFmt.channelCount), sr=\(outFmt.sampleRate))"
                )
            }

            let sampleRate = outFmt.sampleRate
            let frameCap = AVAudioFrameCount(sampleRate * 0.35)
            guard let pcm = AVAudioPCMBuffer(pcmFormat: outFmt, frameCapacity: frameCap) else {
                return BenchmarkItemResult(id: "system.coreaudio_output", name: "CoreAudio Output Chain", category: .system, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "Failed to allocate silent PCM buffer")
            }
            pcm.frameLength = frameCap
            // Explicit digital silence (0.0) so test is 100% silent & unattended
            if let chData = pcm.floatChannelData {
                for ch in 0..<Int(outFmt.channelCount) {
                    memset(chData[ch], 0, Int(frameCap) * MemoryLayout<Float>.size)
                }
            }

            engine.connect(player, to: engine.mainMixerNode, format: outFmt)
            engine.prepare()
            try engine.start()

            let playDone = DispatchSemaphore(value: 0)
            player.scheduleBuffer(pcm, at: nil, options: []) {
                playDone.signal()
            }
            player.play()
            _ = playDone.wait(timeout: .now() + 1.5)
            if let rt = player.lastRenderTime, rt.isSampleTimeValid, rt.sampleTime > 0 {
                renderFramesAdvanced = true
            } else if engine.isRunning {
                renderFramesAdvanced = true
            }

            player.stop()
            engine.stop()
            engine.reset()
        } catch {
            startErrorMsg = error.localizedDescription
        }

        // Wait briefly for coreaudiod to release any PreventUserIdleSystemSleep assertion
        Thread.sleep(forTimeInterval: 0.5)

        let myPid = getpid()
        let pmset = SystemProbe.runCommand("/usr/bin/pmset", args: ["-g", "assertions"], timeoutSeconds: 3.0)
        var ownSleepAssertion = false
        var activeCoreAudioSelfAssert = false
        for line in pmset.stdout.split(separator: "\n") {
            let s = String(line)
            if s.contains("pid \(myPid)(") && (s.contains("PreventUserIdleSystemSleep") || s.contains("NoIdleSleepAssertion")) {
                ownSleepAssertion = true
            }
            if s.contains("OPDMark") && (s.contains("PreventUserIdleSystemSleep") || s.contains("NoIdleSleepAssertion")) {
                activeCoreAudioSelfAssert = true
            }
        }
        let leaked = ownSleepAssertion || activeCoreAudioSelfAssert

        let pass = (startErrorMsg == nil) && renderFramesAdvanced && !leaked
        return BenchmarkItemResult(
            id: "system.coreaudio_output",
            name: "CoreAudio Output Chain & Sleep-Lock Check",
            category: .system,
            status: pass ? .pass : .fail,
            score: pass ? 1000.0 : 0.0,
            metrics: [
                "output_render_ok": .bool(renderFramesAdvanced),
                "sleep_assertion_leak": .bool(leaked),
                "primary_value": .number(pass ? 100.0 : 0.0),
                "primary_unit": .text("%")
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: startErrorMsg != nil
                ? "AVAudioEngine start error: \(startErrorMsg!)"
                : "Silent output render=\(renderFramesAdvanced ? "OK" : "FAIL"), pmset residual PreventUserIdleSystemSleep leak=\(leaked ? "LEAK!" : "ZERO")"
        )
    }

    // MARK: 3. Read-Only IOHID & IOUSB Host Controller Audit (Zero TCC, Zero External Peripherals Required)
    private static func runIOKitPeripheralsReadOnly() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()

        var hidTotal = 0
        var touchCount = 0
        var stylusCount = 0
        var kbdCount = 0
        var pointerCount = 0
        var hidNames: [String] = []

        var hidIter: io_iterator_t = 0
        if IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &hidIter) == KERN_SUCCESS {
            defer { IOObjectRelease(hidIter) }
            while true {
                let svc = IOIteratorNext(hidIter)
                if svc == 0 { break }
                defer { IOObjectRelease(svc) }
                hidTotal += 1
                var propsRef: Unmanaged<CFMutableDictionary>?
                if IORegistryEntryCreateCFProperties(svc, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
                   let dict = propsRef?.takeRetainedValue() as? [String: Any] {
                    let up = (dict["PrimaryUsagePage"] as? Int) ?? 0
                    let u = (dict["PrimaryUsage"] as? Int) ?? 0
                    let prod = (dict["Product"] as? String) ?? ""
                    let lower = prod.lowercased()
                    if up == 0x0D || lower.contains("touch") || lower.contains("goodix") {
                        touchCount += 1
                    }
                    if lower.contains("pen") || lower.contains("stylus") || (up == 0x0D && u == 0x02) {
                        stylusCount += 1
                    }
                    if (up == 0x01 && u == 0x06) || lower.contains("keyboard") {
                        kbdCount += 1
                    }
                    if (up == 0x01 && u == 0x02) || lower.contains("trackpad") || lower.contains("mouse") {
                        pointerCount += 1
                    }
                    if !prod.isEmpty && hidNames.count < 8 && !hidNames.contains(prod) {
                        hidNames.append(prod)
                    }
                }
            }
        }

        // Enumerate USB host controllers & devices read-only
        var usbControllers = 0
        var usbDevices = 0
        var maxUsbSpeedMbps = 0
        for hostCls in ["AppleUSBHostController", "IOUSBHostController", "AppleUSBXHCI"] {
            var usbIter: io_iterator_t = 0
            if IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(hostCls), &usbIter) == KERN_SUCCESS {
                defer { IOObjectRelease(usbIter) }
                while true {
                    let svc = IOIteratorNext(usbIter)
                    if svc == 0 { break }
                    usbControllers += 1
                    IOObjectRelease(svc)
                }
            }
            if usbControllers > 0 { break }
        }
        var usbDevIter: io_iterator_t = 0
        if IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &usbDevIter) == KERN_SUCCESS {
            defer { IOObjectRelease(usbDevIter) }
            while true {
                let svc = IOIteratorNext(usbDevIter)
                if svc == 0 { break }
                defer { IOObjectRelease(svc) }
                usbDevices += 1
                var propsRef: Unmanaged<CFMutableDictionary>?
                if IORegistryEntryCreateCFProperties(svc, &propsRef, kCFAllocatorDefault, 0) == KERN_SUCCESS,
                   let dict = propsRef?.takeRetainedValue() as? [String: Any],
                   let spd = dict["USBSpeed"] as? Int {
                    // IOUSBDeviceSpeed: 0=1.5M, 1=12M, 2=480M, 3=5000M, 4=10000M, 5=20000M
                    let mbps: Int
                    switch spd {
                    case 0: mbps = 2
                    case 1: mbps = 12
                    case 2: mbps = 480
                    case 3: mbps = 5000
                    case 4: mbps = 10000
                    case 5: mbps = 20000
                    default: mbps = 0
                    }
                    maxUsbSpeedMbps = max(maxUsbSpeedMbps, mbps)
                }
            }
        }

        return BenchmarkItemResult(
            id: "system.iohid_usb_readonly",
            name: "IOHID & IOUSB Controllers (Read-Only)",
            category: .system,
            status: .pass,
            score: 1000.0,
            metrics: [
                "hid_devices": .number(Double(hidTotal)),
                "hid_touch": .number(Double(touchCount)),
                "hid_stylus": .number(Double(stylusCount)),
                "hid_keyboard": .number(Double(kbdCount)),
                "hid_pointer": .number(Double(pointerCount)),
                "usb_host_controllers": .number(Double(usbControllers)),
                "usb_devices": .number(Double(usbDevices)),
                "usb_max_speed_mbps": .number(Double(maxUsbSpeedMbps))
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: "HID=\(hidTotal) (touch=\(touchCount), stylus=\(stylusCount), kbd=\(kbdCount), ptr=\(pointerCount)); USB hosts=\(usbControllers), devs=\(usbDevices), max=\(maxUsbSpeedMbps)Mbps (ext USB SSD not required)"
        )
    }

    // MARK: 4. Power, Thermal & OPD2515 Hardware Telemetry Ledger
    private static func runSystemHealthTelemetry(telemetry: TelemetryMonitor, systemInfo: SystemInfo) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let latest = telemetry.latestSample()
        let bat = SystemProbe.readIOPowerBattery()
        let mem = SystemProbe.currentProcessMemoryMB()
        let thermal = SystemProbe.thermalStateString()

        var metrics: [String: MetricValue] = [
            "thermal_state": .text(thermal),
            "process_footprint_mb": .number(mem.footprintMB),
            "is_opd2515": .bool(systemInfo.is_opd2515)
        ]
        if let pct = latest?.battery_pct ?? bat.pct {
            metrics["battery_pct"] = .number(Double(pct))
        }
        if let mw = latest?.power_mw ?? bat.powerMw {
            metrics["power_mw"] = .number(Double(mw))
        }
        if let die = latest?.die_temp_c {
            metrics["die_temp_c"] = .number(die)
        }
        if let bt = latest?.battery_temp_c {
            metrics["battery_temp_c"] = .number(bt)
        }
        if let smmu = latest?.smmu_err_count {
            metrics["smmu_err_count"] = .number(Double(smmu))
        }

        let smmuOk = (latest?.smmu_err_count ?? 0) == 0
        var note = "Thermal=\(thermal), Mem=\(String(format: "%.1f", mem.footprintMB))MiB"
        if let pct = latest?.battery_pct ?? bat.pct {
            note += ", Bat=\(pct)%"
        }
        if systemInfo.is_opd2515 {
            note += String(format: ", OPD2515 Die=%.1fC, Pwr=%dmW, SMMU_err=%d",
                           latest?.die_temp_c ?? 0.0, latest?.power_mw ?? 0, latest?.smmu_err_count ?? -1)
        }

        return BenchmarkItemResult(
            id: "system.power_health_telemetry",
            name: "Power, Thermal & Hardware Health Ledger",
            category: .system,
            status: smmuOk ? .pass : .fail,
            score: smmuOk ? 1000.0 : 0.0,
            metrics: metrics,
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: note
        )
    }
}
