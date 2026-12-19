// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 1 — CPU & Heterogeneous Scheduling (GCD / pthread_qos_class / sysctl).

import Foundation

public enum CPUModule {

    /// Deterministic mixed integer ARX + FP64 compute kernel.
    /// Returns (opsExecuted, deterministicDigest).
    @inline(never)
    public static func runDeterministicKernel(seed: UInt64, rounds: Int) -> (ops: Double, digest: UInt64) {
        var s0: UInt64 = 0x736f6d6570736575 ^ seed
        var s1: UInt64 = 0x646f72616e646f6d ^ (seed &* 0x9e3779b97f4a7c15)
        var s2: UInt64 = 0x6c7967656e657261 ^ (seed &+ 0x517cc1b727220a95)
        var s3: UInt64 = 0x7465646279746573 ^ (~seed)

        var x0: Double = 1.000013 + Double(seed & 15) * 1e-4
        var x1: Double = 0.999987 - Double((seed >> 4) & 15) * 1e-4
        var x2: Double = 0.500031
        var x3: Double = -0.333317

        for i in 0..<rounds {
            // Integer ARX mixing (SipHash-style)
            s0 = s0 &+ s1; s1 = (s1 << 13) | (s1 >> 51); s1 ^= s0
            s0 = (s0 << 32) | (s0 >> 32)
            s2 = s2 &+ s3; s3 = (s3 << 16) | (s3 >> 48); s3 ^= s2
            s0 = s0 &+ s3; s3 = (s3 << 21) | (s3 >> 43); s3 ^= s0
            s2 = s2 &+ s1; s1 = (s1 << 17) | (s1 >> 47); s1 ^= s2
            s2 = (s2 << 32) | (s2 >> 32)
            s0 ^= UInt64(i)

            // FP64 transcendental-free chaotic FMA loop (bounded to avoid inf/NaN)
            x0 = x0 * 0.999991 + x1 * 0.000009 + 1e-7
            x1 = x1 * 0.999989 - x2 * 0.000011 + 2e-7
            x2 = x2 * 0.999993 + x3 * 0.000007 - 1e-7
            x3 = x3 * 0.999987 + x0 * 0.000013 - 2e-7
            if (i & 1023) == 1023 {
                x0 = x0 - floor(x0) + 0.5
                x1 = x1 - floor(x1) + 0.25
            }
        }

        let fpBits = UInt64(bitPattern: Int64((x0 + x1 + x2 + x3) * 1_000_000.0))
        let digest = s0 ^ s1 ^ s2 ^ s3 ^ fpBits
        // ~24 effective ops per round
        return (Double(rounds) * 24.0, digest)
    }

