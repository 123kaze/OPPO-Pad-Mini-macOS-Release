// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 6 — Display & 120 Hz ProMotion (CAMetalLayer + CADisplayLink + ColorSync P3).

import Foundation
import AppKit
import QuartzCore
import Metal

public enum DisplayModule {

    private struct DisplayUniforms {
        var time: Float
        var aspect: Float
        var frameIndex: Float
        var pad: Float
    }

    private final class Metal120HzStageView: NSView {
        let metalLayer = CAMetalLayer()
        private let device: MTLDevice
        private let queue: MTLCommandQueue
        private let pipeline: MTLRenderPipelineState
        private var displayLink: CADisplayLink?
        private var startTime: CFTimeInterval = 0
        private var lastTimestamp: CFTimeInterval = 0
        private var frameDeltasMs: [Double] = []
        private var frameCount: Int = 0
        private let targetDuration: CFTimeInterval
        private var onFinish: (([Double], Int, CFTimeInterval) -> Void)?
        private var didFinish = false

        init(frame: NSRect, device: MTLDevice, queue: MTLCommandQueue, pipeline: MTLRenderPipelineState, targetDuration: CFTimeInterval) {
            self.device = device
            self.queue = queue
            self.pipeline = pipeline
            self.targetDuration = targetDuration
            super.init(frame: frame)
            self.wantsLayer = true
            self.layer = metalLayer
            metalLayer.device = device
            metalLayer.pixelFormat = .bgra8Unorm
            metalLayer.framebufferOnly = true
            metalLayer.displaySyncEnabled = true
            metalLayer.maximumDrawableCount = 3
            if let screen = NSScreen.main {
                metalLayer.contentsScale = screen.backingScaleFactor
            }
            metalLayer.drawableSize = CGSize(width: frame.width * metalLayer.contentsScale,
                                             height: frame.height * metalLayer.contentsScale)
        }

        required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

        func startCapture(screen: NSScreen, completion: @escaping ([Double], Int, CFTimeInterval) -> Void) {
            self.onFinish = completion
            self.startTime = CACurrentMediaTime()
            self.lastTimestamp = 0
            self.frameDeltasMs.removeAll()
            self.frameCount = 0
            self.didFinish = false

            let link = screen.displayLink(target: self, selector: #selector(step(_:)))
            let maxHz = Float(max(60, screen.maximumFramesPerSecond))
            link.preferredFrameRateRange = CAFrameRateRange(minimum: maxHz, maximum: maxHz, preferred: maxHz)
            link.add(to: .main, forMode: .common)
            self.displayLink = link
        }

        func stopCapture() {
            displayLink?.invalidate()
            displayLink = nil
        }

        @objc private func step(_ link: CADisplayLink) {
            guard !didFinish else { return }
            let now = CACurrentMediaTime()
            let elapsed = now - startTime
            let warmupDuration: CFTimeInterval = 0.5

            if elapsed >= warmupDuration {
                if lastTimestamp > 0 {
                    let dtMs = (now - lastTimestamp) * 1000.0
                    if dtMs > 0.1 && dtMs < 500.0 {
                        frameDeltasMs.append(dtMs)
                    }
                }
                lastTimestamp = now
                frameCount += 1
            }

            renderFrame(time: Float(elapsed))

            if elapsed >= targetDuration + warmupDuration {
                didFinish = true
                let measureElapsed = max(1e-3, elapsed - warmupDuration)
                let deltas = frameDeltasMs
                let count = frameCount
                stopCapture()
                onFinish?(deltas, count, measureElapsed)
            }
        }

        private func renderFrame(time: Float) {
            guard let drawable = metalLayer.nextDrawable(),
                  let cb = queue.makeCommandBuffer() else { return }
            let rp = MTLRenderPassDescriptor()
            rp.colorAttachments[0].texture = drawable.texture
            rp.colorAttachments[0].loadAction = .clear
            rp.colorAttachments[0].clearColor = MTLClearColor(red: 0.04, green: 0.06, blue: 0.11, alpha: 1.0)
            rp.colorAttachments[0].storeAction = .store

            if let enc = cb.makeRenderCommandEncoder(descriptor: rp) {
                enc.setRenderPipelineState(pipeline)
                let w = Float(max(1, drawable.texture.width))
                let h = Float(max(1, drawable.texture.height))
                var u = DisplayUniforms(time: time, aspect: w / h, frameIndex: Float(frameCount), pad: 0)
                enc.setFragmentBytes(&u, length: MemoryLayout<DisplayUniforms>.size, index: 0)
                enc.drawPrimitives(type: .triangle, vertexStart: 0, vertexCount: 3)
                enc.endEncoding()
            }
            cb.present(drawable)
            cb.commit()
        }
    }

