// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 4 — GPU Metal Full Stack (FP32/FP16 Compute, DRAM BW, 3D MSAA+Mipmap+IOSurface+Atomic).

import Foundation
import Metal
import IOSurface
import CoreVideo
import simd

public enum GPUModule {

    public static func run(device: MTLDevice?, library: MTLLibrary?) -> [BenchmarkItemResult] {
        guard let dev = device, let lib = library, let queue = dev.makeCommandQueue() else {
            return [
                BenchmarkItemResult(
                    id: "gpu.metal_unavailable",
                    name: "GPU Metal Device",
                    category: .gpu,
                    status: .fail,
                    score: 0,
                    duration_s: 0,
                    notes: "MTLCreateSystemDefaultDevice() or MTLLibrary unavailable"
                )
            ]
        }

        return [
            runComputeFP32(device: dev, library: lib, queue: queue),
            runComputeFP16(device: dev, library: lib, queue: queue),
            runStreamingBandwidth(device: dev, library: lib, queue: queue),
            runRender3DCorrectness(device: dev, library: lib, queue: queue)
        ]
    }

    // MARK: 1. FP32 ALU Compute
    private static func runComputeFP32(device: MTLDevice, library: MTLLibrary, queue: MTLCommandQueue) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        guard let fn = library.makeFunction(name: "alu_fp32_fma"),
              let pipe = try? device.makeComputePipelineState(function: fn) else {
            return BenchmarkItemResult(id: "gpu.compute_fp32", name: "GPU Metal Compute FP32", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "alu_fp32_fma pipeline failed")
        }

        let threads = 262_144 // 256K threads
        guard let outBuf = device.makeBuffer(length: threads * 16, options: .storageModeShared) else {
            return BenchmarkItemResult(id: "gpu.compute_fp32", name: "GPU Metal Compute FP32", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "Buffer alloc failed")
        }
        var iters: UInt32 = 256
        let tg = min(pipe.maxTotalThreadsPerThreadgroup, 256)

        func dispatchOne() -> Double {
            let s = CFAbsoluteTimeGetCurrent()
            guard let cb = queue.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else { return 0 }
            enc.setComputePipelineState(pipe)
            enc.setBuffer(outBuf, offset: 0, index: 0)
            enc.setBytes(&iters, length: 4, index: 1)
            enc.dispatchThreads(MTLSize(width: threads, height: 1, depth: 1),
                                threadsPerThreadgroup: MTLSize(width: tg, height: 1, depth: 1))
            enc.endEncoding()
            cb.commit()
            cb.waitUntilCompleted()
            return max(1e-6, CFAbsoluteTimeGetCurrent() - s)
        }

        // Warmup
        _ = dispatchOne()

        let runs = 160
        var gflopsRuns: [Double] = []
        // Per thread: iters * 32 float4 FMAs = iters * 32 * 8 FLOPs = iters * 256 FLOPs
        let flopsPerDispatch = Double(threads) * Double(iters) * 256.0
        for _ in 0..<runs {
            let dt = dispatchOne()
            gflopsRuns.append((flopsPerDispatch / dt) / 1e9)
        }

        let peak = gflopsRuns.max() ?? 0.0
        let avg = gflopsRuns.reduce(0, +) / Double(max(1, gflopsRuns.count))

        // Verify non-NaN deterministic quantized output
        let fp = outBuf.contents().bindMemory(to: Float.self, capacity: 256)
        var valid = true
        var qBytes = [UInt8](repeating: 0, count: 64)
        for i in 0..<64 {
            let v = fp[i]
            if !v.isFinite || abs(v) < 0.1 { valid = false }
            qBytes[i] = UInt8(clamping: Int((v * 10.0).rounded()) & 0xff)
        }
        let cs = qBytes.withUnsafeBytes { ScoringEngine.fnv1a64Hex($0) }
        let score = valid ? ScoringEngine.scoreHigherIsBetter(measured: avg, reference: 3500.0) : 0.0

        return BenchmarkItemResult(
            id: "gpu.compute_fp32",
            name: "GPU Metal Compute FP32 ALU",
            category: .gpu,
            status: valid ? .pass : .fail,
            score: score,
            metrics: [
                "avg_gflops": .number(avg),
                "peak_gflops": .number(peak),
                "primary_value": .number(avg),
                "primary_unit": .text("GFLOPS")
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%@: avg=%.1f GFLOPS, peak=%.1f GFLOPS", device.name, avg, peak)
        )
    }

