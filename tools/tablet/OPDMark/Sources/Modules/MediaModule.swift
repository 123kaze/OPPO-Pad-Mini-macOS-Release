// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 7 — Media Hardware Encode & Decode (VideoToolbox 4K HEVC & H.264 + HW_ACCEL vs CPU_FALLBACK).

import Foundation
import VideoToolbox
import CoreMedia
import CoreVideo

public enum MediaModule {

    public static func run() -> [BenchmarkItemResult] {
        // Generate 45 deterministic 4K NV12 frames once and reuse for both HEVC and H.264
        let width = 3840
        let height = 2160
        let frameCount = 45
        let frames = generate4KFrames(width: width, height: height, count: frameCount)
        guard !frames.isEmpty else {
            return [BenchmarkItemResult(
                id: "media.videotoolbox_hevc",
                name: "VideoToolbox 4K HEVC",
                category: .media,
                status: .fail,
                score: 0,
                duration_s: 0,
                notes: "Failed to allocate 4K NV12 CVPixelBuffers"
            )]
        }

        let hevc = runCodecBench(
            id: "media.videotoolbox_hevc",
            name: "VideoToolbox 4K HEVC Encode & Decode",
            codec: kCMVideoCodecType_HEVC,
            frames: frames,
            width: width,
            height: height,
            refFps: 95.0
        )
        let h264 = runCodecBench(
            id: "media.videotoolbox_h264",
            name: "VideoToolbox 4K H.264 Encode & Decode",
            codec: kCMVideoCodecType_H264,
            frames: frames,
            width: width,
            height: height,
            refFps: 110.0
        )
        return [hevc, h264]
    }

    private static func generate4KFrames(width: Int, height: Int, count: Int) -> [CVPixelBuffer] {
        let attrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
            kCVPixelBufferWidthKey: width,
            kCVPixelBufferHeightKey: height,
            kCVPixelBufferIOSurfacePropertiesKey: [:]
        ]
        var result: [CVPixelBuffer] = []
        result.reserveCapacity(count)

