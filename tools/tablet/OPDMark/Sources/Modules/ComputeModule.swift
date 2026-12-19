// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 2 — CPU Vector (Accelerate), Hardware Crypto (CryptoKit), Compression & SQLite OLTP.

import Foundation
import Accelerate
import CryptoKit
import Compression
import SQLite3

public enum ComputeModule {

    public static func run(tempDir: URL) -> [BenchmarkItemResult] {
        var results: [BenchmarkItemResult] = []
        results.append(runAccelerateFFT())
        results.append(runAccelerateSGEMM())
        results.append(runAccelerateVImage())
        results.append(runCryptoKitBench())
        results.append(runCompressionBench())
        results.append(runSQLiteBench(tempDir: tempDir))
        return results
    }

    // MARK: 1. Accelerate vDSP FFT (with inverse round-trip error verification)
    private static func runAccelerateFFT() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let log2n: vDSP_Length = 18 // 262,144 points
        let n = 1 << Int(log2n)
        let halfN = n / 2

        guard let setup = vDSP_create_fftsetup(log2n, FFTRadix(kFFTRadix2)) else {
            return BenchmarkItemResult(id: "compute.accelerate_fft", name: "Accelerate vDSP FFT", category: .compute, status: .fail, score: 0, duration_s: 0, notes: "vDSP_create_fftsetup failed")
        }
        defer { vDSP_destroy_fftsetup(setup) }

        var signal = [Float](repeating: 0, count: n)
        for i in 0..<n {
            let t = Float(i) / Float(n)
            signal[i] = sin(2.0 * .pi * 17.0 * t) + 0.5 * cos(2.0 * .pi * 73.0 * t) + 0.25 * sin(2.0 * .pi * 251.0 * t)
        }

        var realp = [Float](repeating: 0, count: halfN)
        var imagp = [Float](repeating: 0, count: halfN)
        var origReal = [Float](repeating: 0, count: halfN)
        var origImag = [Float](repeating: 0, count: halfN)

        for i in 0..<halfN {
            origReal[i] = signal[2 * i]
            origImag[i] = signal[2 * i + 1]
        }

        let repeats = 360
        var maxErr: Float = 0.0
        var checksumBytes = [UInt8](repeating: 0, count: 64)