    // MARK: 2. FP16 ALU Compute
    private static func runComputeFP16(device: MTLDevice, library: MTLLibrary, queue: MTLCommandQueue) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        guard let fn = library.makeFunction(name: "alu_fp16_fma"),
              let pipe = try? device.makeComputePipelineState(function: fn) else {
            return BenchmarkItemResult(id: "gpu.compute_fp16", name: "GPU Metal Compute FP16", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "alu_fp16_fma pipeline failed")
        }

        let threads = 262_144
        guard let outBuf = device.makeBuffer(length: threads * 8, options: .storageModeShared) else {
            return BenchmarkItemResult(id: "gpu.compute_fp16", name: "GPU Metal Compute FP16", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "Buffer alloc failed")
        }
        var iters: UInt32 = 256
        let tg = min(pipe.maxTotalThreadsPerThreadgroup, 256)

        func dispatchOne() -> Double {
            let s = CFAbsoluteTimeGetCurrent()
            guard let cb = queue.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else { return 0 }
            enc.setComputePipelineState(pipe)
            enc.setBuffer(outBuf, offset: 0, index: 0)
            enc.setBytes(&iters, length: 4, index: 1)
            enc.dispatchThreads(MTLSize(width: threads, height: 1, depth: 1),
                                threadsPerThreadgroup: MTLSize(width: tg, height: 1, depth: 1))
            enc.endEncoding()
            cb.commit()
            cb.waitUntilCompleted()
            return max(1e-6, CFAbsoluteTimeGetCurrent() - s)
        }

        _ = dispatchOne()
        let runs = 160
        var gflopsRuns: [Double] = []
        let flopsPerDispatch = Double(threads) * Double(iters) * 256.0
        for _ in 0..<runs {
            let dt = dispatchOne()
            gflopsRuns.append((flopsPerDispatch / dt) / 1e9)
        }
        let peak = gflopsRuns.max() ?? 0.0
        let avg = gflopsRuns.reduce(0, +) / Double(max(1, gflopsRuns.count))

        let raw16 = outBuf.contents().bindMemory(to: UInt16.self, capacity: 128)
        var nonZero = 0
        var qBytes = [UInt8](repeating: 0, count: 64)
        for i in 0..<64 {
            if raw16[i] != 0 { nonZero += 1 }
            qBytes[i] = UInt8((raw16[i] >> 8) & 0xff)
        }
        let valid = nonZero > 32
        let cs = qBytes.withUnsafeBytes { ScoringEngine.fnv1a64Hex($0) }
        let score = valid ? ScoringEngine.scoreHigherIsBetter(measured: avg, reference: 4000.0) : 0.0

        return BenchmarkItemResult(
            id: "gpu.compute_fp16",
            name: "GPU Metal Compute FP16 ALU",
            category: .gpu,
            status: valid ? .pass : .fail,
            score: score,
            metrics: [
                "avg_gflops": .number(avg),
                "peak_gflops": .number(peak),
                "primary_value": .number(avg),
                "primary_unit": .text("GFLOPS")
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%@ FP16: avg=%.1f GFLOPS, peak=%.1f GFLOPS", device.name, avg, peak)
        )
    }

    // MARK: 3. GPU DRAM Streaming Bandwidth (Triad)
    private static func runStreamingBandwidth(device: MTLDevice, library: MTLLibrary, queue: MTLCommandQueue) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        guard let fn = library.makeFunction(name: "mem_triad_fp32"),
              let pipe = try? device.makeComputePipelineState(function: fn) else {
            return BenchmarkItemResult(id: "gpu.memory_bandwidth", name: "GPU Streaming Bandwidth", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "mem_triad_fp32 pipeline failed")
        }

