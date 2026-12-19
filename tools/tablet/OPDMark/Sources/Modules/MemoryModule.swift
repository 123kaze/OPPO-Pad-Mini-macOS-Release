// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 3 — Memory, Multi-Level Cache Sweep (CPU + Metal) & VM Pressure Verification.

import Foundation
import Metal

public enum MemoryModule {

    private static let sweepSizesMiB = [2, 4, 8, 16, 64]

    public static func run(device: MTLDevice?, library: MTLLibrary?, systemInfo: SystemInfo) -> [BenchmarkItemResult] {
        var results: [BenchmarkItemResult] = []
        results.append(runCPUCacheSweep(threads: max(1, min(8, systemInfo.logical_cpu))))
        results.append(runMetalCacheSweep(device: device, library: library))
        results.append(runVMPressureCheck(systemInfo: systemInfo))
        return results
    }

    // MARK: 1. CPU Multi-Level Cache Bandwidth & Latency Sweep (2/4/8/16/64 MiB)
    private static func runCPUCacheSweep(threads: Int) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        var metrics: [String: MetricValue] = [:]
        var bwSeries: [Double] = []
        var latSeries: [Double] = []
        var sink: UInt64 = 0

        for mib in sweepSizesMiB {
            let bytes = mib * 1024 * 1024
            let count64 = bytes / MemoryLayout<UInt64>.size

            // Allocate two buffers for read+write streaming bandwidth (working set = bytes total -> split half src, half dst)
            let half64 = count64 / 2
            let src = UnsafeMutablePointer<UInt64>.allocate(capacity: half64)
            let dst = UnsafeMutablePointer<UInt64>.allocate(capacity: half64)
            defer { src.deallocate(); dst.deallocate() }
            for i in 0..<half64 {
                src[i] = UInt64(i) &* 0x9e3779b97f4a7c15
                dst[i] = 0
            }

            // Target ~256 MiB total bytes moved per size across threads
            let passes = max(4, 256 / mib)
            let bwStart = CFAbsoluteTimeGetCurrent()
            let group = DispatchGroup()
            let chunk = half64 / threads
            for t in 0..<threads {
                group.enter()
                let lo = t * chunk
                let hi = (t == threads - 1) ? half64 : (lo + chunk)
                DispatchQueue.global(qos: .userInteractive).async {
                    for _ in 0..<passes {
                        var i = lo
                        while i + 4 <= hi {
                            dst[i]     = src[i] &+ 1
                            dst[i + 1] = src[i + 1] &+ 1
                            dst[i + 2] = src[i + 2] &+ 1
                            dst[i + 3] = src[i + 3] &+ 1
                            i += 4
                        }
                    }
                    group.leave()
                }
            }
            group.wait()
            let bwElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - bwStart)
            sink ^= dst[half64 / 2]
            // Read src + Write dst = bytes per pass
            let gbps = (Double(passes) * Double(bytes) / bwElapsed) / 1e9
            let gbpsRounded = (gbps * 100.0).rounded() / 100.0
            bwSeries.append(gbpsRounded)
            metrics["bw_\(mib)m_gbps"] = .number(gbpsRounded)

            // Pointer-chasing latency at working set size (64-byte cache-line stride Sattolo cycle)
            let strideInts = 8 // 8 * 8B = 64B cache line
            let nodes = max(64, bytes / 64)
            var nextIdx = [Int](repeating: 0, count: nodes)
            for i in 0..<nodes { nextIdx[i] = i }
            // Deterministic Sattolo shuffle => single Hamiltonian cycle visiting every cache line
            var rng: UInt64 = 0x123456789abcdef0 ^ UInt64(mib)
            for i in stride(from: nodes - 1, through: 1, by: -1) {
                rng = rng &* 6364136223846793005 &+ 1442695040888963407
                let j = Int(rng % UInt64(i))
                nextIdx.swapAt(i, j)
            }
            let chaseBuf = UnsafeMutablePointer<Int>.allocate(capacity: nodes * strideInts)
            defer { chaseBuf.deallocate() }
            for i in 0..<nodes {
                chaseBuf[i * strideInts] = nextIdx[i] * strideInts
            }

