// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Stress Module — Sustained Thermal Steady-State Loops (CPU / GPU / Dual Burn).

import Foundation
import Metal

public enum StressModule {

    public static func run(
        device: MTLDevice?,
        library: MTLLibrary?,
        systemInfo: SystemInfo,
        telemetry: TelemetryMonitor,
        windowDurationSec: Double = 5.0,
        windowsPerTrack: Int = 10,
        progress: ((String) -> Void)? = nil
    ) -> (results: [BenchmarkItemResult], summary: StressSummary) {
        var results: [BenchmarkItemResult] = []

        // 1. CPU Sustained Track (~50s)
        progress?("Stress 1/3: CPU Multi-Core Sustained Thermal Loop...")
        telemetry.setPhase("stress.cpu")
        let cpuTrack = runCPUSustained(threads: max(1, systemInfo.logical_cpu), telemetry: telemetry, windowDuration: windowDurationSec, windows: windowsPerTrack)
        results.append(makeItemResult(track: cpuTrack, refValue: 18000.0))

        // 2. GPU Sustained Track (~50s)
        var gpuTrack: StressTrackResult? = nil
        if let dev = device, let lib = library {
            progress?("Stress 2/3: GPU Metal Sustained Thermal Loop...")
            telemetry.setPhase("stress.gpu")
            let gt = runGPUSustained(device: dev, library: lib, telemetry: telemetry, windowDuration: windowDurationSec, windows: windowsPerTrack)
            gpuTrack = gt
            results.append(makeItemResult(track: gt, refValue: 3000.0))
        }

        // 3. CPU + GPU Dual Burn (~50s)
        var dualTrack: StressTrackResult? = nil
        if let dev = device, let lib = library {
            progress?("Stress 3/3: CPU + GPU Dual Thermal Burn...")
            telemetry.setPhase("stress.dual")
            let dt = runDualBurn(device: dev, library: lib, threads: max(1, systemInfo.logical_cpu), telemetry: telemetry, windowDuration: windowDurationSec, windows: windowsPerTrack)
            dualTrack = dt
            results.append(makeItemResult(track: dt, refValue: 100.0))
        }

        let stabs = [cpuTrack.stability_pct, gpuTrack?.stability_pct, dualTrack?.stability_pct].compactMap { $0 }
        let overallStab = stabs.isEmpty ? 0.0 : ((stabs.reduce(0, +) / Double(stabs.count)) * 10.0).rounded() / 10.0

        let summary = StressSummary(
            cpu_track: cpuTrack,
            gpu_track: gpuTrack,
            dual_track: dualTrack,
            overall_stability_pct: overallStab
        )
        return (results, summary)
    }

    private static func makeItemResult(track: StressTrackResult, refValue: Double) -> BenchmarkItemResult {
        let score = ScoringEngine.scoreHigherIsBetter(measured: track.steady_value, reference: refValue)
        return BenchmarkItemResult(
            id: track.id,
            name: track.name,
            category: .stress,
            status: track.stability_pct > 0 ? .pass : .fail,
            score: score,
            metrics: [
                "peak_value": .number((track.peak_value * 10.0).rounded() / 10.0),
                "steady_value": .number((track.steady_value * 10.0).rounded() / 10.0),
                "stability_pct": .number(track.stability_pct),
                "primary_value": .number(track.stability_pct),
                "primary_unit": .text("%")
            ],
            checksum: "",
            duration_s: track.duration_s,
            notes: String(format: "Peak=%.1f %@ -> Steady=%.1f %@ (Stability=%.1f%%)",
                          track.peak_value, track.unit, track.steady_value, track.unit, track.stability_pct)
        )
    }

    private static func runCPUSustained(threads: Int, telemetry: TelemetryMonitor, windowDuration: Double, windows: Int) -> StressTrackResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        var samples: [StressWindowSample] = []