        // 3 buffers x 48 MiB = 144 MiB total (far larger than GPU L2/LLCC to force real DRAM streaming)
        let bufBytes = 48 * 1024 * 1024
        var count = UInt32(bufBytes / 16)
        guard let bufA = device.makeBuffer(length: bufBytes, options: .storageModePrivate),
              let bufB = device.makeBuffer(length: bufBytes, options: .storageModePrivate),
              let bufC = device.makeBuffer(length: bufBytes, options: .storageModePrivate) else {
            return BenchmarkItemResult(id: "gpu.memory_bandwidth", name: "GPU Streaming Bandwidth", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "Private buffer alloc failed")
        }

        // Initialize A & B via blit fill
        if let cb = queue.makeCommandBuffer(), let blit = cb.makeBlitCommandEncoder() {
            blit.fill(buffer: bufA, range: 0..<bufBytes, value: 0x3f)
            blit.fill(buffer: bufB, range: 0..<bufBytes, value: 0x3e)
            blit.endEncoding()
            cb.commit()
            cb.waitUntilCompleted()
        }

        let tg = min(pipe.maxTotalThreadsPerThreadgroup, 256)
        func runBatch(iters: Int) -> Double {
            let s = CFAbsoluteTimeGetCurrent()
            guard let cb = queue.makeCommandBuffer(), let enc = cb.makeComputeCommandEncoder() else { return 0 }
            enc.setComputePipelineState(pipe)
            enc.setBuffer(bufA, offset: 0, index: 0)
            enc.setBuffer(bufB, offset: 0, index: 1)
            enc.setBuffer(bufC, offset: 0, index: 2)
            enc.setBytes(&count, length: 4, index: 3)
            for _ in 0..<iters {
                enc.dispatchThreads(MTLSize(width: Int(count), height: 1, depth: 1),
                                    threadsPerThreadgroup: MTLSize(width: tg, height: 1, depth: 1))
            }
            enc.endEncoding()
            cb.commit()
            cb.waitUntilCompleted()
            return max(1e-6, CFAbsoluteTimeGetCurrent() - s)
        }

        _ = runBatch(iters: 2)
        let iters = 180
        let elapsed = runBatch(iters: iters)
        // Triad = 2 reads + 1 write = 3 * bufBytes per iter
        let gbps = (Double(iters) * Double(bufBytes) * 3.0 / elapsed) / 1e9
        let score = ScoringEngine.scoreHigherIsBetter(measured: gbps, reference: 150.0)