            let hops = 1_500_000
            var cur = 0
            let latStart = CFAbsoluteTimeGetCurrent()
            for _ in 0..<hops {
                cur = chaseBuf[cur]
            }
            let latElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - latStart)
            sink ^= UInt64(cur)
            let nsPerHop = (latElapsed * 1e9) / Double(hops)
            let nsRounded = (nsPerHop * 100.0).rounded() / 100.0
            latSeries.append(nsRounded)
            metrics["lat_\(mib)m_ns"] = .number(nsRounded)
        }

        metrics["sizes_mib"] = .numberArray(sweepSizesMiB.map { Double($0) })
        metrics["bw_ladder_gbps"] = .numberArray(bwSeries)
        metrics["lat_ladder_ns"] = .numberArray(latSeries)

        let dramBw = bwSeries.last ?? 0.0
        let dramLat = latSeries.last ?? 100.0
        metrics["primary_value"] = .number(dramBw)
        metrics["primary_unit"] = .text("GB/s")

        let bwScore = ScoringEngine.scoreHigherIsBetter(measured: dramBw, reference: 75.0)
        let latScore = ScoringEngine.scoreLowerIsBetter(measured: dramLat, reference: 110.0)
        let score = ScoringEngine.geometricMean([bwScore, latScore])

        return BenchmarkItemResult(
            id: "memory.cpu_cache_sweep",
            name: "CPU Cache & Memory Ladder (2-64 MiB)",
            category: .memory,
            status: .pass,
            score: score,
            metrics: metrics,
            checksum: String(format: "%016llx", sink),
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: "BW GB/s [2..64M]=\(bwSeries.map { String(format: "%.1f", $0) }.joined(separator: "/")), Lat ns=\(latSeries.map { String(format: "%.1f", $0) }.joined(separator: "/"))"
        )
    }

    // MARK: 2. Metal GPU Cache / LLCC / DRAM Sweep (2/4/8/16/64 MiB)
    private static func runMetalCacheSweep(device: MTLDevice?, library: MTLLibrary?) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        guard let dev = device, let lib = library,
              let fn = lib.makeFunction(name: "mem_copy_sweep"),
              let pipe = try? dev.makeComputePipelineState(function: fn),
              let queue = dev.makeCommandQueue() else {
            return BenchmarkItemResult(
                id: "memory.metal_cache_sweep",
                name: "GPU Metal Cache/LLCC Ladder (2-64 MiB)",
                category: .memory,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "Metal compute pipeline unavailable"
            )
        }

        var metrics: [String: MetricValue] = [:]
        var gpuBwSeries: [Double] = []

        for mib in sweepSizesMiB {
            // Working set = src + dst = mib MiB (each buffer = mib/2 MiB, power-of-2 float4 elements)
            let halfBytes = (mib * 1024 * 1024) / 2
            let elemCount = halfBytes / 16 // float4 = 16 bytes
            var mask = UInt32(elemCount - 1)

            guard let src = dev.makeBuffer(length: halfBytes, options: .storageModeShared),
                  let dst = dev.makeBuffer(length: halfBytes, options: .storageModeShared) else {
                continue
            }
            memset(src.contents(), 0x3f, halfBytes)

            let threads = min(elemCount, 262_144)
            var repeats = UInt32(max(8, 256 / mib))
            let dispatches = 16

            // Warmup
            if let cb = queue.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() {
                enc.setComputePipelineState(pipe)
                enc.setBuffer(src, offset: 0, index: 0)
                enc.setBuffer(dst, offset: 0, index: 1)
                enc.setBytes(&mask, length: 4, index: 2)
                enc.setBytes(&repeats, length: 4, index: 3)
                let tg = min(pipe.maxTotalThreadsPerThreadgroup, 256)
                enc.dispatchThreads(MTLSize(width: threads, height: 1, depth: 1),
                                    threadsPerThreadgroup: MTLSize(width: tg, height: 1, depth: 1))
                enc.endEncoding()
                cb.commit()
                cb.waitUntilCompleted()
            }

            let s = CFAbsoluteTimeGetCurrent()
            for _ in 0..<dispatches {
                guard let cb = queue.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else { break }
                enc.setComputePipelineState(pipe)
                enc.setBuffer(src, offset: 0, index: 0)
                enc.setBuffer(dst, offset: 0, index: 1)
                enc.setBytes(&mask, length: 4, index: 2)
                enc.setBytes(&repeats, length: 4, index: 3)
                let tg = min(pipe.maxTotalThreadsPerThreadgroup, 256)
                enc.dispatchThreads(MTLSize(width: threads, height: 1, depth: 1),
                                    threadsPerThreadgroup: MTLSize(width: tg, height: 1, depth: 1))
                enc.endEncoding()
                cb.commit()
                cb.waitUntilCompleted()
            }
            let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - s)
            // Each thread reads 16B and writes 16B = 32B per repeat
            let totalBytes = Double(dispatches) * Double(threads) * Double(repeats) * 32.0
            let gbps = ((totalBytes / elapsed) / 1e9 * 100.0).rounded() / 100.0
            gpuBwSeries.append(gbps)
            metrics["gpu_bw_\(mib)m_gbps"] = .number(gbps)
        }

        metrics["sizes_mib"] = .numberArray(sweepSizesMiB.map { Double($0) })
        metrics["gpu_bw_ladder_gbps"] = .numberArray(gpuBwSeries)
        let bw64 = gpuBwSeries.last ?? 0.0
        metrics["primary_value"] = .number(bw64)
        metrics["primary_unit"] = .text("GB/s")
        let score = ScoringEngine.scoreHigherIsBetter(measured: bw64, reference: 85.0)

        return BenchmarkItemResult(
            id: "memory.metal_cache_sweep",
            name: "GPU Metal Cache/LLCC Ladder (2-64 MiB)",
            category: .memory,
            status: gpuBwSeries.count == sweepSizesMiB.count ? .pass : .fail,
            score: score,
            metrics: metrics,
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: "GPU BW GB/s [2..64M]=\(gpuBwSeries.map { String(format: "%.1f", $0) }.joined(separator: "/"))"
        )
    }

    // MARK: 3. Safe VM Memory Pressure & Leak Verification (~50-55% available RAM)
    private static func runVMPressureCheck(systemInfo: SystemInfo) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let baseMem = SystemProbe.currentProcessMemoryMB()

        // Query free + inactive + speculative pages via host_statistics64
        var vmStat = vm_statistics64()
        var count = mach_msg_type_number_t(MemoryLayout<vm_statistics64>.size / MemoryLayout<integer_t>.size)
        let kr = withUnsafeMutablePointer(to: &vmStat) { ptr in
            ptr.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
                host_statistics64(mach_host_self(), HOST_VM_INFO64, $0, &count)
            }
        }
        let pageSize = UInt64(vm_kernel_page_size)
        let availableBytes: UInt64
        if kr == KERN_SUCCESS {
            let availPages = UInt64(vmStat.free_count) + UInt64(vmStat.inactive_count) + UInt64(vmStat.purgeable_count)
            availableBytes = availPages * pageSize
        } else {
            availableBytes = systemInfo.memory_bytes / 2
        }

        // Safely target 50% of available memory (clamped to [512 MiB, 4096 MiB] to avoid triggering OOM/swap thrash)
        let targetRaw = min(availableBytes / 2, systemInfo.memory_bytes / 2)
        let clampedBytes = min(UInt64(4096) * 1024 * 1024, max(UInt64(512) * 1024 * 1024, targetRaw))
        let chunkMB = 64
        let chunkBytes = chunkMB * 1024 * 1024
        let chunkCount = max(4, Int(clampedBytes / UInt64(chunkBytes)))

        var addresses: [vm_address_t] = []
        addresses.reserveCapacity(chunkCount)
        var verified = true
        var accHash: UInt64 = 0xcbf29ce484222325

        let allocStart = CFAbsoluteTimeGetCurrent()
        for idx in 0..<chunkCount {
            var addr: vm_address_t = 0
            let res = vm_allocate(mach_task_self_, &addr, vm_size_t(chunkBytes), VM_FLAGS_ANYWHERE)
            guard res == KERN_SUCCESS else { break }
            addresses.append(addr)

            // Touch every 4 KiB page with deterministic signature
            let ptr = UnsafeMutableRawPointer(bitPattern: UInt(addr))!.assumingMemoryBound(to: UInt64.self)
            let stride64 = 4096 / MemoryLayout<UInt64>.size
            let pagesInChunk = chunkBytes / 4096
            let magic = UInt64(idx &+ 1) &* 0x517cc1b727220a95
            for p in 0..<pagesInChunk {
                ptr[p * stride64] = magic ^ UInt64(p)
            }
        }
        let touchElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - allocStart)
        let peakMem = SystemProbe.currentProcessMemoryMB()

        // Verify all pages intact before releasing
        for (idx, addr) in addresses.enumerated() {
            let ptr = UnsafeRawPointer(bitPattern: UInt(addr))!.assumingMemoryBound(to: UInt64.self)
            let stride64 = 4096 / MemoryLayout<UInt64>.size
            let pagesInChunk = chunkBytes / 4096
            let magic = UInt64(idx &+ 1) &* 0x517cc1b727220a95
            for p in 0..<pagesInChunk {
                let got = ptr[p * stride64]
                if got != (magic ^ UInt64(p)) {
                    verified = false
                    break
                }
                if (p & 255) == 0 {
                    accHash = (accHash ^ got) &* 0x100000001b3
                }
            }
        }

        // Release all VM allocations
        for addr in addresses {
            vm_deallocate(mach_task_self_, addr, vm_size_t(chunkBytes))
        }
        addresses.removeAll()
        usleep(100_000)

        let postMem = SystemProbe.currentProcessMemoryMB()
        let allocatedMB = Double(chunkCount * chunkMB)
        let leakedMB = max(0.0, postMem.footprintMB - baseMem.footprintMB)
        let leakDetected = leakedMB > 128.0
        let allocGbps = (Double(chunkCount * chunkBytes) / touchElapsed) / 1e9
        let pass = verified && !leakDetected && chunkCount >= 4
        let score = pass ? ScoringEngine.scoreHigherIsBetter(measured: allocGbps, reference: 5.0) : 0.0

        return BenchmarkItemResult(
            id: "memory.vm_pressure",
            name: "VM Pressure & Reclamation Self-Test",
            category: .memory,
            status: pass ? .pass : .fail,
            score: score,
            metrics: [
                "allocated_mb": .number(allocatedMB),
                "baseline_footprint_mb": .number(baseMem.footprintMB),
                "peak_footprint_mb": .number(peakMem.footprintMB),
                "post_free_footprint_mb": .number(postMem.footprintMB),
                "residual_delta_mb": .number((leakedMB * 10.0).rounded() / 10.0),
                "memory_leak_detected": .bool(leakDetected),
                "alloc_touch_gbps": .number(allocGbps),
                "primary_value": .number(allocGbps),
                "primary_unit": .text("GB/s")
            ],
            checksum: String(format: "%016llx", accHash),
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "Allocated %.0f MiB (peak %.0f MiB -> post %.0f MiB, delta %.1f MiB, verified=%@)",
                          allocatedMB, peakMem.footprintMB, postMem.footprintMB, leakedMB, verified ? "PASS" : "FAIL")
        )
    }
}