    private static func runOnQoSThread(qos: qos_class_t, work: @escaping () -> (Double, UInt64)) -> (ops: Double, digest: UInt64, elapsed: Double) {
        var resultOps = 0.0
        var resultDigest: UInt64 = 0
        var elapsed = 0.0
        let sem = DispatchSemaphore(value: 0)

        let q = DispatchQueue(label: "org.unixnu.opdmark.cpu.qos.\(qos.rawValue)", qos: DispatchQoS(qosClass: DispatchQoS.QoSClass(rawValue: qos) ?? .default, relativePriority: 0))
        q.async {
            pthread_set_qos_class_self_np(qos, 0)
            let t0 = CFAbsoluteTimeGetCurrent()
            let (ops, dig) = work()
            elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - t0)
            resultOps = ops
            resultDigest = dig
            sem.signal()
        }
        sem.wait()
        return (resultOps, resultDigest, elapsed)
    }

    public static func run(systemInfo: SystemInfo) -> [BenchmarkItemResult] {
        var results: [BenchmarkItemResult] = []

        // 1. Topology & Thermal State Inspection
        do {
            let t0 = CFAbsoluteTimeGetCurrent()
            let nperf = SystemProbe.sysctlInt("hw.nperflevels") ?? 1
            let p0 = SystemProbe.sysctlInt("hw.perflevel0.physicalcpu") ?? systemInfo.physical_cpu
            let p1 = SystemProbe.sysctlInt("hw.perflevel1.physicalcpu") ?? 0
            let p0L1D = SystemProbe.sysctlInt("hw.perflevel0.l1dcachesize") ?? 0
            let p0L2 = SystemProbe.sysctlInt("hw.perflevel0.l2cachesize") ?? 0
            let p1L2 = SystemProbe.sysctlInt("hw.perflevel1.l2cachesize") ?? 0
            let thermal = SystemProbe.thermalStateString()

            results.append(BenchmarkItemResult(
                id: "cpu.topology_info",
                name: "CPU Topology & Perf Levels",
                category: .cpu,
                status: .pass,
                score: 0.0, // Informational metadata item
                metrics: [
                    "nperflevels": .number(Double(nperf)),
                    "perflevel0_cpus": .number(Double(p0)),
                    "perflevel1_cpus": .number(Double(p1)),
                    "perflevel0_l1d_kb": .number(Double(p0L1D) / 1024.0),
                    "perflevel0_l2_kb": .number(Double(p0L2) / 1024.0),
                    "perflevel1_l2_kb": .number(Double(p1L2) / 1024.0),
                    "thermal_state": .text(thermal)
                ],
                checksum: "",
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "\(systemInfo.cpu_brand): \(nperf) perf levels (P0=\(p0) \(systemInfo.perflevel0_name), P1=\(p1) \(systemInfo.perflevel1_name)), thermal=\(thermal)"
            ))
        }

        // Fixed deterministic round count (~0.8-1.5s on Apple Silicon / Snapdragon Prime)
        let singleRounds = 140_000_000

        // 2. Single-Core (QOS_CLASS_USER_INTERACTIVE)
        let sc = runOnQoSThread(qos: QOS_CLASS_USER_INTERACTIVE) {
            runDeterministicKernel(seed: 0x02515_0001, rounds: singleRounds)
        }
        let scMops = (sc.ops / sc.elapsed) / 1e6
        let scScore = ScoringEngine.scoreHigherIsBetter(measured: scMops, reference: 2850.0)
        let scChecksum = String(format: "%016llx", sc.digest)
        results.append(BenchmarkItemResult(
            id: "cpu.single_core",
            name: "CPU Single-Core (User-Interactive QoS)",
            category: .cpu,
            status: .pass,
            score: scScore,
            metrics: [
                "mops_per_sec": .number(scMops),
                "primary_value": .number(scMops),
                "primary_unit": .text("Mops/s"),
                "rounds": .number(Double(singleRounds))
            ],
            checksum: scChecksum,
            duration_s: sc.elapsed,
            notes: String(format: "Single-core UI QoS: %.1f Mops/s (%.2fs)", scMops, sc.elapsed)
        ))

        // 3. Multi-Core Full Saturation (QOS_CLASS_USER_INTERACTIVE across all logical CPUs)
        let ncpu = max(1, systemInfo.logical_cpu)
        let mcPerThreadRounds = singleRounds
        let mcGroup = DispatchGroup()
        var digests = [UInt64](repeating: 0, count: ncpu)
        let startFlag = DispatchSemaphore(value: 0)
        let readyGroup = DispatchGroup()

        let mcLock = NSLock()
        for t in 0..<ncpu {
            readyGroup.enter()
            mcGroup.enter()
            let q = DispatchQueue(label: "org.unixnu.opdmark.cpu.mc.\(t)", qos: .userInteractive)
            q.async {
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)
                readyGroup.leave()
                startFlag.wait()
                let (_, dig) = runDeterministicKernel(seed: 0x02515_1000 &+ UInt64(t), rounds: mcPerThreadRounds)
                mcLock.lock()
                digests[t] = dig
                mcLock.unlock()
                mcGroup.leave()
            }
        }
        readyGroup.wait()
        let mcT0 = CFAbsoluteTimeGetCurrent()
        for _ in 0..<ncpu { startFlag.signal() }
        mcGroup.wait()
        let mcElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - mcT0)

        let mcTotalOps = Double(ncpu) * Double(mcPerThreadRounds) * 24.0
        let mcMops = (mcTotalOps / mcElapsed) / 1e6
        let scalingRatio = scMops > 0 ? mcMops / scMops : 0.0
        let mcScore = ScoringEngine.scoreHigherIsBetter(measured: mcMops, reference: 17000.0)
        // Order-independent XOR of fixed-indexed digests (deterministic for same ncpu)
        let mcCombinedDigest = digests.enumerated().reduce(UInt64(0)) { acc, pair in
            acc ^ (pair.element &* (UInt64(pair.offset) &+ 1))
        }

        results.append(BenchmarkItemResult(
            id: "cpu.multi_core",
            name: "CPU Multi-Core (\(ncpu) Threads)",
            category: .cpu,
            status: .pass,
            score: mcScore,
            metrics: [
                "mops_per_sec": .number(mcMops),
                "primary_value": .number(mcMops),
                "primary_unit": .text("Mops/s"),
                "threads": .number(Double(ncpu)),
                "scaling_ratio": .number((scalingRatio * 100.0).rounded() / 100.0)
            ],
            checksum: String(format: "%016llx", mcCombinedDigest),
            duration_s: mcElapsed,
            notes: String(format: "%d threads: %.1f Mops/s (scaling %.2fx vs single-core)", ncpu, mcMops, scalingRatio)
        ))

        // 4. Background QoS Single-Core (reveals AMP/Edge scheduling E-core vs P-core separation)
        let bgRounds = singleRounds / 2
        let bg = runOnQoSThread(qos: QOS_CLASS_BACKGROUND) {
            runDeterministicKernel(seed: 0x02515_0001, rounds: bgRounds)
        }
        let bgMops = (bg.ops / bg.elapsed) / 1e6
        let bgRatio = scMops > 0 ? (bgMops / scMops) : 1.0
        let bgScore = ScoringEngine.scoreHigherIsBetter(measured: bgMops, reference: 600.0)
        results.append(BenchmarkItemResult(
            id: "cpu.background_qos",
            name: "CPU Background QoS (AMP Scheduling)",
            category: .cpu,
            status: .pass,
            score: bgScore,
            metrics: [
                "mops_per_sec": .number(bgMops),
                "primary_value": .number(bgMops),
                "primary_unit": .text("Mops/s"),
                "bg_vs_ui_ratio": .number((bgRatio * 1000.0).rounded() / 1000.0)
            ],
            checksum: String(format: "%016llx", bg.digest),
            duration_s: bg.elapsed,
            notes: String(format: "BG QoS: %.1f Mops/s (%.1f%% of UI QoS; <85%% indicates active AMP tiering)", bgMops, bgRatio * 100.0)
        ))

        return results
    }
}