        for w in 0..<windows {
            let wStart = CFAbsoluteTimeGetCurrent()
            let deadline = wStart + windowDuration
            let group = DispatchGroup()
            let lock = NSLock()
            var totalOps = 0.0

            for t in 0..<threads {
                group.enter()
                DispatchQueue.global(qos: .userInteractive).async {
                    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0)
                    var localOps = 0.0
                    var iter = 0
                    while CFAbsoluteTimeGetCurrent() < deadline {
                        let (ops, _) = CPUModule.runDeterministicKernel(seed: UInt64(w * 64 + t + iter), rounds: 10_000_000)
                        localOps += ops
                        iter += 1
                    }
                    lock.lock()
                    totalOps += localOps
                    lock.unlock()
                    group.leave()
                }
            }
            group.wait()
            let wElapsed = max(1e-3, CFAbsoluteTimeGetCurrent() - wStart)
            let mops = (totalOps / wElapsed) / 1e6
            let tel = telemetry.latestSample()
            samples.append(StressWindowSample(
                window_index: w,
                elapsed_s: ((CFAbsoluteTimeGetCurrent() - t0) * 10.0).rounded() / 10.0,
                throughput: (mops * 10.0).rounded() / 10.0,
                unit: "Mops/s",
                thermal_state: SystemProbe.thermalStateString(),
                power_mw: tel?.power_mw,
                die_temp_c: tel?.die_temp_c,
                cpu_prime_mhz: tel?.cpu_prime_mhz,
                gpu_mhz: tel?.gpu_mhz
            ))
        }

        let stats = ScoringEngine.computeStabilityPct(samples: samples.map { $0.throughput })
        return StressTrackResult(
            id: "stress.cpu_sustained",
            name: "Sustained CPU Multi-Core Thermal Loop",
            unit: "Mops/s",
            peak_value: stats.peak,
            steady_value: stats.steady,
            stability_pct: stats.stabilityPct,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            samples: samples
        )
    }

    private static func runGPUSustained(device: MTLDevice, library: MTLLibrary, telemetry: TelemetryMonitor, windowDuration: Double, windows: Int) -> StressTrackResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        var samples: [StressWindowSample] = []

        guard let fn = library.makeFunction(name: "alu_fp32_fma"),
              let pipe = try? device.makeComputePipelineState(function: fn),
              let queue = device.makeCommandQueue(),
              let outBuf = device.makeBuffer(length: 262_144 * 16, options: .storageModeShared) else {
            return StressTrackResult(id: "stress.gpu_sustained", name: "Sustained GPU Thermal Loop", unit: "GFLOPS", peak_value: 0, steady_value: 0, stability_pct: 0, duration_s: 0, samples: [])
        }

        let threads = 262_144
        var iters: UInt32 = 256
        let tg = min(pipe.maxTotalThreadsPerThreadgroup, 256)
        let flopsPerDispatch = Double(threads) * Double(iters) * 256.0

        for w in 0..<windows {
            let wStart = CFAbsoluteTimeGetCurrent()
            let deadline = wStart + windowDuration
            var dispatches = 0
            while CFAbsoluteTimeGetCurrent() < deadline {
                guard let cb = queue.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else { break }
                enc.setComputePipelineState(pipe)
                enc.setBuffer(outBuf, offset: 0, index: 0)
                enc.setBytes(&iters, length: 4, index: 1)
                enc.dispatchThreads(MTLSize(width: threads, height: 1, depth: 1),
                                    threadsPerThreadgroup: MTLSize(width: tg, height: 1, depth: 1))
                enc.endEncoding()
                cb.commit()
                cb.waitUntilCompleted()
                dispatches += 1
            }
            let wElapsed = max(1e-3, CFAbsoluteTimeGetCurrent() - wStart)
            let gflops = (Double(dispatches) * flopsPerDispatch / wElapsed) / 1e9
            let tel = telemetry.latestSample()
            samples.append(StressWindowSample(
                window_index: w,
                elapsed_s: ((CFAbsoluteTimeGetCurrent() - t0) * 10.0).rounded() / 10.0,
                throughput: (gflops * 10.0).rounded() / 10.0,
                unit: "GFLOPS",
                thermal_state: SystemProbe.thermalStateString(),
                power_mw: tel?.power_mw,
                die_temp_c: tel?.die_temp_c,
                cpu_prime_mhz: tel?.cpu_prime_mhz,
                gpu_mhz: tel?.gpu_mhz
            ))
        }

        let stats = ScoringEngine.computeStabilityPct(samples: samples.map { $0.throughput })
        return StressTrackResult(
            id: "stress.gpu_sustained",
            name: "Sustained GPU Metal Thermal Loop",
            unit: "GFLOPS",
            peak_value: stats.peak,
            steady_value: stats.steady,
            stability_pct: stats.stabilityPct,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            samples: samples
        )
    }

    private static func runDualBurn(device: MTLDevice, library: MTLLibrary, threads: Int, telemetry: TelemetryMonitor, windowDuration: Double, windows: Int) -> StressTrackResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        var samples: [StressWindowSample] = []

        guard let fn = library.makeFunction(name: "alu_fp32_fma"),
              let pipe = try? device.makeComputePipelineState(function: fn),
              let queue = device.makeCommandQueue(),
              let outBuf = device.makeBuffer(length: 262_144 * 16, options: .storageModeShared) else {
            return StressTrackResult(id: "stress.dual_burn", name: "CPU+GPU Dual Thermal Burn", unit: "Index", peak_value: 0, steady_value: 0, stability_pct: 0, duration_s: 0, samples: [])
        }

        let gpuThreads = 262_144
        var iters: UInt32 = 256
        let tg = min(pipe.maxTotalThreadsPerThreadgroup, 256)
        let flopsPerDispatch = Double(gpuThreads) * Double(iters) * 256.0
        let cpuWorkers = max(1, threads - 1) // Leave 1 thread responsive for GPU submission

        for w in 0..<windows {
            let wStart = CFAbsoluteTimeGetCurrent()
            let deadline = wStart + windowDuration
            let group = DispatchGroup()
            let lock = NSLock()
            var totalCpuOps = 0.0
            var gpuDispatches = 0

            // GPU loop
            group.enter()
            DispatchQueue.global(qos: .userInteractive).async {
                while CFAbsoluteTimeGetCurrent() < deadline {
                    guard let cb = queue.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else { break }
                    enc.setComputePipelineState(pipe)
                    enc.setBuffer(outBuf, offset: 0, index: 0)
                    enc.setBytes(&iters, length: 4, index: 1)
                    enc.dispatchThreads(MTLSize(width: gpuThreads, height: 1, depth: 1),
                                        threadsPerThreadgroup: MTLSize(width: tg, height: 1, depth: 1))
                    enc.endEncoding()
                    cb.commit()
                    cb.waitUntilCompleted()
                    gpuDispatches += 1
                }
                group.leave()
            }

            // Concurrent CPU loop
            for t in 0..<cpuWorkers {
                group.enter()
                DispatchQueue.global(qos: .userInitiated).async {
                    var localOps = 0.0
                    var k = 0
                    while CFAbsoluteTimeGetCurrent() < deadline {
                        let (ops, _) = CPUModule.runDeterministicKernel(seed: UInt64(w * 128 + t + k), rounds: 8_000_000)
                        localOps += ops
                        k += 1
                    }
                    lock.lock()
                    totalCpuOps += localOps
                    lock.unlock()
                    group.leave()
                }
            }
            group.wait()

            let wElapsed = max(1e-3, CFAbsoluteTimeGetCurrent() - wStart)
            let cpuMops = (totalCpuOps / wElapsed) / 1e6
            let gpuGflops = (Double(gpuDispatches) * flopsPerDispatch / wElapsed) / 1e9
            // Combined index: normalized geometric mean of CPU Mops/s (ref 15000) and GPU GFLOPS (ref 2500)
            let combinedIdx = ScoringEngine.geometricMean([
                max(1.0, (cpuMops / 15000.0) * 100.0),
                max(1.0, (gpuGflops / 2500.0) * 100.0)
            ])
            let tel = telemetry.latestSample()
            samples.append(StressWindowSample(
                window_index: w,
                elapsed_s: ((CFAbsoluteTimeGetCurrent() - t0) * 10.0).rounded() / 10.0,
                throughput: (combinedIdx * 10.0).rounded() / 10.0,
                unit: "DualIdx",
                thermal_state: SystemProbe.thermalStateString(),
                power_mw: tel?.power_mw,
                die_temp_c: tel?.die_temp_c,
                cpu_prime_mhz: tel?.cpu_prime_mhz,
                gpu_mhz: tel?.gpu_mhz
            ))
        }

        let stats = ScoringEngine.computeStabilityPct(samples: samples.map { $0.throughput })
        return StressTrackResult(
            id: "stress.dual_burn",
            name: "CPU + GPU Dual Thermal Burn",
            unit: "DualIdx",
            peak_value: stats.peak,
            steady_value: stats.steady,
            stability_pct: stats.stabilityPct,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            samples: samples
        )
    }
}