        let benchStart = CFAbsoluteTimeGetCurrent()
        realp.withUnsafeMutableBufferPointer { rp in
            imagp.withUnsafeMutableBufferPointer { ip in
                var split = DSPSplitComplex(realp: rp.baseAddress!, imagp: ip.baseAddress!)
                for r in 0..<repeats {
                    memcpy(rp.baseAddress!, origReal, halfN * MemoryLayout<Float>.size)
                    memcpy(ip.baseAddress!, origImag, halfN * MemoryLayout<Float>.size)
                    vDSP_fft_zrip(setup, &split, 1, log2n, FFTDirection(kFFTDirection_Forward))
                    if r == 0 {
                        for k in 0..<64 {
                            let mag = hypot(rp[k * 37], ip[k * 37])
                            checksumBytes[k] = UInt8(clamping: Int(mag.rounded()) & 0xff)
                        }
                    }
                    vDSP_fft_zrip(setup, &split, 1, log2n, FFTDirection(kFFTDirection_Inverse))
                }
            }
        }
        let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - benchStart)

        // Verify round-trip accuracy (vDSP forward+inverse scales by 2*N)
        let scale = 1.0 / Float(2 * n)
        for i in stride(from: 0, to: halfN, by: 16) {
            let errR = abs(realp[i] * scale - origReal[i])
            let errI = abs(imagp[i] * scale - origImag[i])
            maxErr = max(maxErr, max(errR, errI))
        }

        // Real FFT FLOPs ≈ 2.5 * N * log2(N) per transform; 2 transforms per repeat
        let totalFlops = Double(repeats) * 2.0 * 2.5 * Double(n) * Double(log2n)
        let gflops = (totalFlops / elapsed) / 1e9
        let pass = maxErr < 1e-3
        let score = pass ? ScoringEngine.scoreHigherIsBetter(measured: gflops, reference: 19.0) : 0.0
        let cs = checksumBytes.withUnsafeBytes { ScoringEngine.fnv1a64Hex($0) }

        return BenchmarkItemResult(
            id: "compute.accelerate_fft",
            name: "Accelerate vDSP Real FFT (256K)",
            category: .compute,
            status: pass ? .pass : .fail,
            score: score,
            metrics: [
                "gflops": .number(gflops),
                "primary_value": .number(gflops),
                "primary_unit": .text("GFLOPS"),
                "roundtrip_max_err": .number(Double(maxErr))
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%.2f GFLOPS, round-trip maxErr=%.2e", gflops, maxErr)
        )
    }

    // MARK: 2. Accelerate cblas_sgemm (with scalar dot-product verification)
    private static func runAccelerateSGEMM() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let n = 1024
        var a = [Float](repeating: 0, count: n * n)
        var b = [Float](repeating: 0, count: n * n)
        var c = [Float](repeating: 0, count: n * n)

        for i in 0..<(n * n) {
            a[i] = Float((i * 17 + 3) & 255) * (1.0 / 256.0) - 0.5
            b[i] = Float((i * 31 + 7) & 255) * (1.0 / 256.0) - 0.5
        }

        // Warmup
        cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, Int32(n), Int32(n), Int32(n), 1.0, a, Int32(n), b, Int32(n), 0.0, &c, Int32(n))

        let repeats = 240
        let benchStart = CFAbsoluteTimeGetCurrent()
        for _ in 0..<repeats {
            cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans, Int32(n), Int32(n), Int32(n), 1.0, a, Int32(n), b, Int32(n), 0.0, &c, Int32(n))
        }
        let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - benchStart)

        // Verify 16 sampled output elements against scalar FP64 reference
        var maxAbsErr: Double = 0.0
        var qBytes = [UInt8](repeating: 0, count: 64)
        for idx in 0..<16 {
            let row = (idx * 61) % n
            let col = (idx * 97 + 13) % n
            var ref: Double = 0.0
            for k in 0..<n {
                ref += Double(a[row * n + k]) * Double(b[k * n + col])
            }
            let got = Double(c[row * n + col])
            maxAbsErr = max(maxAbsErr, abs(got - ref))
            let q = Int((got * 10.0).rounded())
            qBytes[idx * 4 + 0] = UInt8(truncatingIfNeeded: q)
            qBytes[idx * 4 + 1] = UInt8(truncatingIfNeeded: q >> 8)
            qBytes[idx * 4 + 2] = UInt8(truncatingIfNeeded: q >> 16)
            qBytes[idx * 4 + 3] = UInt8(truncatingIfNeeded: q >> 24)
        }

        let totalFlops = Double(repeats) * 2.0 * Double(n) * Double(n) * Double(n)
        let gflops = (totalFlops / elapsed) / 1e9
        let pass = maxAbsErr < 1e-2
        let score = pass ? ScoringEngine.scoreHigherIsBetter(measured: gflops, reference: 1200.0) : 0.0
        let cs = qBytes.withUnsafeBytes { ScoringEngine.fnv1a64Hex($0) }

        return BenchmarkItemResult(
            id: "compute.accelerate_sgemm",
            name: "Accelerate cblas_sgemm (1024x1024)",
            category: .compute,
            status: pass ? .pass : .fail,
            score: score,
            metrics: [
                "gflops": .number(gflops),
                "primary_value": .number(gflops),
                "primary_unit": .text("GFLOPS"),
                "max_abs_err": .number(maxAbsErr)
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%.1f GFLOPS, scalar verification maxErr=%.2e", gflops, maxAbsErr)
        )
    }

    // MARK: 3. Accelerate vImage 4K Scale
    private static func runAccelerateVImage() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let srcW = 3840, srcH = 2160
        let dstW = 1920, dstH = 1080
        var srcBuf = [UInt8](repeating: 0, count: srcW * srcH * 4)
        var dstBuf = [UInt8](repeating: 0, count: dstW * dstH * 4)

        for y in 0..<srcH {
            let rowOff = y * srcW * 4
            let gy = UInt8((y * 255) / srcH)
            for x in 0..<srcW {
                let off = rowOff + x * 4
                srcBuf[off + 0] = 255
                srcBuf[off + 1] = UInt8((x * 255) / srcW)
                srcBuf[off + 2] = gy
                srcBuf[off + 3] = UInt8(((x ^ y) & 0xff))
            }
        }

        let repeats = 60
        var errCode: vImage_Error = kvImageNoError
        let benchStart = CFAbsoluteTimeGetCurrent()
        srcBuf.withUnsafeMutableBytes { sPtr in
            dstBuf.withUnsafeMutableBytes { dPtr in
                var srcImg = vImage_Buffer(data: sPtr.baseAddress!, height: vImagePixelCount(srcH), width: vImagePixelCount(srcW), rowBytes: srcW * 4)
                var dstImg = vImage_Buffer(data: dPtr.baseAddress!, height: vImagePixelCount(dstH), width: vImagePixelCount(dstW), rowBytes: dstW * 4)
                for _ in 0..<repeats {
                    errCode = vImageScale_ARGB8888(&srcImg, &dstImg, nil, vImage_Flags(kvImageHighQualityResampling))
                }
            }
        }
        let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - benchStart)

        // Verify gradient sanity at center pixel
        let cOff = ((dstH / 2) * dstW + (dstW / 2)) * 4
        let rMid = Int(dstBuf[cOff + 1])
        let gMid = Int(dstBuf[cOff + 2])
        let validGradient = (errCode == kvImageNoError) && abs(rMid - 127) <= 6 && abs(gMid - 127) <= 6

        let mpixPerSec = (Double(repeats) * Double(srcW * srcH) / elapsed) / 1e6
        let score = validGradient ? ScoringEngine.scoreHigherIsBetter(measured: mpixPerSec, reference: 600.0) : 0.0
        let cs = ScoringEngine.sha256Short(Data(dstBuf))

        return BenchmarkItemResult(
            id: "compute.accelerate_vimage",
            name: "Accelerate vImage 4K->1080p Lanczos",
            category: .compute,
            status: validGradient ? .pass : .fail,
            score: score,
            metrics: [
                "mpix_per_sec": .number(mpixPerSec),
                "primary_value": .number(mpixPerSec),
                "primary_unit": .text("MPix/s"),
                "center_r": .number(Double(rMid)),
                "center_g": .number(Double(gMid))
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%.1f MPix/s (center RGB=%d,%d)", mpixPerSec, rMid, gMid)
        )
    }

    // MARK: 4. CryptoKit AES-256-GCM & SHA-256 (with NIST/FIPS standard vector checks)
    private static func runCryptoKitBench() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()

        // Standard NIST vector 1: SHA-256("abc")
        let shaAbc = ScoringEngine.sha256Hex(Data("abc".utf8))
        let expectedAbc = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        guard shaAbc == expectedAbc else {
            return BenchmarkItemResult(id: "compute.cryptokit_aes_sha", name: "CryptoKit AES-GCM & SHA-256", category: .compute, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "SHA-256 NIST vector mismatch")
        }

        // Standard NIST AES-256-GCM roundtrip check (all-zero key/nonce/plaintext -> known tag)
        let zeroKey = SymmetricKey(data: Data(repeating: 0, count: 32))
        let zeroNonce = try! AES.GCM.Nonce(data: Data(repeating: 0, count: 12))
        let zeroBox = try! AES.GCM.seal(Data(repeating: 0, count: 16), using: zeroKey, nonce: zeroNonce)
        let expectedZeroCt = "cea7403d4d606b6e074ec5d3baf39d18"
        let gotZeroCt = zeroBox.ciphertext.map { String(format: "%02x", $0) }.joined()
        guard gotZeroCt == expectedZeroCt else {
            return BenchmarkItemResult(id: "compute.cryptokit_aes_sha", name: "CryptoKit AES-GCM & SHA-256", category: .compute, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "AES-256-GCM NIST vector mismatch: got \(gotZeroCt)")
        }

        // Throughput benchmark on deterministic 16 MiB buffer
        let bufSize = 16 * 1024 * 1024
        var plain = Data(count: bufSize)
        plain.withUnsafeMutableBytes { ptr in
            let p = ptr.bindMemory(to: UInt64.self)
            var state: UInt64 = 0x517cc1b727220a95
            for i in 0..<p.count {
                state = state &* 6364136223846793005 &+ 1442695040888963407
                p[i] = state
            }
        }

        // SHA-256 throughput (80 x 16 MiB = 1280 MiB)
        let shaIters = 80
        var lastDigestHex = ""
        let shaStart = CFAbsoluteTimeGetCurrent()
        for _ in 0..<shaIters {
            let d = SHA256.hash(data: plain)
            lastDigestHex = d.map { String(format: "%02x", $0) }.joined()
        }
        let shaElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - shaStart)
        let shaGbps = (Double(shaIters * bufSize) / shaElapsed) / 1e9

        // AES-256-GCM seal + open throughput (12 x 16 MiB = 192 MiB each way = 384 MiB processed)
        let key = SymmetricKey(data: Data((0..<32).map { UInt8($0 &* 7) }))
        let aesIters = 40
        var aesVerified = true
        let aesStart = CFAbsoluteTimeGetCurrent()
        for i in 0..<aesIters {
            var nonceBytes = [UInt8](repeating: 0, count: 12)
            nonceBytes[11] = UInt8(i & 0xff)
            let nonce = try! AES.GCM.Nonce(data: nonceBytes)
            let sealed = try! AES.GCM.seal(plain, using: key, nonce: nonce)
            let opened = try! AES.GCM.open(sealed, using: key)
            if opened.count != plain.count || opened[0] != plain[0] || opened[bufSize - 1] != plain[bufSize - 1] {
                aesVerified = false
            }
        }
        let aesElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - aesStart)
        let aesGbps = (Double(aesIters * bufSize * 2) / aesElapsed) / 1e9

        let combinedGbps = (aesGbps + shaGbps) * 0.5
        let score = aesVerified ? ScoringEngine.scoreHigherIsBetter(measured: combinedGbps, reference: 3.8) : 0.0

        return BenchmarkItemResult(
            id: "compute.cryptokit_aes_sha",
            name: "CryptoKit AES-256-GCM & SHA-256",
            category: .compute,
            status: aesVerified ? .pass : .fail,
            score: score,
            metrics: [
                "aes_gcm_gbps": .number(aesGbps),
                "sha256_gbps": .number(shaGbps),
                "primary_value": .number(combinedGbps),
                "primary_unit": .text("GB/s"),
                "nist_vectors_ok": .bool(true)
            ],
            checksum: String(lastDigestHex.prefix(16)),
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "AES-GCM=%.2f GB/s, SHA-256=%.2f GB/s (NIST vectors PASS)", aesGbps, shaGbps)
        )
    }

    // MARK: 5. Compression Framework (LZFSE / LZ4 / ZLIB multi-threaded)
    private static func runCompressionBench() -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        // Build deterministic 16 MiB compressible payload (JSON/log/code-like structured text)
        let chunkCount = 16
        let chunkSize = 1024 * 1024 // 1 MiB per chunk => 16 MiB total
        var chunks: [Data] = []
        chunks.reserveCapacity(chunkCount)
        let template = "{\"device\":\"OPD2515\",\"soc\":\"SM8845\",\"gpu\":\"Adreno829\",\"fps\":120.0,\"temp_c\":38.5,\"smmu_err\":0,\"payload\":\"0123456789abcdef\"}\n"
        let templateBytes = Array(template.utf8)

        for c in 0..<chunkCount {
            var buf = [UInt8](repeating: 0, count: chunkSize)
            var idx = 0
            var lineNo = c * 10000
            while idx < chunkSize {
                let copyLen = min(templateBytes.count, chunkSize - idx)
                for j in 0..<copyLen {
                    buf[idx + j] = templateBytes[j]
                }
                if copyLen > 12 {
                    buf[idx + 10] = UInt8(48 + (lineNo % 10))
                    buf[idx + 11] = UInt8(48 + ((lineNo / 10) % 10))
                }
                idx += copyLen
                lineNo += 1
            }
            chunks.append(Data(buf))
        }

        let origDigest = ScoringEngine.sha256Short(chunks[0])

        func benchAlgo(_ algo: compression_algorithm) -> (mbps: Double, ratio: Double, ok: Bool) {
            let group = DispatchGroup()
            let lock = NSLock()
            var totalCompressed = 0
            var allOk = true

            let s = CFAbsoluteTimeGetCurrent()
            for c in 0..<chunkCount {
                group.enter()
                DispatchQueue.global(qos: .userInitiated).async {
                    let src = chunks[c]
                    let dstCap = src.count + 65536
                    var comp = [UInt8](repeating: 0, count: dstCap)
                    var decomp = [UInt8](repeating: 0, count: src.count)
                    let compSize: Int = src.withUnsafeBytes { sPtr in
                        compression_encode_buffer(&comp, dstCap, sPtr.bindMemory(to: UInt8.self).baseAddress!, src.count, nil, algo)
                    }
                    let decompSize: Int = compression_decode_buffer(&decomp, src.count, comp, compSize, nil, algo)
                    let match = (compSize > 0) && (decompSize == src.count) && (Data(decomp) == src)
                    lock.lock()
                    totalCompressed += compSize
                    if !match { allOk = false }
                    lock.unlock()
                    group.leave()
                }
            }
            group.wait()
            let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - s)
            let totalMB = Double(chunkCount * chunkSize * 2) / (1024.0 * 1024.0) // encode + decode
            let ratio = Double(chunkCount * chunkSize) / max(1.0, Double(totalCompressed))
            return (totalMB / elapsed, ratio, allOk)
        }

        let lzfse = benchAlgo(COMPRESSION_LZFSE)
        let lz4 = benchAlgo(COMPRESSION_LZ4)
        let zlib = benchAlgo(COMPRESSION_ZLIB)
        let ok = lzfse.ok && lz4.ok && zlib.ok
        let geoMbps = ScoringEngine.geometricMean([lzfse.mbps, lz4.mbps, zlib.mbps])
        let score = ok ? ScoringEngine.scoreHigherIsBetter(measured: geoMbps, reference: 4200.0) : 0.0

        return BenchmarkItemResult(
            id: "compute.compression_mt",
            name: "Compression MT (LZFSE / LZ4 / ZLIB)",
            category: .compute,
            status: ok ? .pass : .fail,
            score: score,
            metrics: [
                "lzfse_mbps": .number(lzfse.mbps),
                "lz4_mbps": .number(lz4.mbps),
                "zlib_mbps": .number(zlib.mbps),
                "primary_value": .number(geoMbps),
                "primary_unit": .text("MB/s")
            ],
            checksum: origDigest,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "LZFSE=%.0f, LZ4=%.0f, ZLIB=%.0f MB/s (lossless=%@)", lzfse.mbps, lz4.mbps, zlib.mbps, ok ? "PASS" : "FAIL")
        )
    }

    // MARK: 6. SQLite Concurrent WAL Transactions
    private static func runSQLiteBench(tempDir: URL) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        let dbURL = tempDir.appendingPathComponent("opdmark_oltp.sqlite")
        defer {
            try? FileManager.default.removeItem(at: dbURL)
            try? FileManager.default.removeItem(at: URL(fileURLWithPath: dbURL.path + "-wal"))
            try? FileManager.default.removeItem(at: URL(fileURLWithPath: dbURL.path + "-shm"))
        }

        var db: OpaquePointer?
        guard sqlite3_open(dbURL.path, &db) == SQLITE_OK, let handle = db else {
            return BenchmarkItemResult(id: "compute.sqlite_oltp", name: "SQLite Concurrent OLTP", category: .compute, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "sqlite3_open failed")
        }
        defer { sqlite3_close(handle) }

        let initSQL = """
        PRAGMA journal_mode=WAL;
        PRAGMA synchronous=NORMAL;
        CREATE TABLE items (id INTEGER PRIMARY KEY, cat INTEGER, val INTEGER, tag TEXT);
        CREATE INDEX idx_cat ON items(cat);
        """
        guard sqlite3_exec(handle, initSQL, nil, nil, nil) == SQLITE_OK else {
            return BenchmarkItemResult(id: "compute.sqlite_oltp", name: "SQLite Concurrent OLTP", category: .compute, status: .fail, score: 0, duration_s: CFAbsoluteTimeGetCurrent() - t0, notes: "Schema creation failed")
        }

        let totalRows = 25000
        let txBatch = 100
        let benchStart = CFAbsoluteTimeGetCurrent()

        var stmt: OpaquePointer?
        sqlite3_prepare_v2(handle, "INSERT INTO items(id, cat, val, tag) VALUES(?1, ?2, ?3, ?4);", -1, &stmt, nil)
        for batchStart in stride(from: 0, to: totalRows, by: txBatch) {
            sqlite3_exec(handle, "BEGIN IMMEDIATE;", nil, nil, nil)
            for i in batchStart..<min(totalRows, batchStart + txBatch) {
                sqlite3_reset(stmt)
                sqlite3_bind_int64(stmt, 1, Int64(i))
                sqlite3_bind_int64(stmt, 2, Int64(i % 64))
                sqlite3_bind_int64(stmt, 3, Int64((i * 17 + 5) % 10000))
                sqlite3_bind_text(stmt, 4, "opd_item", -1, nil)
                sqlite3_step(stmt)
            }
            sqlite3_exec(handle, "COMMIT;", nil, nil, nil)
        }
        sqlite3_finalize(stmt)

        // Concurrent WAL read workers (4 threads x 2500 indexed queries)
        let readerThreads = 4
        let queriesPerThread = 2500
        let group = DispatchGroup()
        let lock = NSLock()
        var aggregateSum: Int64 = 0
        var readOk = true

        for t in 0..<readerThreads {
            group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                var rdb: OpaquePointer?
                guard sqlite3_open_v2(dbURL.path, &rdb, SQLITE_OPEN_READONLY, nil) == SQLITE_OK, let rh = rdb else {
                    lock.lock(); readOk = false; lock.unlock()
                    group.leave()
                    return
                }
                defer { sqlite3_close(rh) }
                var qStmt: OpaquePointer?
                sqlite3_prepare_v2(rh, "SELECT SUM(val) FROM items WHERE cat = ?1;", -1, &qStmt, nil)
                var localSum: Int64 = 0
                for q in 0..<queriesPerThread {
                    sqlite3_reset(qStmt)
                    sqlite3_bind_int64(qStmt, 1, Int64((t * 13 + q) % 64))
                    if sqlite3_step(qStmt) == SQLITE_ROW {
                        localSum &+= sqlite3_column_int64(qStmt, 0)
                    }
                }
                sqlite3_finalize(qStmt)
                lock.lock()
                aggregateSum &+= localSum
                lock.unlock()
                group.leave()
            }
        }
        group.wait()
        let elapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - benchStart)

        let totalOps = Double(totalRows + readerThreads * queriesPerThread)
        let opsPerSec = totalOps / elapsed
        let score = readOk ? ScoringEngine.scoreHigherIsBetter(measured: opsPerSec, reference: 75000.0) : 0.0
        let cs = String(format: "%016llx", UInt64(bitPattern: aggregateSum))

        return BenchmarkItemResult(
            id: "compute.sqlite_oltp",
            name: "SQLite WAL Concurrent OLTP",
            category: .compute,
            status: readOk ? .pass : .fail,
            score: score,
            metrics: [
                "ops_per_sec": .number(opsPerSec),
                "primary_value": .number(opsPerSec),
                "primary_unit": .text("ops/s"),
                "rows_inserted": .number(Double(totalRows)),
                "concurrent_queries": .number(Double(readerThreads * queriesPerThread))
            ],
            checksum: cs,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "%.0f ops/s (%d inserts + %d concurrent queries)", opsPerSec, totalRows, readerThreads * queriesPerThread)
        )
    }
}
