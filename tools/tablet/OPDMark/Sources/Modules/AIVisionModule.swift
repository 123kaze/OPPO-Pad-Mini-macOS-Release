// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 8 — On-Device AI (MetalPerformanceShaders MatMul FP16/FP32) & CoreImage 4K Metal Pipeline.

import Foundation
import Metal
import MetalPerformanceShaders
import CoreImage
import Accelerate

public enum AIVisionModule {

    public static func run(device: MTLDevice?) -> [BenchmarkItemResult] {
        guard let dev = device else {
            return [
                BenchmarkItemResult(id: "ai_vision.mps_matmul", name: "MPS Matrix Multiplication", category: .aiVision, status: .skip, score: 0, duration_s: 0, notes: "Metal device unavailable"),
                BenchmarkItemResult(id: "ai_vision.coreimage_4k", name: "CoreImage 4K Metal Pipeline", category: .aiVision, status: .skip, score: 0, duration_s: 0, notes: "Metal device unavailable")
            ]
        }
        return [
            runMPSMatMul(device: dev),
            runCoreImage4K(device: dev)
        ]
    }

    // MARK: 1. MPSMatrixMultiplication FP16 + FP32 vs CPU Accelerate Verification
    private static func runMPSMatMul(device: MTLDevice) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        guard MPSSupportsMTLDevice(device), let queue = device.makeCommandQueue() else {
            return BenchmarkItemResult(
                id: "ai_vision.mps_matmul",
                name: "MPS Matrix Multiplication (FP16/FP32)",
                category: .aiVision,
                status: .fallback,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "MPSSupportsMTLDevice returned false"
            )
        }