        return BenchmarkItemResult(
            id: "gpu.memory_bandwidth",
            name: "GPU DRAM Streaming Bandwidth (Triad)",
            category: .gpu,
            status: .pass,
            score: score,
            metrics: [
                "bandwidth_gbps": .number(gbps),
                "primary_value": .number(gbps),
                "primary_unit": .text("GB/s"),
                "working_set_mb": .number(Double(bufBytes * 3) / (1024.0 * 1024.0))
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "144 MiB Triad sustained: %.1f GB/s", gbps)
        )
    }

    // MARK: 4. 3D Offscreen Render (Vertex/Fragment + Mipmap + 4x MSAA + IOSurface Zero-Copy + Threadgroup/Atomic)
    private struct SceneVertex {
        var pos: SIMD3<Float>
        var normal: SIMD3<Float>
        var uv: SIMD2<Float>
    }

    private struct SceneUniforms {
        var mvp: simd_float4x4
        var model: simd_float4x4
        var lightDir: SIMD4<Float>
        var tint: SIMD4<Float>
    }

    private static func makePerspective(fovYRad: Float, aspect: Float, nearZ: Float, farZ: Float) -> simd_float4x4 {
        let yScale = 1.0 / tan(fovYRad * 0.5)
        let xScale = yScale / aspect
        let zRange = farZ - nearZ
        let zScale = -(farZ + nearZ) / zRange
        let wzScale = -2.0 * farZ * nearZ / zRange
        return simd_float4x4(columns: (
            SIMD4<Float>(xScale, 0, 0, 0),
            SIMD4<Float>(0, yScale, 0, 0),
            SIMD4<Float>(0, 0, zScale, -1),
            SIMD4<Float>(0, 0, wzScale, 0)
        ))
    }

    private static func makeRotationY(_ angle: Float) -> simd_float4x4 {
        let c = cos(angle), s = sin(angle)
        return simd_float4x4(columns: (
            SIMD4<Float>(c, 0, -s, 0),
            SIMD4<Float>(0, 1, 0, 0),
            SIMD4<Float>(s, 0, c, 0),
            SIMD4<Float>(0, 0, 0, 1)
        ))
    }

    private static func makeRotationX(_ angle: Float) -> simd_float4x4 {
        let c = cos(angle), s = sin(angle)
        return simd_float4x4(columns: (
            SIMD4<Float>(1, 0, 0, 0),
            SIMD4<Float>(0, c, s, 0),
            SIMD4<Float>(0, -s, c, 0),
            SIMD4<Float>(0, 0, 0, 1)
        ))
    }

    private static func makeTranslation(_ x: Float, _ y: Float, _ z: Float) -> simd_float4x4 {
        simd_float4x4(columns: (
            SIMD4<Float>(1, 0, 0, 0),
            SIMD4<Float>(0, 1, 0, 0),
            SIMD4<Float>(0, 0, 1, 0),
            SIMD4<Float>(x, y, z, 1)
        ))
    }

    private static func buildUVSphereMesh(stacks: Int = 24, slices: Int = 36) -> ([SceneVertex], [UInt32]) {
        var verts: [SceneVertex] = []
        var indices: [UInt32] = []
        for i in 0...stacks {
            let v = Float(i) / Float(stacks)
            let phi = v * .pi
            for j in 0...slices {
                let u = Float(j) / Float(slices)
                let theta = u * 2.0 * .pi
                let nx = sin(phi) * cos(theta)
                let ny = cos(phi)
                let nz = sin(phi) * sin(theta)
                verts.append(SceneVertex(pos: SIMD3<Float>(nx, ny, nz), normal: SIMD3<Float>(nx, ny, nz), uv: SIMD2<Float>(u * 4.0, v * 2.0)))
            }
        }
        let stride = slices + 1
        for i in 0..<stacks {
            for j in 0..<slices {
                let a = UInt32(i * stride + j)
                let b = UInt32((i + 1) * stride + j)
                let c = UInt32((i + 1) * stride + j + 1)
                let d = UInt32(i * stride + j + 1)
                indices.append(contentsOf: [a, b, d, b, c, d])
            }
        }
        return (verts, indices)
    }

    private static func runRender3DCorrectness(device: MTLDevice, library: MTLLibrary, queue: MTLCommandQueue) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let width = 512
        let height = 512
        let sampleCount = device.supportsTextureSampleCount(4) ? 4 : 1

        guard let vs = library.makeFunction(name: "scene_vertex"),
              let fs = library.makeFunction(name: "scene_fragment"),
              let histFn = library.makeFunction(name: "tg_atomic_histogram"),
              let histPipe = try? device.makeComputePipelineState(function: histFn) else {
            return BenchmarkItemResult(id: "gpu.render_3d_correctness", name: "GPU 3D Render Correctness", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "Shader functions missing")
        }

        // Vertex descriptor matching SceneVertex (pos: offset 0, normal: offset 16, uv: offset 32, stride: 48)
        let vDesc = MTLVertexDescriptor()
        vDesc.attributes[0].format = .float3
        vDesc.attributes[0].offset = MemoryLayout<SceneVertex>.offset(of: \.pos) ?? 0
        vDesc.attributes[0].bufferIndex = 0
        vDesc.attributes[1].format = .float3
        vDesc.attributes[1].offset = MemoryLayout<SceneVertex>.offset(of: \.normal) ?? 16
        vDesc.attributes[1].bufferIndex = 0
        vDesc.attributes[2].format = .float2
        vDesc.attributes[2].offset = MemoryLayout<SceneVertex>.offset(of: \.uv) ?? 32
        vDesc.attributes[2].bufferIndex = 0
        vDesc.layouts[0].stride = MemoryLayout<SceneVertex>.stride

        let rpd = MTLRenderPipelineDescriptor()
        rpd.vertexFunction = vs
        rpd.fragmentFunction = fs
        rpd.vertexDescriptor = vDesc
        rpd.colorAttachments[0].pixelFormat = .bgra8Unorm
        rpd.depthAttachmentPixelFormat = .depth32Float
        rpd.rasterSampleCount = sampleCount

        guard let renderPipe = try? device.makeRenderPipelineState(descriptor: rpd) else {
            return BenchmarkItemResult(id: "gpu.render_3d_correctness", name: "GPU 3D Render Correctness", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "Render pipeline creation failed")
        }

        let dsDesc = MTLDepthStencilDescriptor()
        dsDesc.depthCompareFunction = .less
        dsDesc.isDepthWriteEnabled = true
        let depthState = device.makeDepthStencilState(descriptor: dsDesc)

        // Create IOSurface-backed BGRA8 resolve texture (zero-copy GPU -> CPU)
        let bytesPerRow = width * 4
        let surfProps: [IOSurfacePropertyKey: Any] = [
            .width: width,
            .height: height,
            .bytesPerElement: 4,
            .bytesPerRow: bytesPerRow,
            .allocSize: bytesPerRow * height,
            .pixelFormat: kCVPixelFormatType_32BGRA
        ]
        guard let ioSurface = IOSurfaceCreate(surfProps as CFDictionary) else {
            return BenchmarkItemResult(id: "gpu.render_3d_correctness", name: "GPU 3D Render Correctness", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "IOSurfaceCreate failed")
        }
        let resolveDesc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: width, height: height, mipmapped: false)
        resolveDesc.usage = [.renderTarget, .shaderRead]
        resolveDesc.storageMode = .shared
        guard let resolveTex = device.makeTexture(descriptor: resolveDesc, iosurface: ioSurface, plane: 0) else {
            return BenchmarkItemResult(id: "gpu.render_3d_correctness", name: "GPU 3D Render Correctness", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "IOSurface MTLTexture creation failed")
        }

        // MSAA color + depth textures
        let msaaTex: MTLTexture
        if sampleCount > 1 {
            let md = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .bgra8Unorm, width: width, height: height, mipmapped: false)
            md.textureType = .type2DMultisample
            md.sampleCount = sampleCount
            md.usage = .renderTarget
            md.storageMode = .private
            guard let mt = device.makeTexture(descriptor: md) else {
                return BenchmarkItemResult(id: "gpu.render_3d_correctness", name: "GPU 3D Render Correctness", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "MSAA texture alloc failed")
            }
            msaaTex = mt
        } else {
            msaaTex = resolveTex
        }

        let depthDesc = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .depth32Float, width: width, height: height, mipmapped: false)
        depthDesc.textureType = sampleCount > 1 ? .type2DMultisample : .type2D
        depthDesc.sampleCount = sampleCount
        depthDesc.usage = .renderTarget
        depthDesc.storageMode = .private
        guard let depthTex = device.makeTexture(descriptor: depthDesc) else {
            return BenchmarkItemResult(id: "gpu.render_3d_correctness", name: "GPU 3D Render Correctness", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "Depth texture alloc failed")
        }

        // Mipmapped procedural checker/color texture (256x256)
        let texSize = 256
        let td = MTLTextureDescriptor.texture2DDescriptor(pixelFormat: .rgba8Unorm, width: texSize, height: texSize, mipmapped: true)
        td.usage = [.shaderRead]
        guard let colorTex = device.makeTexture(descriptor: td) else {
            return BenchmarkItemResult(id: "gpu.render_3d_correctness", name: "GPU 3D Render Correctness", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "Color texture alloc failed")
        }
        var texPixels = [UInt8](repeating: 0, count: texSize * texSize * 4)
        for y in 0..<texSize {
            for x in 0..<texSize {
                let off = (y * texSize + x) * 4
                let chk = (((x / 16) + (y / 16)) & 1) == 0
                texPixels[off + 0] = chk ? UInt8(60 + (x * 180) / texSize) : 230
                texPixels[off + 1] = chk ? UInt8(140 + (y * 100) / texSize) : 95
                texPixels[off + 2] = chk ? 245 : UInt8(80 + (x * 160) / texSize)
                texPixels[off + 3] = 255
            }
        }
        colorTex.replace(region: MTLRegionMake2D(0, 0, texSize, texSize), mipmapLevel: 0, withBytes: texPixels, bytesPerRow: texSize * 4)
        if let cb = queue.makeCommandBuffer(), let blit = cb.makeBlitCommandEncoder() {
            blit.generateMipmaps(for: colorTex)
            blit.endEncoding()
            cb.commit()
            cb.waitUntilCompleted()
        }

        let sampDesc = MTLSamplerDescriptor()
        sampDesc.minFilter = .linear
        sampDesc.magFilter = .linear
        sampDesc.mipFilter = .linear
        sampDesc.sAddressMode = .repeat
        sampDesc.tAddressMode = .repeat
        let sampler = device.makeSamplerState(descriptor: sampDesc)

        let (verts, indices) = buildUVSphereMesh()
        guard let vBuf = device.makeBuffer(bytes: verts, length: verts.count * MemoryLayout<SceneVertex>.stride, options: .storageModeShared),
              let iBuf = device.makeBuffer(bytes: indices, length: indices.count * MemoryLayout<UInt32>.size, options: .storageModeShared),
              let histBuf = device.makeBuffer(length: 16 * 4, options: .storageModeShared),
              let cntBuf = device.makeBuffer(length: 4, options: .storageModeShared) else {
            return BenchmarkItemResult(id: "gpu.render_3d_correctness", name: "GPU 3D Render Correctness", category: .gpu, status: .fail, score: 0, duration_s: 0, notes: "Geometry buffer alloc failed")
        }

        let proj = makePerspective(fovYRad: .pi / 3.0, aspect: 1.0, nearZ: 0.1, farZ: 20.0)
        let view = makeTranslation(0, 0, -3.2)

        func renderFrame(angle: Float, runHistogram: Bool) {
            guard let cb = queue.makeCommandBuffer() else { return }
            let pass = MTLRenderPassDescriptor()
            pass.colorAttachments[0].texture = msaaTex
            pass.colorAttachments[0].loadAction = .clear
            pass.colorAttachments[0].clearColor = MTLClearColor(red: 0.06, green: 0.09, blue: 0.15, alpha: 1.0)
            if sampleCount > 1 {
                pass.colorAttachments[0].resolveTexture = resolveTex
                pass.colorAttachments[0].storeAction = .multisampleResolve
            } else {
                pass.colorAttachments[0].storeAction = .store
            }
            pass.depthAttachment.texture = depthTex
            pass.depthAttachment.loadAction = .clear
            pass.depthAttachment.clearDepth = 1.0
            pass.depthAttachment.storeAction = .dontCare

            if let enc = cb.makeRenderCommandEncoder(descriptor: pass) {
                enc.setRenderPipelineState(renderPipe)
                if let ds = depthState { enc.setDepthStencilState(ds) }
                enc.setVertexBuffer(vBuf, offset: 0, index: 0)
                enc.setFragmentTexture(colorTex, index: 0)
                enc.setFragmentSamplerState(sampler, index: 0)

                // Draw 5 spheres in a deterministic 3D cluster
                let offsets: [SIMD3<Float>] = [
                    SIMD3(0, 0, 0),
                    SIMD3(-1.1, 0.7, -0.8),
                    SIMD3(1.1, 0.7, -0.8),
                    SIMD3(-1.1, -0.7, -0.5),
                    SIMD3(1.1, -0.7, -0.5)
                ]
                for (idx, off) in offsets.enumerated() {
                    let s: Float = idx == 0 ? 0.85 : 0.48
                    let scaleMat = simd_float4x4(diagonal: SIMD4<Float>(s, s, s, 1))
                    let model = makeTranslation(off.x, off.y, off.z) * makeRotationY(angle + Float(idx) * 0.7) * makeRotationX(0.35) * scaleMat
                    var u = SceneUniforms(
                        mvp: proj * view * model,
                        model: model,
                        lightDir: SIMD4<Float>(0.6, 0.8, 0.7, 0),
                        tint: SIMD4<Float>(1.0, idx % 2 == 0 ? 0.95 : 0.85, 0.98, 1.0)
                    )
                    enc.setVertexBytes(&u, length: MemoryLayout<SceneUniforms>.size, index: 1)
                    enc.setFragmentBytes(&u, length: MemoryLayout<SceneUniforms>.size, index: 1)
                    enc.drawIndexedPrimitives(type: .triangle, indexCount: indices.count, indexType: .uint32, indexBuffer: iBuf, indexBufferOffset: 0)
                }
                enc.endEncoding()
            }

            if runHistogram {
                memset(histBuf.contents(), 0, 16 * 4)
                memset(cntBuf.contents(), 0, 4)
                if let cenc = cb.makeComputeCommandEncoder() {
                    cenc.setComputePipelineState(histPipe)
                    cenc.setTexture(resolveTex, index: 0)
                    cenc.setBuffer(histBuf, offset: 0, index: 0)
                    cenc.setBuffer(cntBuf, offset: 0, index: 1)
                    cenc.dispatchThreads(MTLSize(width: width, height: height, depth: 1),
                                         threadsPerThreadgroup: MTLSize(width: 16, height: 16, depth: 1))
                    cenc.endEncoding()
                }
            }

            cb.commit()
            cb.waitUntilCompleted()
        }

        // Timed throughput pass (480 frames for steady GPU DCVS)
        renderFrame(angle: 0.5, runHistogram: false)
        let frames = 480
        let rStart = CFAbsoluteTimeGetCurrent()
        for f in 0..<frames {
            renderFrame(angle: Float(f) * 0.05, runHistogram: false)
        }
        let rElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - rStart)
        let fps = Double(frames) / rElapsed

        // Deterministic verification frame + atomic histogram + IOSurface zero-copy CPU readback
        renderFrame(angle: 0.75, runHistogram: true)

        let atomicTotal = cntBuf.contents().bindMemory(to: UInt32.self, capacity: 1).pointee
        let expectedTotal = UInt32(width * height)
        let atomicExact = (atomicTotal == expectedTotal)

        IOSurfaceLock(ioSurface, .readOnly, nil)
        let basePtr = IOSurfaceGetBaseAddress(ioSurface).assumingMemoryBound(to: UInt8.self)
        var blocks = [UInt8](repeating: 0, count: 16 * 16 * 3)
        var sumR = 0.0, sumG = 0.0, sumB = 0.0
        for by in 0..<16 {
            for bx in 0..<16 {
                var r = 0, g = 0, b = 0
                for dy in 0..<32 {
                    for dx in 0..<32 {
                        let off = (by * 32 + dy) * bytesPerRow + (bx * 32 + dx) * 4
                        b += Int(basePtr[off + 0])
                        g += Int(basePtr[off + 1])
                        r += Int(basePtr[off + 2])
                    }
                }
                let bi = (by * 16 + bx) * 3
                blocks[bi + 0] = UInt8((r / 1024) >> 4)
                blocks[bi + 1] = UInt8((g / 1024) >> 4)
                blocks[bi + 2] = UInt8((b / 1024) >> 4)
                sumR += Double(r) / 1024.0
                sumG += Double(g) / 1024.0
                sumB += Double(b) / 1024.0
            }
        }
        IOSurfaceUnlock(ioSurface, .readOnly, nil)

        let meanR = sumR / 256.0
        let meanG = sumG / 256.0
        let meanB = sumB / 256.0
        // Sanity check: scene must not be all-black or all-white
        let pixelsSane = meanR > 20.0 && meanR < 235.0 && meanG > 20.0 && meanB > 25.0
        let pass = atomicExact && pixelsSane
        let cs = blocks.withUnsafeBytes { ScoringEngine.fnv1a64Hex($0) }
        let score = pass ? ScoringEngine.scoreHigherIsBetter(measured: fps, reference: 2500.0) : 0.0

        return BenchmarkItemResult(
            id: "gpu.render_3d_correctness",
            name: "GPU 3D Render (MSAA+Mipmap+IOSurface+Atomic)",
            category: .gpu,
            status: pass ? .pass : .fail,
            score: score,
            metrics: [
                "fps": .number(fps),
                "primary_value": .number(fps),
                "primary_unit": .text("FPS"),
                "msaa_samples": .number(Double(sampleCount)),
                "atomic_pixel_count": .number(Double(atomicTotal)),
                "atomic_exact": .bool(atomicExact),
                "mean_r": .number((meanR * 10.0).rounded() / 10.0),
                "mean_g": .number((meanG * 10.0).rounded() / 10.0),
                "mean_b": .number((meanB * 10.0).rounded() / 10.0)
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%.1f FPS (MSAA=%dx, atomic=%u/%u, meanRGB=%.1f/%.1f/%.1f)", fps, sampleCount, atomicTotal, expectedTotal, meanR, meanG, meanB)
        )
    }
}