    public static func run(
        device: MTLDevice?,
        library: MTLLibrary?,
        stageHost: BenchmarkStageWindow?,
        systemInfo: SystemInfo
    ) -> [BenchmarkItemResult] {
        let t0 = CFAbsoluteTimeGetCurrent()
        guard let dev = device, let lib = library,
              let vs = lib.makeFunction(name: "fullscreen_vertex"),
              let fs = lib.makeFunction(name: "promotion_120hz_fragment"),
              let queue = dev.makeCommandQueue() else {
            return [BenchmarkItemResult(
                id: "display.promotion_120hz",
                name: "Display & 120 Hz ProMotion",
                category: .display,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "Metal display shader pipeline unavailable"
            )]
        }

        let rpd = MTLRenderPipelineDescriptor()
        rpd.vertexFunction = vs
        rpd.fragmentFunction = fs
        rpd.colorAttachments[0].pixelFormat = .bgra8Unorm
        guard let pipe = try? dev.makeRenderPipelineState(descriptor: rpd) else {
            return [BenchmarkItemResult(
                id: "display.promotion_120hz",
                name: "Display & 120 Hz ProMotion",
                category: .display,
                status: .fail,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "Failed to build display render pipeline"
            )]
        }

        guard let stage = stageHost else {
            return [BenchmarkItemResult(
                id: "display.promotion_120hz",
                name: "Display & 120 Hz ProMotion",
                category: .display,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "Headless session without WindowServer stage"
            )]
        }

        let sem = DispatchSemaphore(value: 0)
        var deltas: [Double] = []
        var totalFrames = 0
        var elapsedSec = 0.0
        var screenMaxHz = systemInfo.display_max_fps
        var stageView: Metal120HzStageView?

        let testDuration: CFTimeInterval = 3.0
        DispatchQueue.main.async {
            guard let screen = NSScreen.main ?? NSScreen.screens.first else {
                sem.signal()
                return
            }
            screenMaxHz = screen.maximumFramesPerSecond
            let v = Metal120HzStageView(
                frame: NSRect(x: 0, y: 0, width: 960, height: 540),
                device: dev,
                queue: queue,
                pipeline: pipe,
                targetDuration: testDuration
            )
            stageView = v
            stage.showContentView(v, title: "OPDMark — 120 Hz ProMotion Frame Pacing")
            v.startCapture(screen: screen) { d, cnt, el in
                deltas = d
                totalFrames = cnt
                elapsedSec = el
                sem.signal()
            }
        }

        // Hard timeout: testDuration + 3.5s
        let waitRes = sem.wait(timeout: .now() + testDuration + 3.5)

        DispatchQueue.main.sync {
            stageView?.stopCapture()
            stage.clearContentView()
            stageView = nil
        }

        if waitRes == .timedOut || deltas.count < 10 {
            return [BenchmarkItemResult(
                id: "display.promotion_120hz",
                name: "Display & 120 Hz ProMotion",
                category: .display,
                status: .skip,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "CADisplayLink produced insufficient frames (\(deltas.count)); display may be asleep or headless"
            )]
        }

        let sorted = deltas.sorted()
        func percentile(_ p: Double) -> Double {
            let idx = min(sorted.count - 1, max(0, Int((Double(sorted.count - 1) * p).rounded())))
            return (sorted[idx] * 100.0).rounded() / 100.0
        }

        let p50 = percentile(0.50)
        let p95 = percentile(0.95)
        let p99 = percentile(0.99)
        let maxMs = ((sorted.last ?? 0.0) * 100.0).rounded() / 100.0
        let fps = (Double(totalFrames) / max(1e-3, elapsedSec) * 10.0).rounded() / 10.0
        let drops12 = deltas.filter { $0 > 12.0 }.count
        let drops167 = deltas.filter { $0 > 16.7 }.count
        let dropRatePct = ((Double(drops12) / Double(deltas.count)) * 1000.0).rounded() / 10.0

        // Score combines achieved FPS (reference 120 Hz) and frame-pacing smoothness (P99 reference 9.5 ms)
        let fpsScore = ScoringEngine.scoreHigherIsBetter(measured: fps, reference: 120.0, clampMax: 1500.0)
        let paceScore = ScoringEngine.scoreLowerIsBetter(measured: max(4.0, p99), reference: 9.5, clampMax: 1500.0)
        let score = ScoringEngine.geometricMean([fpsScore, paceScore])

        return [BenchmarkItemResult(
            id: "display.promotion_120hz",
            name: "Display & 120 Hz ProMotion (\(screenMaxHz) Hz)",
            category: .display,
            status: .pass,
            score: score,
            metrics: [
                "fps": .number(fps),
                "target_hz": .number(Double(screenMaxHz)),
                "frame_count": .number(Double(totalFrames)),
                "p50_ms": .number(p50),
                "p95_ms": .number(p95),
                "p99_ms": .number(p99),
                "max_ms": .number(maxMs),
                "drops_over_12ms": .number(Double(drops12)),
                "drops_over_16_7ms": .number(Double(drops167)),
                "drop_rate_pct": .number(dropRatePct),
                "is_display_p3": .bool(systemInfo.display_is_p3),
                "colorspace": .text(systemInfo.display_color_space),
                "primary_value": .number(fps),
                "primary_unit": .text("FPS")
            ],
            checksum: "",
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%.1f/%d Hz | P50=%.2fms P95=%.2fms P99=%.2fms | drops>12ms=%d >16.7ms=%d | P3=%@ (%@)",
                          fps, screenMaxHz, p50, p95, p99, drops12, drops167,
                          systemInfo.display_is_p3 ? "YES" : "NO", systemInfo.display_color_space)
        )]
    }
}