        // Step A: Numerical verification (256x256 FP32 MPS vs Accelerate cblas_sgemm)
        let vN = 256
        var cpuA = [Float](repeating: 0, count: vN * vN)
        var cpuB = [Float](repeating: 0, count: vN * vN)
        var cpuC = [Float](repeating: 0, count: vN * vN)
        for i in 0..<(vN * vN) {
            cpuA[i] = Float((i * 13 + 5) & 255) / 256.0 - 0.5
            cpuB[i] = Float((i * 29 + 11) & 255) / 256.0 - 0.5
        }
        let cpuStart = CFAbsoluteTimeGetCurrent()
        for _ in 0..<8 {
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, Int32(vN), Int32(vN), Int32(vN), 1.0, cpuA, Int32(vN), cpuB, Int32(vN), 0.0, &cpuC, Int32(vN))
        }
        let cpuElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - cpuStart)
        let cpuGflops = (8.0 * 2.0 * Double(vN * vN * vN) / cpuElapsed) / 1e9

        let vRowBytes = MPSMatrixDescriptor.rowBytes(forColumns: vN, dataType: .float32)
        guard let vBufA = device.makeBuffer(length: vN * vRowBytes, options: .storageModeShared),
              let vBufB = device.makeBuffer(length: vN * vRowBytes, options: .storageModeShared),
              let vBufC = device.makeBuffer(length: vN * vRowBytes, options: .storageModeShared) else {
            return BenchmarkItemResult(id: "ai_vision.mps_matmul", name: "MPS Matrix Multiplication", category: .aiVision, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "Verification buffer alloc failed")
        }
        cpuA.withUnsafeBytes { aRaw in
            cpuB.withUnsafeBytes { bRaw in
                let aBase = aRaw.baseAddress!
                let bBase = bRaw.baseAddress!
                for r in 0..<vN {
                    memcpy(vBufA.contents() + r * vRowBytes, aBase + r * vN * 4, vN * 4)
                    memcpy(vBufB.contents() + r * vRowBytes, bBase + r * vN * 4, vN * 4)
                }
            }
        }
        let vDesc = MPSMatrixDescriptor(rows: vN, columns: vN, rowBytes: vRowBytes, dataType: .float32)
        let mA = MPSMatrix(buffer: vBufA, descriptor: vDesc)
        let mB = MPSMatrix(buffer: vBufB, descriptor: vDesc)
        let mC = MPSMatrix(buffer: vBufC, descriptor: vDesc)
        let vOp = MPSMatrixMultiplication(device: device, transposeLeft: false, transposeRight: false, resultRows: vN, resultColumns: vN, interiorColumns: vN, alpha: 1.0, beta: 0.0)
        if let cb = queue.makeCommandBuffer() {
            vOp.encode(commandBuffer: cb, leftMatrix: mA, rightMatrix: mB, resultMatrix: mC)
            cb.commit()
            cb.waitUntilCompleted()
        }

        var maxErr: Float = 0.0
        var qBytes = [UInt8](repeating: 0, count: 64)
        for r in 0..<vN {
            let rowPtr = (vBufC.contents() + r * vRowBytes).assumingMemoryBound(to: Float.self)
            for c in 0..<vN {
                let err = abs(rowPtr[c] - cpuC[r * vN + c])
                if err > maxErr { maxErr = err }
            }
            if r < 64 {
                qBytes[r] = UInt8(clamping: Int((rowPtr[r] * 10.0).rounded()) & 0xff)
            }
        }

        // Step B: Full-size 2048x2048 FP32 & FP16 throughput benchmark
        let N = 2048
        func benchMatMul(dataType: MPSDataType, elemBytes: Int, iters: Int) -> Double {
            let rb = MPSMatrixDescriptor.rowBytes(forColumns: N, dataType: dataType)
            guard let bA = device.makeBuffer(length: N * rb, options: .storageModePrivate),
                  let bB = device.makeBuffer(length: N * rb, options: .storageModePrivate),
                  let bC = device.makeBuffer(length: N * rb, options: .storageModePrivate) else { return 0.0 }
            if let cb = queue.makeCommandBuffer(), let blit = cb.makeBlitCommandEncoder() {
                blit.fill(buffer: bA, range: 0..<(N * rb), value: 0x3c)
                blit.fill(buffer: bB, range: 0..<(N * rb), value: 0x3c)
                blit.endEncoding()
                cb.commit()
                cb.waitUntilCompleted()
            }
            let desc = MPSMatrixDescriptor(rows: N, columns: N, rowBytes: rb, dataType: dataType)
            let ma = MPSMatrix(buffer: bA, descriptor: desc)
            let mb = MPSMatrix(buffer: bB, descriptor: desc)
            let mc = MPSMatrix(buffer: bC, descriptor: desc)
            let op = MPSMatrixMultiplication(device: device, transposeLeft: false, transposeRight: false, resultRows: N, resultColumns: N, interiorColumns: N, alpha: 1.0, beta: 0.0)

            // Warmup
            if let cb = queue.makeCommandBuffer() {
                op.encode(commandBuffer: cb, leftMatrix: ma, rightMatrix: mb, resultMatrix: mc)
                cb.commit()
                cb.waitUntilCompleted()
            }
            let s = CFAbsoluteTimeGetCurrent()
            if let cb = queue.makeCommandBuffer() {
                for _ in 0..<iters {
                    op.encode(commandBuffer: cb, leftMatrix: ma, rightMatrix: mb, resultMatrix: mc)
                }
                cb.commit()
                cb.waitUntilCompleted()
            }
            let dt = max(1e-6, CFAbsoluteTimeGetCurrent() - s)
            let flops = Double(iters) * 2.0 * Double(N) * Double(N) * Double(N)
            return (flops / dt) / 1e12 // TFLOPS
        }

        let fp32Tflops = benchMatMul(dataType: .float32, elemBytes: 4, iters: 80)
        let fp16Tflops = benchMatMul(dataType: .float16, elemBytes: 2, iters: 120)
        let gpuVsCpuSpeedup = cpuGflops > 0 ? ((fp32Tflops * 1000.0) / cpuGflops) : 0.0
        let valid = maxErr < 1e-2 && fp32Tflops > 0.01 && fp16Tflops > 0.01
        let geoTflops = ScoringEngine.geometricMean([fp32Tflops, fp16Tflops])
        let score = valid ? ScoringEngine.scoreHigherIsBetter(measured: geoTflops, reference: 2.9) : 0.0
        let cs = qBytes.withUnsafeBytes { ScoringEngine.fnv1a64Hex($0) }

        return BenchmarkItemResult(
            id: "ai_vision.mps_matmul",
            name: "MPS Matrix Multiplication (2048 FP16/FP32)",
            category: .aiVision,
            status: valid ? .pass : .fail,
            score: score,
            metrics: [
                "fp16_tflops": .number((fp16Tflops * 1000.0).rounded() / 1000.0),
                "fp32_tflops": .number((fp32Tflops * 1000.0).rounded() / 1000.0),
                "primary_value": .number((fp16Tflops * 1000.0).rounded() / 1000.0),
                "primary_unit": .text("TFLOPS"),
                "gpu_vs_cpu_speedup": .number((gpuVsCpuSpeedup * 10.0).rounded() / 10.0),
                "max_abs_err": .number(Double(maxErr))
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "FP16=%.2f TFLOPS, FP32=%.2f TFLOPS (%.1fx vs CPU SGEMM, maxErr=%.2e)",
                          fp16Tflops, fp32Tflops, gpuVsCpuSpeedup, maxErr)
        )
    }

    // MARK: 2. CoreImage 4K Metal Multi-Stage Filter Chain
    private static func runCoreImage4K(device: MTLDevice) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let width = 3840
        let height = 2160
        let colorSpace = CGColorSpaceCreateDeviceRGB()

        // Generate deterministic 4K synthetic bitmap once
        var srcPixels = [UInt8](repeating: 0, count: width * height * 4)
        for y in 0..<height {
            let rowOff = y * width * 4
            let gy = UInt8((y * 255) / height)
            for x in 0..<width {
                let off = rowOff + x * 4
                let chk = (((x / 64) + (y / 64)) & 1) == 0
                srcPixels[off + 0] = chk ? UInt8((x * 255) / width) : 220
                srcPixels[off + 1] = gy
                srcPixels[off + 2] = chk ? 180 : UInt8(255 - gy)
                srcPixels[off + 3] = 255
            }
        }
        let srcData = Data(srcPixels)
        let baseImg = CIImage(bitmapData: srcData, bytesPerRow: width * 4, size: CGSize(width: width, height: height), format: .RGBA8, colorSpace: colorSpace)

        let ciCtx = CIContext(mtlDevice: device, options: [
            .workingColorSpace: colorSpace,
            .cacheIntermediates: false
        ])

        let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: width, height: height, mipmapped: false)
        td.usage = [.shaderRead, .shaderWrite, .renderTarget]
        td.storageMode = .shared
        guard let outTex = device.makeTexture(descriptor: td),
              let queue = device.makeCommandQueue() else {
            return BenchmarkItemResult(id: "ai_vision.coreimage_4k", name: "CoreImage 4K Metal Filter Chain", category: .aiVision, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "4K texture alloc failed")
        }

        let bounds = CGRect(x: 0, y: 0, width: width, height: height)

        func runChain(blurRadius: Double) {
            let filtered = baseImg
                .clampedToExtent()
                .applyingFilter("CIGaussianBlur", parameters: [kCIInputRadiusKey: blurRadius])
                .cropped(to: bounds)
                .applyingFilter("CIColorControls", parameters: [kCIInputSaturationKey: 1.25, kCIInputContrastKey: 1.12, kCIInputBrightnessKey: 0.02])
                .applyingFilter("CIUnsharpMask", parameters: [kCIInputRadiusKey: 2.5, kCIInputIntensityKey: 0.65])
                .applyingFilter("CIVignette", parameters: [kCIInputIntensityKey: 0.8, kCIInputRadiusKey: 1.5])
            guard let cb = queue.makeCommandBuffer() else { return }
            ciCtx.render(filtered, to: outTex, commandBuffer: cb, bounds: bounds, colorSpace: colorSpace)
            cb.commit()
            cb.waitUntilCompleted()
        }

        // Warmup
        runChain(blurRadius: 6.0)

        let iters = 45
        let benchStart = CFAbsoluteTimeGetCurrent()
        for i in 0..<iters {
            runChain(blurRadius: 4.0 + Double(i % 5))
        }
        let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - benchStart)
        let fps4k = Double(iters) / elapsed
        let mpixPerSec = (Double(iters) * Double(width * height) / elapsed) / 1e6

        // Deterministic verification pass
        runChain(blurRadius: 5.0)
        var rowBuf = [UInt8](repeating: 0, count: width * 4)
        var qBytes = [UInt8](repeating: 0, count: 16 * 16 * 3)
        var nonZero = 0
        for sy in 0..<16 {
            let y = (sy * height) / 16 + height / 32
            outTex.getBytes(&rowBuf, bytesPerRow: width * 4, from: MTLRegionMake2D(0, y, width, 1), mipmapLevel: 0)
            for sx in 0..<16 {
                let x = (sx * width) / 16 + width / 32
                let off = x * 4
                let r = rowBuf[off], g = rowBuf[off + 1], b = rowBuf[off + 2]
                if r > 5 || g > 5 || b > 5 { nonZero += 1 }
                let qi = (sy * 16 + sx) * 3
                qBytes[qi] = r >> 4
                qBytes[qi + 1] = g >> 4
                qBytes[qi + 2] = b >> 4
            }
        }

        let valid = nonZero > 128
        let cs = qBytes.withUnsafeBytes { ScoringEngine.fnv1a64Hex($0) }
        let score = valid ? ScoringEngine.scoreHigherIsBetter(measured: fps4k, reference: 50.0) : 0.0

        return BenchmarkItemResult(
            id: "ai_vision.coreimage_4k",
            name: "CoreImage 4K Metal Filter Chain",
            category: .aiVision,
            status: valid ? .pass : .fail,
            score: score,
            metrics: [
                "fps_4k": .number((fps4k * 10.0).rounded() / 10.0),
                "mpix_per_sec": .number((mpixPerSec * 10.0).rounded() / 10.0),
                "primary_value": .number((fps4k * 10.0).rounded() / 10.0),
                "primary_unit": .text("FPS")
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%.1f 4K FPS (%.0f MPix/s) across 4-stage Metal CIContext pipeline", fps4k, mpixPerSec)
        )
    }
}