        // Pre-build a fast horizontal base pattern and vary moving bands per frame
        for f in 0..<count {
            var pbOpt: CVPixelBuffer?
            let st = CVPixelBufferCreate(kCFAllocatorDefault, width, height, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, attrs as CFDictionary, &pbOpt)
            guard st == kCVReturnSuccess, let pb = pbOpt else { break }
            CVPixelBufferLockBaseAddress(pb, [])

            if let yBase = CVPixelBufferGetBaseAddressOfPlane(pb, 0)?.assumingMemoryBound(to: UInt8.self) {
                let yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0)
                let shift = (f * 32) % width
                for y in 0..<height {
                    let row = yBase + y * yStride
                    let band = ((y / 90) + f) & 7
                    let baseVal = UInt8(32 + band * 24)
                    memset(row, Int32(baseVal), width)
                    // Moving bright bar across X to produce realistic motion vectors
                    let barX = (shift + (y / 4)) % (width - 128)
                    memset(row + barX, 220, 128)
                }
            }
            if let uvBase = CVPixelBufferGetBaseAddressOfPlane(pb, 1)?.assumingMemoryBound(to: UInt8.self) {
                let uvStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1)
                let uvH = height / 2
                let cb = UInt8(96 + ((f * 5) % 64))
                let cr = UInt8(160 - ((f * 5) % 64))
                for y in 0..<uvH {
                    let row = uvBase + y * uvStride
                    var x = 0
                    while x + 1 < width {
                        row[x] = cb
                        row[x + 1] = cr
                        x += 2
                    }
                }
            }

            CVPixelBufferUnlockBaseAddress(pb, [])
            result.append(pb)
        }
        return result
    }

    private final class EncodedCollector {
        let lock = NSLock()
        var samples: [CMSampleBuffer] = []
        var totalBytes: Int = 0
    }

    private final class DecodedCollector {
        let lock = NSLock()
        var count: Int = 0
        var sampledFrames: [Int: Data] = [:] // frameIndex -> downsampled Y samples
    }

    private static func sampleLumaGrid(_ pb: CVPixelBuffer, width: Int, height: Int) -> Data {
        CVPixelBufferLockBaseAddress(pb, .readOnly)
        defer { CVPixelBufferUnlockBaseAddress(pb, .readOnly) }
        var out = Data(count: 16 * 16)
        guard let yBase = CVPixelBufferGetBaseAddressOfPlane(pb, 0)?.assumingMemoryBound(to: UInt8.self) else {
            return out
        }
        let yStride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0)
        for gy in 0..<16 {
            let y = (gy * height) / 16 + height / 32
            for gx in 0..<16 {
                let x = (gx * width) / 16 + width / 32
                out[gy * 16 + gx] = yBase[y * yStride + x]
            }
        }
        return out
    }

    private static func copyVTBoolProperty(_ session: VTSession, key: CFString) -> Bool? {
        var rawPtr: UnsafeMutableRawPointer? = nil
        let st = VTSessionCopyProperty(session, key: key, allocator: kCFAllocatorDefault, valueOut: &rawPtr)
        guard st == noErr, let p = rawPtr else { return nil }
        let cf = Unmanaged<CFTypeRef>.fromOpaque(p).takeRetainedValue()
        if CFGetTypeID(cf) == CFBooleanGetTypeID() {
            return CFBooleanGetValue((cf as! CFBoolean))
        }
        return nil
    }

    private static func runCodecBench(
        id: String,
        name: String,
        codec: CMVideoCodecType,
        frames: [CVPixelBuffer],
        width: Int,
        height: Int,
        refFps: Double
    ) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()

        // 1. Setup VTCompressionSession
        let encSpec: [CFString: Any] = [
            kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: true
        ]
        var encSessionOpt: VTCompressionSession?
        let encCollector = EncodedCollector()

        let createEncStatus = VTCompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            width: Int32(width),
            height: Int32(height),
            codecType: codec,
            encoderSpecification: encSpec as CFDictionary,
            imageBufferAttributes: nil,
            compressedDataAllocator: nil,
            outputCallback: nil,
            refcon: nil,
            compressionSessionOut: &encSessionOpt
        )

        guard createEncStatus == noErr, let encSession = encSessionOpt else {
            return BenchmarkItemResult(
                id: id,
                name: name,
                category: .media,
                status: .fail,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "VTCompressionSessionCreate failed (status=\(createEncStatus))"
            )
        }
        defer { VTCompressionSessionInvalidate(encSession) }

        VTSessionSetProperty(encSession, key: kVTCompressionPropertyKey_RealTime, value: kCFBooleanFalse)
        VTSessionSetProperty(encSession, key: kVTCompressionPropertyKey_AllowFrameReordering, value: kCFBooleanFalse)
        VTSessionSetProperty(encSession, key: kVTCompressionPropertyKey_MaxKeyFrameInterval, value: NSNumber(value: 30))
        VTSessionSetProperty(encSession, key: kVTCompressionPropertyKey_AverageBitRate, value: NSNumber(value: 25_000_000))
        VTCompressionSessionPrepareToEncodeFrames(encSession)

        // Check HW acceleration property on encoder
        var encHwReported = copyVTBoolProperty(encSession, key: kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)

        // Encode all frames
        let encCpuStart = SystemProbe.currentProcessCPUTimeSeconds()
        let encStart = CFAbsoluteTimeGetCurrent()
        for (idx, pb) in frames.enumerated() {
            let pts = CMTime(value: CMTimeValue(idx), timescale: 30)
            let dur = CMTime(value: 1, timescale: 30)
            VTCompressionSessionEncodeFrame(encSession, imageBuffer: pb, presentationTimeStamp: pts, duration: dur, frameProperties: nil, infoFlagsOut: nil) { status, _, sampleBuf in
                guard status == noErr, let sb = sampleBuf else { return }
                let len = CMSampleBufferGetTotalSampleSize(sb)
                encCollector.lock.lock()
                encCollector.samples.append(sb)
                encCollector.totalBytes += len
                encCollector.lock.unlock()
            }
        }
        VTCompressionSessionCompleteFrames(encSession, untilPresentationTimeStamp: .invalid)
        let encElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - encStart)
        let encCpuUsed = max(0.0, SystemProbe.currentProcessCPUTimeSeconds() - encCpuStart)
        let encCpuPct = (encCpuUsed / encElapsed) * 100.0

        // Re-check HW encoder flag after encoding (some encoders populate it lazily)
        if encHwReported == nil {
            encHwReported = copyVTBoolProperty(encSession, key: kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)
        }

        guard !encCollector.samples.isEmpty,
              let fmtDesc = CMSampleBufferGetFormatDescription(encCollector.samples[0]) else {
            return BenchmarkItemResult(
                id: id,
                name: name,
                category: .media,
                status: .fail,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "VideoToolbox produced 0 encoded samples"
            )
        }

        // 2. Setup VTDecompressionSession
        let decSpec: [CFString: Any] = [
            kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: true
        ]
        let dstAttrs: [CFString: Any] = [
            kCVPixelBufferPixelFormatTypeKey: kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        ]
        var decSessionOpt: VTDecompressionSession?
        let decCreateStatus = VTDecompressionSessionCreate(
            allocator: kCFAllocatorDefault,
            formatDescription: fmtDesc,
            decoderSpecification: decSpec as CFDictionary,
            imageBufferAttributes: dstAttrs as CFDictionary,
            outputCallback: nil,
            decompressionSessionOut: &decSessionOpt
        )
        guard decCreateStatus == noErr, let decSession = decSessionOpt else {
            return BenchmarkItemResult(
                id: id,
                name: name,
                category: .media,
                status: .fail,
                score: 0,
                duration_s: CFAbsoluteTimeGetCurrent() - t0,
                notes: "VTDecompressionSessionCreate failed (status=\(decCreateStatus))"
            )
        }
        defer { VTDecompressionSessionInvalidate(decSession) }

        let decCollector = DecodedCollector()
        let sampleIndices: Set<Int> = [0, frames.count / 3, (frames.count * 2) / 3, frames.count - 1]

        let decCpuStart = SystemProbe.currentProcessCPUTimeSeconds()
        let decStart = CFAbsoluteTimeGetCurrent()
        for (idx, sb) in encCollector.samples.enumerated() {
            VTDecompressionSessionDecodeFrame(decSession, sampleBuffer: sb, flags: [], infoFlagsOut: nil) { status, _, imageBuf, _, _ in
                guard status == noErr, let pb = imageBuf else { return }
                let grid: Data? = sampleIndices.contains(idx) ? sampleLumaGrid(pb, width: width, height: height) : nil
                decCollector.lock.lock()
                decCollector.count += 1
                if let g = grid { decCollector.sampledFrames[idx] = g }
                decCollector.lock.unlock()
            }
        }
        VTDecompressionSessionWaitForAsynchronousFrames(decSession)
        let decElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - decStart)
        let decCpuUsed = max(0.0, SystemProbe.currentProcessCPUTimeSeconds() - decCpuStart)
        let decCpuPct = (decCpuUsed / decElapsed) * 100.0

        let decHwReported = copyVTBoolProperty(decSession, key: kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)

        // 3. Verify decoded pixel fidelity (MAE against original NV12 Y-plane samples)
        var totalMae = 0.0
        var comparedFrames = 0
        var hashInput = Data()
        for idx in sampleIndices.sorted() {
            guard idx < frames.count, let decGrid = decCollector.sampledFrames[idx] else { continue }
            let refGrid = sampleLumaGrid(frames[idx], width: width, height: height)
            var sumDiff = 0.0
            for i in 0..<min(decGrid.count, refGrid.count) {
                sumDiff += abs(Double(decGrid[i]) - Double(refGrid[i]))
            }
            totalMae += sumDiff / Double(max(1, decGrid.count))
            comparedFrames += 1
            // Quantize decoded luma to 5-bit buckets for tolerant cross-codec checksum
            for b in decGrid { hashInput.append(b >> 3) }
        }
        let avgMae = comparedFrames > 0 ? totalMae / Double(comparedFrames) : 255.0
        let imageValid = (decCollector.count >= frames.count - 2) && (avgMae < 20.0)

        // 4. Determine HW_ACCEL vs CPU_FALLBACK
        let encIsHW = encHwReported ?? (encCpuPct < 150.0)
        let decIsHW = decHwReported ?? (decCpuPct < 150.0)
        let encAccelTag = encIsHW ? "HW_ACCEL" : "CPU_FALLBACK"
        let decAccelTag = decIsHW ? "HW_ACCEL" : "CPU_FALLBACK"

        let encFps = Double(encCollector.samples.count) / encElapsed
        let decFps = Double(decCollector.count) / decElapsed
        let geoFps = ScoringEngine.geometricMean([encFps, decFps])
        let bitrateMbps = (Double(encCollector.totalBytes) * 8.0 / (Double(frames.count) / 30.0)) / 1e6

        let status: BenchmarkStatus
        if !imageValid {
            status = .fail
        } else if !encIsHW || !decIsHW {
            status = .fallback
        } else {
            status = .pass
        }

        let score = imageValid ? ScoringEngine.scoreHigherIsBetter(measured: geoFps, reference: refFps) : 0.0
        let cs = ScoringEngine.sha256Short(hashInput)

        return BenchmarkItemResult(
            id: id,
            name: name,
            category: .media,
            status: status,
            score: score,
            metrics: [
                "encode_fps": .number((encFps * 10.0).rounded() / 10.0),
                "decode_fps": .number((decFps * 10.0).rounded() / 10.0),
                "primary_value": .number((geoFps * 10.0).rounded() / 10.0),
                "primary_unit": .text("FPS"),
                "bitrate_mbps": .number((bitrateMbps * 10.0).rounded() / 10.0),
                "encode_cpu_pct": .number((encCpuPct * 10.0).rounded() / 10.0),
                "decode_cpu_pct": .number((decCpuPct * 10.0).rounded() / 10.0),
                "encoder_accel": .text(encAccelTag),
                "decoder_accel": .text(decAccelTag),
                "luma_mae": .number((avgMae * 100.0).rounded() / 100.0)
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "Enc=%.1f FPS (%@, CPU %.0f%%) | Dec=%.1f FPS (%@, CPU %.0f%%) | MAE=%.2f",
                          encFps, encAccelTag, encCpuPct, decFps, decAccelTag, decCpuPct, avgMae)
        )
    }
}
