// SPDX-License-Identifier: BSD-2-Clause-Patent
// System integration, leased p17 FAT32 mount/fsck, GitHub Releases downloader,
// local .opdpkg / boot.img.zst importer, atomic companion installer, and
// root LaunchDaemon (`opd-updaterd`) Unix Socket server for OPD2515.

import CryptoKit
import Darwin
import Foundation
import IOKit
import Security

public enum OPDUpdaterSysError: Error, LocalizedError {
    case commandFailed(String, Int32, String)
    case espDeviceNotFound
    case leaseFailed(String)
    case fsckFailed(String)
    case signatureInvalid(String)
    case hashMismatch(String, expected: String, actual: String)
    case blocked([OPDGateBlocker])
    case invalidPackage(String)
    case rootRequired(String)
    case codeSignFailed(String)
    case networkFailed(String)
    case stateInvalid(String)

    public var errorDescription: String? {
        switch self {
        case .commandFailed(let cmd, let rc, let out): return "\(cmd) exited \(rc): \(out)"
        case .espDeviceNotFound: return "Opd2515EspBlockDevice not found in IORegistry"
        case .leaseFailed(let msg): return "ESP RW lease failed: \(msg)"
        case .fsckFailed(let msg): return "fsck_msdos -n failed: \(msg)"
        case .signatureInvalid(let msg): return "Ed25519 signature verification failed: \(msg)"
        case .hashMismatch(let f, let exp, let act): return "SHA-256 mismatch for \(f): expected \(exp.prefix(16)) got \(act.prefix(16))"
        case .blocked(let list): return list.map { "[\($0.code.rawValue)] \($0.title): \($0.detail)" }.joined(separator: "; ")
        case .invalidPackage(let msg): return "Invalid OTA package: \(msg)"
        case .rootRequired(let msg): return "Root privilege or opd-updaterd required: \(msg)"
        case .codeSignFailed(let msg): return "Companion code-signature check failed: \(msg)"
        case .networkFailed(let msg): return "GitHub Releases request failed: \(msg)"
        case .stateInvalid(let msg): return msg
        }
    }
}

// MARK: - Subprocess & Sysctl Helpers

public enum OPDProcessRunner {
    public struct Output {
        public let exitCode: Int32
        public let stdout: String
        public let stderr: String
    }

    public static func run(_ executable: String, _ args: [String], env: [String: String]? = nil) throws -> Output {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: executable)
        proc.arguments = args
        if let env {
            var merged = ProcessInfo.processInfo.environment
            for (k, v) in env { merged[k] = v }
            proc.environment = merged
        }
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe
        try proc.run()
        let outData = outPipe.fileHandleForReading.readDataToEndOfFile()
        let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
        proc.waitUntilExit()
        return Output(
            exitCode: proc.terminationStatus,
            stdout: String(data: outData, encoding: .utf8) ?? "",
            stderr: String(data: errData, encoding: .utf8) ?? ""
        )
    }

    public static func check(_ executable: String, _ args: [String]) throws -> String {
        let res = try run(executable, args)
        if res.exitCode != 0 {
            throw OPDUpdaterSysError.commandFailed(
                ([executable] + args).joined(separator: " "),
                res.exitCode,
                (res.stderr + " " + res.stdout).trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
        return res.stdout
    }
}

public enum OPDSystemProbe {
    public static var supportDirURL: URL {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_SUPPORT_DIR"], !ov.isEmpty {
            return URL(fileURLWithPath: ov)
        }
        return URL(fileURLWithPath: OPDUpdaterConstants.supportDir)
    }

    public static var publicKeyHex: String {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_PUBKEY_HEX"], ov.count == 64 {
            return ov
        }
        return OPDUpdaterConstants.defaultPublicKeyHex
    }

    public static func readSysctlString(_ name: String) -> String? {
        var size: Int = 0
        if sysctlbyname(name, nil, &size, nil, 0) != 0 || size == 0 { return nil }
        var buf = [CChar](repeating: 0, count: size + 1)
        var got = size
        if sysctlbyname(name, &buf, &got, nil, 0) != 0 { return nil }
        return String(cString: buf)
    }

    public static func readSysctlInt(_ name: String) -> Int32? {
        var val: Int32 = 0
        var sz = MemoryLayout<Int32>.size
        if sysctlbyname(name, &val, &sz, nil, 0) != 0 { return nil }
        return val
    }

    public static func writeSysctlInt(_ name: String, value: Int32) -> Int32 {
        var v = value
        if sysctlbyname(name, nil, nil, &v, MemoryLayout<Int32>.size) != 0 {
            return errno
        }
        return 0
    }

    public static func readBuildInfo() -> OPDBuildInfo {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_BUILD_INFO"], !mock.isEmpty {
            return OPDBuildInfo.parse(mock)
        }
        if let raw = readSysctlString("kern.opd2515.build_info") {
            return OPDBuildInfo.parse(raw)
        }
        return OPDBuildInfo()
    }

    public static func readBootGuardInfo() -> OPDBootGuardInfo {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_BOOT_GUARD"], !mock.isEmpty {
            return OPDBootGuardInfo.parse(mock)
        }
        if let raw = readSysctlString("kern.opd2515.boot_guard") {
            return OPDBootGuardInfo.parse(raw)
        }
        return OPDBootGuardInfo()
    }

    public static func readEfiVersion(bootGuard: OPDBootGuardInfo) -> String {
        if let mock = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_EFI_VERSION"], !mock.isEmpty {
            return mock
        }
        let verFile = supportDirURL.appendingPathComponent(OPDUpdaterConstants.efiVersionFileName)
        if let txt = try? String(contentsOf: verFile, encoding: .utf8) {
            let trimmed = txt.trimmingCharacters(in: .whitespacesAndNewlines)
            if !trimmed.isEmpty { return trimmed }
        }
        if bootGuard.sdamOk {
            return "0x3d,0x3e-74ed59f"
        }
        return ""
    }

    /// Walks IORegistry for `Opd2515EspBlockDevice` -> child `IOMedia` -> `BSD Name`.
    /// Never guesses disk numbers.
    public static func findEspBsdDevice() -> String? {
        if let mockImg = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_IMG"], !mockImg.isEmpty {
            return "mock-img:\(mockImg)"
        }
        if let mockDir = ProcessInfo.processInfo.environment["OPD_OTA_MOCK_ESP_DIR"], !mockDir.isEmpty {
            return "mock-dir:\(mockDir)"
        }
        guard let matching = IOServiceMatching("Opd2515EspBlockDevice") else { return nil }
        let service = IOServiceGetMatchingService(kIOMainPortDefault, matching)
        guard service != 0 else { return nil }
        defer { IOObjectRelease(service) }

        var iter: io_iterator_t = 0
        guard IORegistryEntryCreateIterator(service, kIOServicePlane, IOOptionBits(kIORegistryIterateRecursively), &iter) == KERN_SUCCESS else {
            return nil
        }
        defer { IOObjectRelease(iter) }

        while true {
            let child = IOIteratorNext(iter)
            if child == 0 { break }
            defer { IOObjectRelease(child) }
            if let prop = IORegistryEntryCreateCFProperty(child, "BSD Name" as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue() as? String,
               !prop.isEmpty {
                return "/dev/\(prop)"
            }
        }
        return nil
    }

    public static func loadState() -> OPDUpdaterPersistentState {
        let path = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName)
        guard let data = try? Data(contentsOf: path),
              let st = try? JSONDecoder().decode(OPDUpdaterPersistentState.self, from: data) else {
            return OPDUpdaterPersistentState()
        }
        return st
    }

    public static func saveState(_ state: OPDUpdaterPersistentState) throws {
        try FileManager.default.createDirectory(at: supportDirURL, withIntermediateDirectories: true)
        let enc = JSONEncoder()
        enc.outputFormatting = [.prettyPrinted, .sortedKeys]
        let data = try enc.encode(state)
        let path = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName)
        let tmp = supportDirURL.appendingPathComponent(OPDUpdaterConstants.stateFileName + ".tmp")
        try data.write(to: tmp, options: .atomic)
        _ = try FileManager.default.replaceItemAt(path, withItemAt: tmp)
    }

    public static func isoTimestampNow() -> String {
        let fmt = ISO8601DateFormatter()
        return fmt.string(from: Date())
    }
}

// MARK: - Lease-Gated p17 ESP Mount Session (Real Hardware + Mock FAT32 Image)

public final class OPDEspMountSession {
    public static func withMountedESP<T>(
        writable: Bool,
        leaseSeconds: Int32 = OPDUpdaterConstants.defaultLeaseSeconds,
        _ body: (URL) throws -> T
    ) throws -> T {
        guard let dev = OPDSystemProbe.findEspBsdDevice() else {
            throw OPDUpdaterSysError.espDeviceNotFound
        }

        // Mock directory mode (for fast unit tests)
        if dev.hasPrefix("mock-dir:") {
            let dir = URL(fileURLWithPath: String(dev.dropFirst("mock-dir:".count)))
            return try body(dir)
        }

        // Mock real FAT32 disk image mode (Host Gate C closed-loop test via hdiutil + fsck_msdos -n)
        if dev.hasPrefix("mock-img:") {
            let imgPath = String(dev.dropFirst("mock-img:".count))
            let tmpMnt = FileManager.default.temporaryDirectory
                .appendingPathComponent("opd-esp-mock-\(UUID().uuidString)")
            try FileManager.default.createDirectory(at: tmpMnt, withIntermediateDirectories: true)
            defer { try? FileManager.default.removeItem(at: tmpMnt) }

            var attachArgs = ["attach", "-nobrowse", "-noverify", "-mountpoint", tmpMnt.path, imgPath]
            if !writable { attachArgs.insert("-readonly", at: 1) }
            let attachOut = try OPDProcessRunner.check("/usr/bin/hdiutil", attachArgs)
            let bsdDev = attachOut.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
            guard bsdDev.hasPrefix("/dev/disk") else {
                throw OPDUpdaterSysError.commandFailed("hdiutil attach", 1, attachOut)
            }

            var bodyErr: Error? = nil
            var result: T? = nil
            do {
                result = try body(tmpMnt)
            } catch {
                bodyErr = error
            }
            sync()
            _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", bsdDev])

            if writable {
                let verifyAttach = try OPDProcessRunner.check("/usr/bin/hdiutil", ["attach", "-nomount", "-noverify", imgPath])
                let vDev = verifyAttach.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
                defer { if vDev.hasPrefix("/dev/disk") { _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", vDev]) } }
                let rawDev = vDev.replacingOccurrences(of: "/dev/disk", with: "/dev/rdisk")
                let fsck = try OPDProcessRunner.run("/sbin/fsck_msdos", ["-n", rawDev])
                if fsck.exitCode != 0 {
                    throw OPDUpdaterSysError.fsckFailed(fsck.stdout + " " + fsck.stderr)
                }
            }
            if let e = bodyErr { throw e }
            return result!
        }

        // Physical OPD2515 p17 unixnu_esp (`Opd2515EspBlockDevice`)
        if writable && geteuid() != 0 {
            throw OPDUpdaterSysError.rootRequired("Writing p17 unixnu_esp requires root esp_rw_lease")
        }

        // Check if macOS fskit / DiskArbitration already mounted `dev` (e.g. /Volumes/UNIXNU_ESP).
        let existingMount: String? = {
            guard let mOut = try? OPDProcessRunner.check("/sbin/mount", []) else { return nil }
            for line in mOut.split(whereSeparator: \.isNewline) {
                let s = String(line)
                if s.hasPrefix(dev + " on "), let paren = s.range(of: " (") {
                    let start = s.index(s.startIndex, offsetBy: (dev + " on ").count)
                    if start < paren.lowerBound {
                        return String(s[start..<paren.lowerBound])
                    }
                }
            }
            return nil
        }()

        if !writable, let mntPath = existingMount {
            return try body(URL(fileURLWithPath: mntPath))
        }
        if writable && existingMount != nil {
            _ = try? OPDProcessRunner.run("/usr/sbin/diskutil", ["unmount", "force", dev])
        }

        let tmpMnt = URL(fileURLWithPath: "/private/tmp/opd-esp-\(getpid())-\(UUID().uuidString.prefix(8))")
        try FileManager.default.createDirectory(at: tmpMnt, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpMnt) }

        var leaseArmed = false
        if writable {
            let sec = min(max(leaseSeconds, 1), OPDUpdaterConstants.maxLeaseSeconds)
            let rc = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: sec)
            if rc != 0 {
                throw OPDUpdaterSysError.leaseFailed("sysctl kern.opd2515.esp_rw_lease=\(sec) errno=\(rc)")
            }
            leaseArmed = true
            usleep(350_000) // Allow kIOMessageMediaParametersHaveChanged to propagate Writable=Yes to IOMedia
        }

        defer {
            if leaseArmed {
                _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: 0)
            }
        }

        // macOS 27.3+ mounts FAT32 via FSKit (`diskutil mount`) because legacy msdosfs.kext is codeless.
        var mountArgs = ["mount"]
        if !writable { mountArgs.append("readOnly") }
        mountArgs += ["-mountOptions", "nobrowse", "-mountPoint", tmpMnt.path, dev]
        _ = try OPDProcessRunner.check("/usr/sbin/diskutil", mountArgs)

        var bodyErr: Error? = nil
        var result: T? = nil
        do {
            result = try body(tmpMnt)
        } catch {
            bodyErr = error
        }

        sync()
        var umountErr: Error? = nil
        do {
            let u1 = try OPDProcessRunner.run("/usr/sbin/diskutil", ["unmount", dev])
            if u1.exitCode != 0 {
                _ = try OPDProcessRunner.check("/usr/sbin/diskutil", ["unmount", "force", dev])
            }
        } catch {
            umountErr = error
        }

        var fsckErr: Error? = nil
        if writable && umountErr == nil {
            let rawDev = dev.replacingOccurrences(of: "/dev/disk", with: "/dev/rdisk")
            if let fsck = try? OPDProcessRunner.run("/sbin/fsck_msdos", ["-n", rawDev]), fsck.exitCode != 0 {
                fsckErr = OPDUpdaterSysError.fsckFailed(fsck.stdout + " " + fsck.stderr)
            }
        }

        // Relock immediately before returning
        if leaseArmed {
            _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.esp_rw_lease", value: 0)
            leaseArmed = false
        }

        if let e = bodyErr { throw e }
        if let e = umountErr { throw e }
        if let e = fsckErr { throw e }
        return result!
    }
}

// MARK: - GitHub Releases Client (Exclusive Online Source — Zero Mirrors)

public final class OPDGitHubReleaseClient {
    struct GHAsset: Decodable {
        let name: String
        let size: UInt64
        let browserDownloadUrl: String
        enum CodingKeys: String, CodingKey {
            case name, size
            case browserDownloadUrl = "browser_download_url"
        }
    }

    struct GHRelease: Decodable {
        let tagName: String
        let draft: Bool
        let prerelease: Bool
        let publishedAt: String?
        let body: String?
        let assets: [GHAsset]
        enum CodingKeys: String, CodingKey {
            case tagName = "tag_name"
            case draft, prerelease
            case publishedAt = "published_at"
            case body, assets
        }
    }

    public static func fetchBytesSync(url: URL, headers: [String: String] = [:]) throws -> Data {
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 30)
        req.setValue("OPD2515-Updater/\(OPDUpdaterConstants.updaterVersion)", forHTTPHeaderField: "User-Agent")
        for (k, v) in headers { req.setValue(v, forHTTPHeaderField: k) }

        let sem = DispatchSemaphore(value: 0)
        var gotData: Data?
        var gotResp: URLResponse?
        var gotErr: Error?

        URLSession.shared.dataTask(with: req) { d, r, e in
            gotData = d
            gotResp = r
            gotErr = e
            sem.signal()
        }.resume()
        sem.wait()

        if let e = gotErr { throw OPDUpdaterSysError.networkFailed(e.localizedDescription) }
        if let http = gotResp as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
            throw OPDUpdaterSysError.networkFailed("HTTP \(http.statusCode) for \(url.absoluteString)")
        }
        guard let data = gotData else {
            throw OPDUpdaterSysError.networkFailed("Empty response for \(url.absoluteString)")
        }
        return data
    }

    public static func downloadFileSync(
        url: URL,
        to destination: URL,
        expectedSize: UInt64,
        onProgress: ((UInt64, UInt64) -> Void)? = nil
    ) throws {
        var req = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: 300)
        req.setValue("OPD2515-Updater/\(OPDUpdaterConstants.updaterVersion)", forHTTPHeaderField: "User-Agent")

        let sem = DispatchSemaphore(value: 0)
        var moveErr: Error?
        var netErr: Error?

        let task = URLSession.shared.downloadTask(with: req) { tmpURL, resp, err in
            defer { sem.signal() }
            if let err { netErr = err; return }
            if let http = resp as? HTTPURLResponse, !(200...299).contains(http.statusCode) {
                netErr = OPDUpdaterSysError.networkFailed("HTTP \(http.statusCode) downloading \(url.lastPathComponent)")
                return
            }
            guard let tmpURL else {
                netErr = OPDUpdaterSysError.networkFailed("No temp file for \(url.lastPathComponent)")
                return
            }
            do {
                if FileManager.default.fileExists(atPath: destination.path) {
                    try FileManager.default.removeItem(at: destination)
                }
                try FileManager.default.moveItem(at: tmpURL, to: destination)
            } catch {
                moveErr = error
            }
        }
        let obs = task.progress.observe(\.completedUnitCount) { prog, _ in
            onProgress?(UInt64(max(0, prog.completedUnitCount)), expectedSize > 0 ? expectedSize : UInt64(max(0, prog.totalUnitCount)))
        }
        task.resume()
        sem.wait()
        obs.invalidate()

        if let e = netErr { throw OPDUpdaterSysError.networkFailed(e.localizedDescription) }
        if let e = moveErr { throw e }
    }

    public static func fetchRelease(
        channel: OPDOtaChannel,
        exactTag: String? = nil
    ) throws -> (tag: String, manifestData: Data, sigData: Data, assetUrls: [String: String]) {
        let apiBase = ProcessInfo.processInfo.environment["OPD_OTA_GITHUB_API"] ?? OPDUpdaterConstants.githubReleasesAPI
        guard let listURL = URL(string: apiBase) else {
            throw OPDUpdaterSysError.networkFailed("Invalid GitHub Releases API URL")
        }
        let raw = try fetchBytesSync(url: listURL, headers: ["Accept": "application/vnd.github+json"])
        let releases = try JSONDecoder().decode([GHRelease].self, from: raw)

        let chosen: GHRelease?
        if let tag = exactTag, !tag.isEmpty {
            chosen = releases.first(where: { !$0.draft && $0.tagName == tag })
        } else {
            chosen = releases.first(where: { rel in
                if rel.draft { return false }
                if channel == .stable && rel.prerelease { return false }
                let hasManifest = rel.assets.contains(where: { $0.name == "manifest.json" })
                let hasSig = rel.assets.contains(where: { $0.name == "manifest.json.sig" })
                return hasManifest && hasSig
            })
        }

        guard let rel = chosen else {
            throw OPDUpdaterSysError.networkFailed("No signed OTA release found on GitHub Releases for channel \(channel.rawValue)")
        }
        guard let mAsset = rel.assets.first(where: { $0.name == "manifest.json" }),
              let sAsset = rel.assets.first(where: { $0.name == "manifest.json.sig" }),
              let mURL = URL(string: mAsset.browserDownloadUrl),
              let sURL = URL(string: sAsset.browserDownloadUrl) else {
            throw OPDUpdaterSysError.invalidPackage("Release \(rel.tagName) missing manifest.json or manifest.json.sig")
        }

        let mData = try fetchBytesSync(url: mURL)
        let sData = try fetchBytesSync(url: sURL)
        var urls: [String: String] = [:]
        for a in rel.assets { urls[a.name] = a.browserDownloadUrl }
        return (rel.tagName, mData, sData, urls)
    }
}

// MARK: - Local Offline Package Loader (.opdpkg / boot.img / boot.img.zst)

public final class OPDLocalPackage {
    public let source: String // "local_opdpkg" | "local_bootimg"
    public let signatureVerified: Bool
    public let manifest: OPDOtaManifest
    public let workDir: URL
    public let assetLocalURLs: [String: URL]
    private let ownsWorkDir: Bool

    public init(source: String, signatureVerified: Bool, manifest: OPDOtaManifest, workDir: URL, assetLocalURLs: [String: URL], ownsWorkDir: Bool) {
        self.source = source
        self.signatureVerified = signatureVerified
        self.manifest = manifest
        self.workDir = workDir
        self.assetLocalURLs = assetLocalURLs
        self.ownsWorkDir = ownsWorkDir
    }

    deinit {
        if ownsWorkDir {
            try? FileManager.default.removeItem(at: workDir)
        }
    }

    public static func load(from path: String) throws -> OPDLocalPackage {
        let url = URL(fileURLWithPath: path)
        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: url.path, isDirectory: &isDir) else {
            throw OPDUpdaterSysError.invalidPackage("File not found: \(path)")
        }

        if isDir.boolValue {
            return try loadOpdpkgDirectory(url, ownsWorkDir: false)
        }

        let lower = url.lastPathComponent.lowercased()
        if lower.hasSuffix(".opdpkg") || lower.hasSuffix(".tar.gz") || lower.hasSuffix(".tgz") || lower.hasSuffix(".tar") {
            let td = FileManager.default.temporaryDirectory.appendingPathComponent("opd-opdpkg-\(UUID().uuidString)")
            try FileManager.default.createDirectory(at: td, withIntermediateDirectories: true)
            do {
                _ = try OPDProcessRunner.check("/usr/bin/tar", ["-xf", url.path, "-C", td.path])
                return try loadOpdpkgDirectory(td, ownsWorkDir: true)
            } catch {
                try? FileManager.default.removeItem(at: td)
                throw error
            }
        }

        if lower.hasSuffix(".img.zst") || lower.hasSuffix(".zst") || lower.hasSuffix(".img") {
            return try loadLocalBootImage(url)
        }

        throw OPDUpdaterSysError.invalidPackage("Unsupported local package extension: \(url.lastPathComponent) (expected .opdpkg, boot.img, or boot.img.zst)")
    }

    private static func loadOpdpkgDirectory(_ dir: URL, ownsWorkDir: Bool) throws -> OPDLocalPackage {
        let manifestURL = dir.appendingPathComponent("manifest.json")
        let sigURL = dir.appendingPathComponent("manifest.json.sig")
        guard let mData = try? Data(contentsOf: manifestURL),
              let sData = try? Data(contentsOf: sigURL) else {
            throw OPDUpdaterSysError.invalidPackage("Offline .opdpkg missing manifest.json or manifest.json.sig")
        }
        guard OPDOtaCrypto.verifyEd25519(manifestData: mData, signatureData: sData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
            throw OPDUpdaterSysError.signatureInvalid("Offline .opdpkg signature rejected")
        }
        let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: mData)
        var map: [String: URL] = [:]
        for c in manifest.components {
            let p = dir.appendingPathComponent(c.assetName)
            if FileManager.default.fileExists(atPath: p.path) { map[c.assetName] = p }
        }
        for app in manifest.companions {
            let p = dir.appendingPathComponent(app.assetName)
            if FileManager.default.fileExists(atPath: p.path) { map[app.assetName] = p }
        }
        return OPDLocalPackage(source: "local_opdpkg", signatureVerified: true, manifest: manifest, workDir: dir, assetLocalURLs: map, ownsWorkDir: ownsWorkDir)
    }

    private static func loadLocalBootImage(_ url: URL) throws -> OPDLocalPackage {
        let td = FileManager.default.temporaryDirectory.appendingPathComponent("opd-bootimg-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: td, withIntermediateDirectories: true)
        do {
            let rawBootImg: URL
            if url.lastPathComponent.lowercased().hasSuffix(".zst") {
                let zstdBin = ["/opt/homebrew/bin/zstd", "/usr/local/bin/zstd", "/usr/bin/zstd"].first(where: { FileManager.default.isExecutableFile(atPath: $0) })
                guard let zstdBin else {
                    throw OPDUpdaterSysError.invalidPackage("Cannot decompress .zst: `zstd` binary not installed on system (use .opdpkg instead or install zstd)")
                }
                rawBootImg = td.appendingPathComponent("boot.img")
                _ = try OPDProcessRunner.check(zstdBin, ["-d", "-f", url.path, "-o", rawBootImg.path])
            } else {
                rawBootImg = url
            }

            // Parse Android Boot Image Header v0 ("ANDROID!")
            let fh = try FileHandle(forReadingFrom: rawBootImg)
            defer { try? fh.close() }
            let hdr = try fh.read(upToCount: 4096) ?? Data()
            guard hdr.count >= 4096, String(data: hdr[0..<8], encoding: .ascii) == "ANDROID!" else {
                throw OPDUpdaterSysError.invalidPackage("Not a valid Android boot image (missing ANDROID! magic)")
            }
            func le32(_ off: Int) -> UInt32 {
                UInt32(hdr[off]) | (UInt32(hdr[off + 1]) << 8) | (UInt32(hdr[off + 2]) << 16) | (UInt32(hdr[off + 3]) << 24)
            }
            let kernelSize = UInt64(le32(8))
            let ramdiskSize = UInt64(le32(16))
            let pageSize = UInt64(le32(36))
            let hdrVer = le32(40)
            guard hdrVer == 0, pageSize == 2048 || pageSize == 4096, ramdiskSize > 0 else {
                throw OPDUpdaterSysError.invalidPackage("Unsupported Android boot header v\(hdrVer) page=\(pageSize)")
            }
            let alignedKernel = ((kernelSize + pageSize - 1) / pageSize) * pageSize
            let ramdiskOff = pageSize + alignedKernel
            try fh.seek(toOffset: ramdiskOff)
            let ramdiskData = try fh.read(upToCount: Int(ramdiskSize)) ?? Data()
            guard UInt64(ramdiskData.count) == ramdiskSize else {
                throw OPDUpdaterSysError.invalidPackage("Truncated boot image payload ramdisk")
            }

            let ramdiskURL = td.appendingPathComponent("payload.fat32.img")
            try ramdiskData.write(to: ramdiskURL)

            let mnt = td.appendingPathComponent("mnt")
            try FileManager.default.createDirectory(at: mnt, withIntermediateDirectories: true)
            let attachOut = try OPDProcessRunner.check("/usr/bin/hdiutil", ["attach", "-readonly", "-nobrowse", "-noverify", "-mountpoint", mnt.path, ramdiskURL.path])
            let bsdDev = attachOut.split(whereSeparator: \.isWhitespace).first.map(String.init) ?? ""
            guard bsdDev.hasPrefix("/dev/disk") else {
                throw OPDUpdaterSysError.invalidPackage("Failed to attach FAT32 ramdisk from boot image")
            }
            defer { _ = try? OPDProcessRunner.run("/usr/bin/hdiutil", ["detach", "-quiet", bsdDev]) }

            let tomlURL = mnt.appendingPathComponent("EFI/UniXNU/unixnu.toml")
            let tomlText = try String(contentsOf: tomlURL, encoding: .utf8)
            let parsed = OPDUnixnuToml.parse(tomlText)
            let newArgs = parsed.entryArgs.values.first ?? ""
            guard !newArgs.isEmpty else {
                throw OPDUpdaterSysError.invalidPackage("Embedded unixnu.toml missing XNU kernel args")
            }

            let files: [(id: String, src: String, nextRel: String, stableRel: String)] = [
                ("kernel.macho", "EFI/UniXNU/Payloads/kernel.macho", "Payloads/kernel-next.macho", "Payloads/kernel-stable.macho"),
                ("kernel.macho.adt", "EFI/UniXNU/Payloads/kernel.macho.adt", "Payloads/kernel-next.macho.adt", "Payloads/kernel-stable.macho.adt"),
                ("kernel.macho.vroot", "EFI/UniXNU/Payloads/kernel.macho.vroot", "Payloads/kernel-next.macho.vroot", "Payloads/kernel-stable.macho.vroot"),
                ("kernel.macho.trustcache", "EFI/UniXNU/Payloads/kernel.macho.trustcache", "Payloads/kernel-next.macho.trustcache", "Payloads/kernel-stable.macho.trustcache"),
                ("kernel.macho.gpuaddon", "EFI/UniXNU/Payloads/kernel.macho.gpuaddon", "Payloads/kernel-next.macho.gpuaddon", "Payloads/kernel-stable.macho.gpuaddon"),
            ]
            var comps: [OPDOtaComponent] = []
            var localMap: [String: URL] = [:]
            for f in files {
                let srcURL = mnt.appendingPathComponent(f.src)
                let dstURL = td.appendingPathComponent(f.id)
                try FileManager.default.copyItem(at: srcURL, to: dstURL)
                let attrs = try FileManager.default.attributesOfItem(atPath: dstURL.path)
                let sz = (attrs[.size] as? NSNumber)?.uint64Value ?? 0
                let digest = try OPDOtaCrypto.sha256Hex(fileURL: dstURL)
                comps.append(OPDOtaComponent(id: f.id, espRelpath: f.nextRel, stableRelpath: f.stableRel, assetName: f.id, size: sz, sha256: digest, required: true))
                localMap[f.id] = dstURL
            }
            let dbSrc = mnt.appendingPathComponent("EFI/UniXNU/Drivers/DarwinBoot.efi")
            if FileManager.default.fileExists(atPath: dbSrc.path) {
                let dstURL = td.appendingPathComponent("DarwinBoot.efi")
                try FileManager.default.copyItem(at: dbSrc, to: dstURL)
                let attrs = try FileManager.default.attributesOfItem(atPath: dstURL.path)
                let sz = (attrs[.size] as? NSNumber)?.uint64Value ?? 0
                let digest = try OPDOtaCrypto.sha256Hex(fileURL: dstURL)
                comps.append(OPDOtaComponent(id: "DarwinBoot.efi", espRelpath: "Drivers/DarwinBoot.efi", stableRelpath: "Drivers/DarwinBoot.efi", assetName: "DarwinBoot.efi", size: sz, sha256: digest, required: false))
                localMap["DarwinBoot.efi"] = dstURL
            }

            let manifest = OPDOtaManifest(
                schemaVersion: 1,
                release: "local-\(url.deletingPathExtension().lastPathComponent)",
                channel: "local",
                publishedAt: OPDSystemProbe.isoTimestampNow(),
                gitSha: "",
                abiEpoch: OPDUpdaterConstants.currentAbiEpoch,
                breakingLevel: "none",
                minUpdaterVersion: "1.0.0",
                minEfiVersion: "",
                requiredRootVrootSha256: "",
                requiredFirmware: [],
                kernelArgs: newArgs,
                changelogMd: "本地离线镜像导入：\(url.lastPathComponent)（未附带 Ed25519 在线清单签名，请确认来源可信）",
                components: comps,
                companions: []
            )
            return OPDLocalPackage(source: "local_bootimg", signatureVerified: false, manifest: manifest, workDir: td, assetLocalURLs: localMap, ownsWorkDir: true)
        } catch {
            try? FileManager.default.removeItem(at: td)
            throw error
        }
    }
}

// MARK: - Core Engine Actions (`status`, `check`, `stage-next`, `commit-pending`, `promote-stable`, `rollback`, `update-companions`)

// MARK: - Self-Hosted Compliant Local Builder Bridge (`ota_local_build.py`)

public enum OPDLocalBuilderBridge {
    private struct BuiltComponentJSON: Codable {
        let id: String
        let esp_relpath: String
        let stable_relpath: String
        let local_path: String
        let size: UInt64
        let sha256: String
        let required: Bool
    }

    private struct BuildResultJSON: Codable {
        let ok: Bool
        let kernel_args: String
        let components: [BuiltComponentJSON]
    }

    private struct CheckResultJSON: Codable {
        let ready: Bool
        let detail: String?
        let remediation: String?
    }

    public static var workspaceURL: URL {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_BUILDER_ROOT"], !ov.isEmpty {
            return URL(fileURLWithPath: ov)
        }
        return OPDSystemProbe.supportDirURL.appendingPathComponent("builder")
    }

    public static func builderScriptPath() -> String? {
        if let ov = ProcessInfo.processInfo.environment["OPD_OTA_BUILDER_SCRIPT"],
           !ov.isEmpty, FileManager.default.fileExists(atPath: ov) {
            return ov
        }
        let exeDir = URL(fileURLWithPath: CommandLine.arguments[0]).deletingLastPathComponent()
        let candidates = [
            exeDir.appendingPathComponent("../Resources/ota/ota_local_build.py").standardizedFileURL.path,
            exeDir.appendingPathComponent("ota_local_build.py").path,
            "/Applications/OPDTouchControl.app/Contents/Resources/ota/ota_local_build.py",
            "/Library/Application Support/org.unixnu.OPDUpdater/ota_local_build.py",
            "/usr/local/share/opd-updater/ota_local_build.py",
        ]
        for c in candidates {
            if FileManager.default.fileExists(atPath: c) { return c }
        }
        return nil
    }

    public static func checkBuilder(_ sb: OPDOtaSourceBuild) -> OPDLocalBuilderCheck {
        guard let script = builderScriptPath() else {
            return OPDLocalBuilderCheck(
                ready: false,
                detail: "未找到本机构建辅助脚本 ota_local_build.py",
                remediation: "请先升级新版 OPDTouchControl.app（内置 ota_local_build.py）或设置 OPD_OTA_BUILDER_SCRIPT。"
            )
        }
        do {
            let out = try OPDProcessRunner.run(
                "/usr/bin/python3",
                [script, "check", "--workspace", workspaceURL.path, "--json"]
            )
            if let data = out.stdout.data(using: .utf8),
               let parsed = try? JSONDecoder().decode(CheckResultJSON.self, from: data) {
                return OPDLocalBuilderCheck(
                    ready: parsed.ready,
                    detail: parsed.detail ?? "",
                    remediation: parsed.remediation ?? ""
                )
            }
            return OPDLocalBuilderCheck(
                ready: out.exitCode == 0,
                detail: (out.stderr + " " + out.stdout).trimmingCharacters(in: .whitespacesAndNewlines),
                remediation: "运行 `sudo opd-updater init-builder` 初始化本地构建工作区。"
            )
        } catch {
            return OPDLocalBuilderCheck(
                ready: false,
                detail: error.localizedDescription,
                remediation: "请确认本机已安装 python3 与 Xcode CLT。"
            )
        }
    }

    public static func initBuilder(
        workspace: String? = nil,
        repoDir: String? = nil,
        fwDir: String? = nil,
        espDir: String? = nil,
        runtimeDir: String? = nil,
        skipClone: Bool = false,
        skipKernelCache: Bool = false
    ) throws -> String {
        guard let script = builderScriptPath() else {
            throw OPDUpdaterSysError.stateInvalid("ota_local_build.py not found")
        }
        var args = [script, "init", "--workspace", workspace ?? workspaceURL.path, "--json"]
        if let repoDir, !repoDir.isEmpty { args += ["--repo-dir", repoDir] }
        if let fwDir, !fwDir.isEmpty { args += ["--fw-dir", fwDir] }
        if let espDir, !espDir.isEmpty { args += ["--esp-dir", espDir] }
        if let runtimeDir, !runtimeDir.isEmpty { args += ["--runtime-dir", runtimeDir] }
        if skipClone { args.append("--skip-clone") }
        if skipKernelCache { args.append("--skip-kernelcache") }
        let out = try OPDProcessRunner.run("/usr/bin/python3", args)
        if out.exitCode != 0 {
            throw OPDUpdaterSysError.commandFailed(
                "ota_local_build.py init",
                out.exitCode,
                (out.stderr + " " + out.stdout).trimmingCharacters(in: .whitespacesAndNewlines)
            )
        }
        return out.stdout
    }

    public static func buildFromSourceTarball(
        tarballURL: URL,
        unixnuCommit: String,
        release: String = "",
        gitSha: String = "",
        outDir: URL,
        onProgress: ((OPDProgressEvent) -> Void)?
    ) throws -> (kernelArgs: String, components: [OPDOtaComponent], localURLs: [String: URL]) {
        guard let script = builderScriptPath() else {
            throw OPDUpdaterSysError.stateInvalid("ota_local_build.py not found for source_build OTA")
        }
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/python3")
        var args = [
            script, "build",
            "--source-tarball", tarballURL.path,
            "--workspace", workspaceURL.path,
            "--out-dir", outDir.path,
            "--progress-ndjson",
        ]
        if !unixnuCommit.isEmpty {
            args += ["--unixnu-commit", unixnuCommit]
        }
        if !release.isEmpty {
            args += ["--release", release]
        }
        if !gitSha.isEmpty {
            args += ["--git-sha", gitSha]
        }
        proc.arguments = args
        let outPipe = Pipe()
        let errPipe = Pipe()
        proc.standardOutput = outPipe
        proc.standardError = errPipe
        try proc.run()

        let decoder = JSONDecoder()
        var lineBuf = Data()
        let fh = outPipe.fileHandleForReading
        while true {
            let chunk = try fh.read(upToCount: 4096) ?? Data()
            if chunk.isEmpty { break }
            lineBuf.append(chunk)
            while let nl = lineBuf.firstIndex(of: UInt8(ascii: "\n")) {
                let line = Data(lineBuf[..<nl])
                lineBuf.removeSubrange(...nl)
                if let ev = try? decoder.decode(OPDProgressEvent.self, from: line), ev.type == "progress" {
                    onProgress?(ev)
                }
            }
        }
        let errData = errPipe.fileHandleForReading.readDataToEndOfFile()
        proc.waitUntilExit()
        if proc.terminationStatus != 0 {
            let errStr = String(data: errData, encoding: .utf8) ?? ""
            throw OPDUpdaterSysError.commandFailed("ota_local_build.py build", proc.terminationStatus, errStr.trimmingCharacters(in: .whitespacesAndNewlines))
        }

        let resPath = outDir.appendingPathComponent("local-build-result.json")
        let resData = try Data(contentsOf: resPath)
        let parsed = try JSONDecoder().decode(BuildResultJSON.self, from: resData)
        guard parsed.ok, !parsed.components.isEmpty else {
            throw OPDUpdaterSysError.invalidPackage("Local source build produced no kernel payload components")
        }

        var comps: [OPDOtaComponent] = []
        var urls: [String: URL] = [:]
        for c in parsed.components {
            let assetKey = "local-built-\(c.id)"
            comps.append(OPDOtaComponent(
                id: c.id,
                espRelpath: c.esp_relpath,
                stableRelpath: c.stable_relpath,
                assetName: assetKey,
                size: c.size,
                sha256: c.sha256,
                required: c.required
            ))
            urls[assetKey] = URL(fileURLWithPath: c.local_path)
        }
        return (parsed.kernel_args, comps, urls)
    }
}

public final class OPDUpdaterEngine {
    public static func computeInstalledEspHashes(espRoot: URL) -> [String: String] {
        let base = espRoot.appendingPathComponent("EFI/UniXNU")
        let rels = [
            "Payloads/kernel-stable.macho",
            "Payloads/kernel-stable.macho.adt",
            "Payloads/kernel-stable.macho.vroot",
            "Payloads/kernel-stable.macho.trustcache",
            "Payloads/kernel-stable.macho.gpuaddon",
            "Payloads/kernel-next.macho",
            "Payloads/kernel-next.macho.adt",
            "Payloads/kernel-next.macho.vroot",
            "Payloads/kernel-next.macho.trustcache",
            "Payloads/kernel-next.macho.gpuaddon",
            "Drivers/DarwinBoot.efi",
        ]
        var out: [String: String] = [:]
        for rel in rels {
            let p = base.appendingPathComponent(rel)
            if FileManager.default.fileExists(atPath: p.path),
               let h = try? OPDOtaCrypto.sha256Hex(fileURL: p) {
                out[rel] = h
            }
        }
        return out
    }

    public static func status(daemonReachable: Bool = false) -> OPDUpdaterStatus {
        let buildInfo = OPDSystemProbe.readBuildInfo()
        let bootGuard = OPDSystemProbe.readBootGuardInfo()
        let efiVer = OPDSystemProbe.readEfiVersion(bootGuard: bootGuard)
        let state = OPDSystemProbe.loadState()
        let espDev = OPDSystemProbe.findEspBsdDevice() ?? ""

        var defaultEntry = ""
        var fallbackEntry = ""
        var maxFailures = 0
        var hashes: [String: String] = [:]

        if !espDev.isEmpty {
            _ = try? OPDEspMountSession.withMountedESP(writable: false) { mnt in
                let tomlURL = mnt.appendingPathComponent("EFI/UniXNU/unixnu.toml")
                if let txt = try? String(contentsOf: tomlURL, encoding: .utf8) {
                    let parsed = OPDUnixnuToml.parse(txt)
                    defaultEntry = parsed.defaultEntry
                    fallbackEntry = parsed.fallbackEntry
                    maxFailures = parsed.maxFailures
                }
                hashes = computeInstalledEspHashes(espRoot: mnt)
            }
        }

        let currentSlot: String
        if buildInfo.boot != "esp" {
            currentSlot = "ramdisk"
        } else if bootGuard.slot == "next" || bootGuard.slot == "stable" {
            currentSlot = bootGuard.slot
        } else if defaultEntry == "macos-next" {
            currentSlot = "next"
        } else if defaultEntry == "macos-stable" {
            currentSlot = "stable"
        } else {
            currentSlot = "unknown"
        }

        let canPromote = (buildInfo.boot == "esp" && currentSlot == "next" && bootGuard.confirmed && !bootGuard.tripped && state.pendingCommit == nil)

        return OPDUpdaterStatus(
            updaterVersion: OPDUpdaterConstants.updaterVersion,
            daemonReachable: daemonReachable,
            buildInfo: buildInfo,
            bootGuard: bootGuard,
            efiVersion: efiVer,
            currentSlot: currentSlot,
            defaultEntry: defaultEntry,
            fallbackEntry: fallbackEntry,
            maxFailures: maxFailures,
            espDevice: espDev,
            canPromoteStable: canPromote,
            pendingCommit: state.pendingCommit,
            lastRollback: state.lastRollback,
            installedComponentSha256: hashes
        )
    }

    private static func verifyFirmware(_ req: OPDOtaFirmwareRequirement) -> (Bool, Bool) {
        let url = URL(fileURLWithPath: req.path)
        guard FileManager.default.fileExists(atPath: url.path) else {
            return (false, false)
        }
        if req.sha256.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty {
            return (true, true)
        }
        guard let actual = try? OPDOtaCrypto.sha256Hex(fileURL: url) else {
            return (true, false)
        }
        return (true, actual.lowercased() == req.sha256.lowercased())
    }

    public static func resolveLocalVrootContentSha256(
        buildInfo: OPDBuildInfo,
        currentSlot: String,
        espRoot: URL
    ) -> String? {
        let fromKernel = buildInfo.vrootContent.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if !fromKernel.isEmpty && fromKernel != "none" {
            return fromKernel
        }
        // Fallback for older kernels (e.g. v0.5.0/v0.5.1) that only emit `vroot=<bundle_sha256>`:
        // read the ESP `.vroot` bundle whose full SHA-256 matches `buildInfo.vroot` so an
        // unrelated/unauthenticated file on ESP can never spoof the running kernel's policy.
        let liveVroot = buildInfo.vroot.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        guard liveVroot.count == 64, OPDOtaCrypto.hexToData(liveVroot) != nil else {
            return nil
        }
        let base = espRoot.appendingPathComponent("EFI/UniXNU")
        let candidates: [String] = (currentSlot == "next")
            ? ["Payloads/kernel-next.macho.vroot", "Payloads/kernel-stable.macho.vroot", "Payloads/kernel.macho.vroot"]
            : ["Payloads/kernel-stable.macho.vroot", "Payloads/kernel-next.macho.vroot", "Payloads/kernel.macho.vroot"]
        for rel in candidates {
            let url = base.appendingPathComponent(rel)
            guard FileManager.default.fileExists(atPath: url.path),
                  let data = try? Data(contentsOf: url) else {
                continue
            }
            if OPDOtaCrypto.sha256Hex(data: data).lowercased() == liveVroot {
                return OPDVrootBundle.contentSha256Hex(bundleData: data)
            }
        }
        return nil
    }

    public static func resolveLiveRootContentSha256(buildInfo: OPDBuildInfo, currentSlot: String) -> String? {
        let fromKernel = buildInfo.vrootContent.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if !fromKernel.isEmpty && fromKernel != "none" {
            return fromKernel
        }
        guard OPDSystemProbe.findEspBsdDevice() != nil else { return nil }
        return try? OPDEspMountSession.withMountedESP(writable: false) { mnt in
            resolveLocalVrootContentSha256(buildInfo: buildInfo, currentSlot: currentSlot, espRoot: mnt)
        }
    }

    public static func check(channel: OPDOtaChannel, localPath: String? = nil, exactTag: String? = nil, ossOnly: Bool = false) throws -> OPDCheckResult {
        let st = status()
        let state = OPDSystemProbe.loadState()
        let rootContentProvider: () -> String? = {
            resolveLiveRootContentSha256(buildInfo: st.buildInfo, currentSlot: st.currentSlot)
        }

        if let lp = localPath, !lp.isEmpty {
            let pkg = try OPDLocalPackage.load(from: lp)
            let blockers = OPDBreakingGate.evaluate(
                manifest: pkg.manifest,
                buildInfo: st.buildInfo,
                efiVersion: st.efiVersion,
                firmwareVerifier: verifyFirmware,
                rootContentDigestProvider: rootContentProvider
            )
            let diff = OPDDiffPlanner.plan(
                manifest: pkg.manifest,
                installedEspHashes: st.installedComponentSha256,
                installedCompanionHashes: state.installedCompanionSha256
            )
            return OPDCheckResult(
                source: pkg.source,
                releaseTag: pkg.manifest.release,
                signatureVerified: pkg.signatureVerified,
                updateAvailable: true,
                canInstall: blockers.isEmpty,
                manifest: pkg.manifest,
                blockers: blockers,
                diffPlan: diff
            )
        }

        let fetched = try OPDGitHubReleaseClient.fetchRelease(channel: channel, exactTag: exactTag)
        guard OPDOtaCrypto.verifyEd25519(manifestData: fetched.manifestData, signatureData: fetched.sigData, publicKeyHex: OPDSystemProbe.publicKeyHex) else {
            throw OPDUpdaterSysError.signatureInvalid("GitHub Release \(fetched.tag) manifest.json.sig rejected by embedded Ed25519 public key")
        }
        let manifest = try JSONDecoder().decode(OPDOtaManifest.self, from: fetched.manifestData)
        let blockers = OPDBreakingGate.evaluate(
            manifest: manifest,
            buildInfo: st.buildInfo,
            efiVersion: st.efiVersion,
            firmwareVerifier: verifyFirmware,
            builderVerifier: OPDLocalBuilderBridge.checkBuilder,
            ossOnly: ossOnly,
            rootContentDigestProvider: rootContentProvider
        )
        let includeComps = !ossOnly || (st.buildInfo.boot == "esp" && st.buildInfo.espFound)
        let diff = OPDDiffPlanner.plan(
            manifest: manifest,
            installedEspHashes: st.installedComponentSha256,
            installedCompanionHashes: state.installedCompanionSha256,
            ossOnly: ossOnly,
            includeComponents: includeComps
        )
        let newer = OPDSemVer.compare(manifest.release, st.buildInfo.release) > 0 ||
            (!manifest.gitSha.isEmpty && !st.buildInfo.git.hasPrefix(manifest.gitSha))
        return OPDCheckResult(
            source: "github_releases",
            releaseTag: fetched.tag,
            signatureVerified: true,
            updateAvailable: newer,
            canInstall: blockers.isEmpty,
            manifest: manifest,
            blockers: blockers,
            diffPlan: diff,
            assetUrls: fetched.assetUrls
        )
    }

    private static func copyAtomicVerified(from src: URL, to dst: URL, expectedSha: String) throws {
        let dir = dst.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let tmp = dir.appendingPathComponent(".\(dst.lastPathComponent).ota-tmp")
        if FileManager.default.fileExists(atPath: tmp.path) {
            try FileManager.default.removeItem(at: tmp)
        }
        try FileManager.default.copyItem(at: src, to: tmp)
        let writtenSha = try OPDOtaCrypto.sha256Hex(fileURL: tmp)
        guard writtenSha.lowercased() == expectedSha.lowercased() else {
            try? FileManager.default.removeItem(at: tmp)
            throw OPDUpdaterSysError.hashMismatch(dst.lastPathComponent, expected: expectedSha, actual: writtenSha)
        }
        if FileManager.default.fileExists(atPath: dst.path) {
            try FileManager.default.removeItem(at: dst)
        }
        try FileManager.default.moveItem(at: tmp, to: dst)
    }

    public static func stageNext(
        channel: OPDOtaChannel,
        releaseTag: String?,
        localPath: String?,
        ossOnly: Bool = false,
        onProgress: ((OPDProgressEvent) -> Void)? = nil
    ) throws -> OPDUpdaterStatus {
        onProgress?(OPDProgressEvent(stage: "check", message: "校验签名与破坏性门禁…", fraction: 0.05))

        let localPkg: OPDLocalPackage? = (localPath != nil && !localPath!.isEmpty) ? try OPDLocalPackage.load(from: localPath!) : nil
        let checkRes: OPDCheckResult
        if let pkg = localPkg {
            let st = status()
            let state = OPDSystemProbe.loadState()
            let blockers = OPDBreakingGate.evaluate(
                manifest: pkg.manifest,
                buildInfo: st.buildInfo,
                efiVersion: st.efiVersion,
                firmwareVerifier: verifyFirmware,
                rootContentDigestProvider: {
                    resolveLiveRootContentSha256(buildInfo: st.buildInfo, currentSlot: st.currentSlot)
                }
            )
            let diff = OPDDiffPlanner.plan(manifest: pkg.manifest, installedEspHashes: st.installedComponentSha256, installedCompanionHashes: state.installedCompanionSha256)
            checkRes = OPDCheckResult(source: pkg.source, releaseTag: pkg.manifest.release, signatureVerified: pkg.signatureVerified, updateAvailable: true, canInstall: blockers.isEmpty, manifest: pkg.manifest, blockers: blockers, diffPlan: diff)
        } else {
            checkRes = try check(channel: channel, localPath: nil, exactTag: releaseTag, ossOnly: ossOnly)
        }

        if !checkRes.blockers.isEmpty {
            throw OPDUpdaterSysError.blocked(checkRes.blockers)
        }

        let manifest = checkRes.manifest
        let dlDir = FileManager.default.temporaryDirectory.appendingPathComponent("opd-ota-dl-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: dlDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dlDir) }

        var fetchedAssets: [String: URL] = [:]
        let toDownload = checkRes.diffPlan.items.filter { $0.action == "download" }
        var bytesDone: UInt64 = 0
        let totalDl = max(checkRes.diffPlan.downloadBytes, 1)

        for item in toDownload {
            onProgress?(OPDProgressEvent(
                stage: "download",
                message: "获取 \(item.id)…",
                fraction: 0.10 + 0.50 * (Double(bytesDone) / Double(totalDl)),
                bytesDone: bytesDone,
                bytesTotal: totalDl
            ))
            let dst = dlDir.appendingPathComponent(item.assetName)
            if let lp = localPkg, let src = lp.assetLocalURLs[item.assetName] {
                try FileManager.default.copyItem(at: src, to: dst)
            } else if let urlStr = checkRes.assetUrls[item.assetName], let url = URL(string: urlStr) {
                try OPDGitHubReleaseClient.downloadFileSync(url: url, to: dst, expectedSize: item.size) { cur, _ in
                    let tot = bytesDone &+ cur
                    onProgress?(OPDProgressEvent(
                        stage: "download",
                        message: "下载 \(item.id)…",
                        fraction: 0.10 + 0.50 * min(1.0, Double(tot) / Double(totalDl)),
                        bytesDone: tot,
                        bytesTotal: totalDl
                    ))
                }
            } else {
                throw OPDUpdaterSysError.invalidPackage("Missing asset \(item.assetName) in release \(manifest.release)")
            }

            let actualSha = try OPDOtaCrypto.sha256Hex(fileURL: dst)
            guard actualSha.lowercased() == item.sha256.lowercased() else {
                throw OPDUpdaterSysError.hashMismatch(item.assetName, expected: item.sha256, actual: actualSha)
            }
            fetchedAssets[item.assetName] = dst
            bytesDone &+= item.size
        }

        let curSt = status()
        var effectiveComponents = (ossOnly && (curSt.buildInfo.boot != "esp" || !curSt.buildInfo.espFound)) ? [] : manifest.components
        var effectiveKernelArgs = manifest.kernelArgs

        // Compliant self-hosted local build mode: compile locally from Ed25519-verified open-source tarball
        if !ossOnly, let sb = manifest.sourceBuild {
            guard let srcTar = fetchedAssets[sb.sourceTarballAsset] else {
                throw OPDUpdaterSysError.invalidPackage("Source tarball \(sb.sourceTarballAsset) not downloaded")
            }
            onProgress?(OPDProgressEvent(stage: "local_build", message: "开始本机合规增量编译与本地 XnuPrelink…", fraction: 0.25))
            let buildOutDir = dlDir.appendingPathComponent("local-build-out")
            let built = try OPDLocalBuilderBridge.buildFromSourceTarball(
                tarballURL: srcTar,
                unixnuCommit: sb.unixnuCommit,
                release: manifest.release,
                gitSha: manifest.gitSha,
                outDir: buildOutDir,
                onProgress: onProgress
            )
            effectiveComponents.append(contentsOf: built.components)
            for (k, v) in built.localURLs {
                fetchedAssets[k] = v
            }
            if !built.kernelArgs.isEmpty {
                effectiveKernelArgs = built.kernelArgs
            } else if !sb.kernelArgs.isEmpty {
                effectiveKernelArgs = sb.kernelArgs
            }
        }

        let hasKernelPayload = effectiveComponents.contains(where: { $0.espRelpath.contains("kernel-next.macho") })

        // Write ONLY `next` slot (and/or open-source EFI) on p17 unixnu_esp under timed RW lease
        if !effectiveComponents.isEmpty {
            onProgress?(OPDProgressEvent(stage: "esp_write", message: "申请 p17 临时写租约并写入更新组件…", fraction: 0.65))
            try OPDEspMountSession.withMountedESP(writable: true) { mnt in
                let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
                let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
                let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)

                // Guardrail: never allow any manifest component to overwrite stable slot or IDENTITY.BIN / scratch-data.img
                for comp in effectiveComponents {
                    let rel = comp.espRelpath
                    if rel.contains("..") || rel.hasPrefix("/") ||
                        rel.localizedCaseInsensitiveContains("kernel-stable") ||
                        rel.localizedCaseInsensitiveContains("IDENTITY.BIN") ||
                        rel.localizedCaseInsensitiveContains("scratch-data.img") {
                        throw OPDUpdaterSysError.invalidPackage("Forbidden ESP write target in manifest: \(rel)")
                    }
                    let targetURL = uniDir.appendingPathComponent(rel)
                    let stableURL = uniDir.appendingPathComponent(comp.stableRelpath)

                    // Check if target already matches SHA-256
                    if FileManager.default.fileExists(atPath: targetURL.path),
                       let curSha = try? OPDOtaCrypto.sha256Hex(fileURL: targetURL),
                       curSha.lowercased() == comp.sha256.lowercased() {
                        continue
                    }
                    if let downloaded = fetchedAssets[comp.assetName] {
                        try copyAtomicVerified(from: downloaded, to: targetURL, expectedSha: comp.sha256)
                        if comp.id == "UniXNU.efi" {
                            let bootFallback = mnt.appendingPathComponent("EFI/BOOT/BOOTAA64.EFI")
                            if FileManager.default.fileExists(atPath: bootFallback.path) {
                                try copyAtomicVerified(from: downloaded, to: bootFallback, expectedSha: comp.sha256)
                            }
                        }
                    } else if FileManager.default.fileExists(atPath: stableURL.path),
                              let stSha = try? OPDOtaCrypto.sha256Hex(fileURL: stableURL),
                              stSha.lowercased() == comp.sha256.lowercased() {
                        try copyAtomicVerified(from: stableURL, to: targetURL, expectedSha: comp.sha256)
                    } else {
                        throw OPDUpdaterSysError.invalidPackage("Component \(comp.id) missing source and no matching local stable copy")
                    }
                }

                // Patch ONLY macos-next args + default="macos-next" when a kernel payload was staged
                if hasKernelPayload {
                    let patchedToml = try OPDUnixnuToml.patchForStageNext(existingToml, nextArgs: effectiveKernelArgs)
                    let tomlTmp = uniDir.appendingPathComponent(".unixnu.toml.ota-tmp")
                    try patchedToml.write(to: tomlTmp, atomically: true, encoding: .utf8)
                    if FileManager.default.fileExists(atPath: tomlURL.path) {
                        try FileManager.default.removeItem(at: tomlURL)
                    }
                    try FileManager.default.moveItem(at: tomlTmp, to: tomlURL)
                }

                // Re-verify all target components on ESP before unmount + fsck_msdos -n + lease relock
                onProgress?(OPDProgressEvent(stage: "esp_verify", message: "复核 p17 SHA-256 并回锁只读…", fraction: 0.85))
                for comp in effectiveComponents {
                    let targetURL = uniDir.appendingPathComponent(comp.espRelpath)
                    let actual = try OPDOtaCrypto.sha256Hex(fileURL: targetURL)
                    guard actual.lowercased() == comp.sha256.lowercased() else {
                        throw OPDUpdaterSysError.hashMismatch(comp.espRelpath, expected: comp.sha256, actual: actual)
                    }
                }
            }
        }

        // Stage companions: deferred two-stage commit when a new kernel was staged,
        // or immediate atomic install for pure oss_only companion/EFI updates!
        var state = OPDSystemProbe.loadState()
        if !manifest.companions.isEmpty && !hasKernelPayload && (manifest.otaMode == "oss_only" || ossOnly) {
            onProgress?(OPDProgressEvent(stage: "stage_companions", message: "原子更新开源随行套件…", fraction: 0.92))
            let installed = try installCompanions(from: dlDir, companions: manifest.companions, reloadProcesses: true)
            for (k, v) in installed {
                state.installedCompanionSha256[k] = v
            }
            state.lastCommittedRelease = manifest.release
            state.lastCommittedGitSha = manifest.gitSha
            state.pendingCommit = nil
        } else if !manifest.companions.isEmpty {
            onProgress?(OPDProgressEvent(stage: "stage_companions", message: "暂存随行套件，待重启进新内核后原子切换…", fraction: 0.92))
            let pendingRoot = OPDSystemProbe.supportDirURL
                .appendingPathComponent(OPDUpdaterConstants.pendingDirName)
                .appendingPathComponent(manifest.release)
            if FileManager.default.fileExists(atPath: pendingRoot.path) {
                try FileManager.default.removeItem(at: pendingRoot)
            }
            try FileManager.default.createDirectory(at: pendingRoot, withIntermediateDirectories: true)

            var stagedList: [OPDOtaCompanion] = []
            for app in manifest.companions {
                if let dl = fetchedAssets[app.assetName] {
                    let dst = pendingRoot.appendingPathComponent(app.assetName)
                    try FileManager.default.copyItem(at: dl, to: dst)
                    stagedList.append(app)
                }
            }
            if !stagedList.isEmpty {
                state.pendingCommit = OPDPendingCommitRecord(
                    release: manifest.release,
                    gitSha: manifest.gitSha,
                    stagedAt: OPDSystemProbe.isoTimestampNow(),
                    pendingDir: pendingRoot.path,
                    companions: stagedList
                )
            }
        } else {
            state.pendingCommit = nil
        }
        // Clear stale rollback notice once a new candidate is cleanly staged
        state.lastRollback = nil
        try OPDSystemProbe.saveState(state)

        let doneMsg = hasKernelPayload
            ? "next 槽位准备就绪，重启后将自动试飞新版本。"
            : "开源组件更新已完成。"
        onProgress?(OPDProgressEvent(stage: "done", message: doneMsg, fraction: 1.0))
        return status()
    }

    public static func verifyBundleSignature(at bundleURL: URL, expectedTeamID: String) throws {
        if ProcessInfo.processInfo.environment["OPD_OTA_ALLOW_ADHOC_TEST"] == "1" {
            return
        }
        var staticCode: SecStaticCode?
        let st1 = SecStaticCodeCreateWithPath(bundleURL as CFURL, [], &staticCode)
        guard st1 == errSecSuccess, let code = staticCode else {
            throw OPDUpdaterSysError.codeSignFailed("SecStaticCodeCreateWithPath failed (\(st1)) for \(bundleURL.lastPathComponent)")
        }
        var req: SecRequirement?
        let reqStr = "anchor apple generic and certificate leaf[subject.OU] = \"\(expectedTeamID)\""
        let stReq = SecRequirementCreateWithString(reqStr as CFString, [], &req)
        guard stReq == errSecSuccess, let requirement = req else {
            throw OPDUpdaterSysError.codeSignFailed("Failed to construct SecRequirement for team \(expectedTeamID)")
        }
        var cfErr: Unmanaged<CFError>?
        let st2 = SecStaticCodeCheckValidityWithErrors(code, SecCSFlags(rawValue: kSecCSCheckAllArchitectures), requirement, &cfErr)
        if st2 != errSecSuccess {
            let desc = cfErr?.takeRetainedValue().localizedDescription ?? "OSStatus \(st2)"
            throw OPDUpdaterSysError.codeSignFailed("\(bundleURL.lastPathComponent) failed Team \(expectedTeamID) check: \(desc)")
        }
    }

    public static func installCompanions(from dir: URL, companions: [OPDOtaCompanion], reloadProcesses: Bool = false) throws -> [String: String] {
        var installedHashes: [String: String] = [:]
        var toReload: [String] = []
        var daemonBinaryUpdated = false
        for app in companions {
            let archive = dir.appendingPathComponent(app.assetName)
            guard FileManager.default.fileExists(atPath: archive.path) else {
                throw OPDUpdaterSysError.invalidPackage("Pending companion archive missing: \(app.assetName)")
            }
            let sha = try OPDOtaCrypto.sha256Hex(fileURL: archive)
            guard sha.lowercased() == app.sha256.lowercased() else {
                throw OPDUpdaterSysError.hashMismatch(app.assetName, expected: app.sha256, actual: sha)
            }

            let targetURL = URL(fileURLWithPath: app.installPath)
            let parentDir = targetURL.deletingLastPathComponent()
            try FileManager.default.createDirectory(at: parentDir, withIntermediateDirectories: true)

            let stageDir = parentDir.appendingPathComponent(".\(targetURL.lastPathComponent).ota-stage-\(UUID().uuidString.prefix(8))")
            try FileManager.default.createDirectory(at: stageDir, withIntermediateDirectories: true)
            defer { try? FileManager.default.removeItem(at: stageDir) }

            _ = try OPDProcessRunner.check("/usr/bin/tar", ["-xf", archive.path, "-C", stageDir.path])
            let extractedBundle = stageDir.appendingPathComponent(targetURL.lastPathComponent)
            guard FileManager.default.fileExists(atPath: extractedBundle.path) else {
                throw OPDUpdaterSysError.invalidPackage("Companion archive \(app.assetName) did not unpack \(targetURL.lastPathComponent)")
            }

            let team = app.teamId.isEmpty ? OPDUpdaterConstants.expectedTeamID : app.teamId
            try verifyBundleSignature(at: extractedBundle, expectedTeamID: team)

            let backupURL = parentDir.appendingPathComponent(".\(targetURL.lastPathComponent).ota-backup-\(UUID().uuidString.prefix(8))")
            let hadOld = FileManager.default.fileExists(atPath: targetURL.path)
            if hadOld {
                try FileManager.default.moveItem(at: targetURL, to: backupURL)
            }
            do {
                try FileManager.default.moveItem(at: extractedBundle, to: targetURL)
                if hadOld {
                    try? FileManager.default.removeItem(at: backupURL)
                }
            } catch {
                if hadOld && FileManager.default.fileExists(atPath: backupURL.path) {
                    try? FileManager.default.moveItem(at: backupURL, to: targetURL)
                }
                throw error
            }
            installedHashes[app.id] = sha
            let execName = targetURL.deletingPathExtension().lastPathComponent
            if !execName.isEmpty {
                toReload.append(execName)
            }

            // Keep root LaunchDaemon / CLI binary & helper scripts synced with newly committed OPDTouchControl.app
            if app.bundleId == OPDUpdaterConstants.trustedClientBundleID && geteuid() == 0 {
                let bundledHelper = targetURL.appendingPathComponent("Contents/Helpers/opd-updater")
                let installDir = URL(fileURLWithPath: "/Library/Application Support/org.unixnu.OPDUpdater")
                let installedBin = installDir.appendingPathComponent("opd-updater")
                if FileManager.default.isExecutableFile(atPath: bundledHelper.path),
                   FileManager.default.fileExists(atPath: installDir.path) {
                    let oldSha = try? OPDOtaCrypto.sha256Hex(fileURL: installedBin)
                    let newSha = try? OPDOtaCrypto.sha256Hex(fileURL: bundledHelper)
                    let tmpBin = installDir.appendingPathComponent(".opd-updater.ota-tmp")
                    try? FileManager.default.removeItem(at: tmpBin)
                    if (try? FileManager.default.copyItem(at: bundledHelper, to: tmpBin)) != nil {
                        _ = chmod(tmpBin.path, 0o755)
                        if (try? FileManager.default.replaceItemAt(installedBin, withItemAt: tmpBin)) != nil, oldSha != newSha {
                            daemonBinaryUpdated = true
                        }
                    }
                    let otaResDir = targetURL.appendingPathComponent("Contents/Resources/ota")
                    for scriptName in ["firmware_pins.py", "ota_local_build.py", "prepare_esp_upgrade.py", "prepare_runtime_inputs.py"] {
                        let srcScript = otaResDir.appendingPathComponent(scriptName)
                        let dstScript = installDir.appendingPathComponent(scriptName)
                        if FileManager.default.isReadableFile(atPath: srcScript.path) {
                            let tmpS = installDir.appendingPathComponent(".\(scriptName).ota-tmp")
                            try? FileManager.default.removeItem(at: tmpS)
                            if (try? FileManager.default.copyItem(at: srcScript, to: tmpS)) != nil {
                                _ = chmod(tmpS.path, 0o644)
                                _ = try? FileManager.default.replaceItemAt(dstScript, withItemAt: tmpS)
                            }
                        }
                    }
                }
            }
        }

        // L-21: Swap disk bundles FIRST, then trigger clean post-swap respawn so LaunchAgent/launchd loads the new inode.
        if reloadProcesses && ProcessInfo.processInfo.environment["OPD_OTA_ALLOW_ADHOC_TEST"] != "1" {
            for procName in toReload {
                let delay: TimeInterval = (procName == "OPDTouchControl") ? 1.0 : 0.2
                DispatchQueue.global().asyncAfter(deadline: .now() + delay) {
                    _ = try? OPDProcessRunner.run("/usr/bin/pkill", ["-x", procName])
                }
            }
            if daemonBinaryUpdated {
                DispatchQueue.global().asyncAfter(deadline: .now() + 1.5) {
                    _ = try? OPDProcessRunner.run("/bin/launchctl", ["kickstart", "-k", "system/org.unixnu.opd-updaterd"])
                }
            }
        }
        return installedHashes
    }

    /// Installs or upgrades the root LaunchDaemon (`opd-updaterd`) and helper scripts from the current binary / app bundle.
    /// Strict L-21 order: atomically replace disk files FIRST, then reload launchd service so it maps the new inode.
    public static func installDaemon(fromAppBundle appPath: String? = nil) throws -> [String: String] {
        guard geteuid() == 0 else {
            throw OPDUpdaterSysError.rootRequired("install-daemon requires root (run via sudo)")
        }
        let appURL = URL(fileURLWithPath: appPath ?? "/Applications/OPDTouchControl.app")
        let bundledBin = appURL.appendingPathComponent("Contents/Helpers/opd-updater")
        let selfBin = URL(fileURLWithPath: CommandLine.arguments[0]).standardizedFileURL
        let srcBin = FileManager.default.isExecutableFile(atPath: bundledBin.path) ? bundledBin : selfBin
        guard FileManager.default.isExecutableFile(atPath: srcBin.path) else {
            throw OPDUpdaterSysError.stateInvalid("opd-updater binary not found at \(srcBin.path)")
        }

        let installDir = URL(fileURLWithPath: "/Library/Application Support/org.unixnu.OPDUpdater")
        try FileManager.default.createDirectory(at: installDir, withIntermediateDirectories: true)
        let dstBin = installDir.appendingPathComponent("opd-updater")
        let tmpBin = installDir.appendingPathComponent(".opd-updater.install-tmp")
        try? FileManager.default.removeItem(at: tmpBin)
        try FileManager.default.copyItem(at: srcBin, to: tmpBin)
        _ = chmod(tmpBin.path, 0o755)
        _ = chown(tmpBin.path, 0, 0)
        if FileManager.default.fileExists(atPath: dstBin.path) {
            _ = try FileManager.default.replaceItemAt(dstBin, withItemAt: tmpBin)
        } else {
            try FileManager.default.moveItem(at: tmpBin, to: dstBin)
        }

        // Sync helper Python scripts alongside daemon binary
        let otaDirs = [
            appURL.appendingPathComponent("Contents/Resources/ota"),
            srcBin.deletingLastPathComponent().appendingPathComponent("../Resources/ota").standardizedFileURL,
        ]
        for scriptName in ["firmware_pins.py", "ota_local_build.py", "prepare_esp_upgrade.py", "prepare_runtime_inputs.py"] {
            if let dir = otaDirs.first(where: { FileManager.default.isReadableFile(atPath: $0.appendingPathComponent(scriptName).path) }) {
                let srcS = dir.appendingPathComponent(scriptName)
                let dstS = installDir.appendingPathComponent(scriptName)
                let tmpS = installDir.appendingPathComponent(".\(scriptName).install-tmp")
                try? FileManager.default.removeItem(at: tmpS)
                try FileManager.default.copyItem(at: srcS, to: tmpS)
                _ = chmod(tmpS.path, 0o644)
                _ = chown(tmpS.path, 0, 0)
                if FileManager.default.fileExists(atPath: dstS.path) {
                    _ = try FileManager.default.replaceItemAt(dstS, withItemAt: tmpS)
                } else {
                    try FileManager.default.moveItem(at: tmpS, to: dstS)
                }
            }
        }

        // Install /usr/local/bin/opd-updater symlink
        let usrLocalBin = URL(fileURLWithPath: "/usr/local/bin")
        try? FileManager.default.createDirectory(at: usrLocalBin, withIntermediateDirectories: true)
        let symlinkURL = usrLocalBin.appendingPathComponent("opd-updater")
        try? FileManager.default.removeItem(at: symlinkURL)
        try? FileManager.default.createSymbolicLink(at: symlinkURL, withDestinationURL: dstBin)

        // Install LaunchDaemon plist
        let plistDst = URL(fileURLWithPath: "/Library/LaunchDaemons/org.unixnu.opd-updaterd.plist")
        let bundledPlist = appURL.appendingPathComponent("Contents/Library/LaunchDaemons/org.unixnu.opd-updaterd.plist")
        let plistData: Data
        if FileManager.default.isReadableFile(atPath: bundledPlist.path), let d = try? Data(contentsOf: bundledPlist) {
            plistData = d
        } else {
            let fallbackPlist = """
            <?xml version="1.0" encoding="UTF-8"?>
            <!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
            <plist version="1.0">
            <dict>
                <key>Label</key>
                <string>org.unixnu.opd-updaterd</string>
                <key>ProgramArguments</key>
                <array>
                    <string>/Library/Application Support/org.unixnu.OPDUpdater/opd-updater</string>
                    <string>daemon</string>
                </array>
                <key>RunAtLoad</key>
                <true/>
                <key>KeepAlive</key>
                <true/>
                <key>ProcessType</key>
                <string>Standard</string>
                <key>StandardErrorPath</key>
                <string>/var/log/opd-updaterd.err</string>
            </dict>
            </plist>
            """
            plistData = Data(fallbackPlist.utf8)
        }
        try plistData.write(to: plistDst, options: .atomic)
        _ = chmod(plistDst.path, 0o644)
        _ = chown(plistDst.path, 0, 0)

        // Reload LaunchDaemon AFTER disk files have been replaced
        _ = try? OPDProcessRunner.run("/bin/launchctl", ["bootout", "system/org.unixnu.opd-updaterd"])
        usleep(200_000)
        _ = try OPDProcessRunner.check("/bin/launchctl", ["bootstrap", "system", plistDst.path])
        _ = try? OPDProcessRunner.run("/bin/launchctl", ["kickstart", "-k", "system/org.unixnu.opd-updaterd"])

        let installedSha = (try? OPDOtaCrypto.sha256Hex(fileURL: dstBin)) ?? ""
        return [
            "binary": dstBin.path,
            "plist": plistDst.path,
            "version": OPDUpdaterConstants.updaterVersion,
            "sha256": installedSha,
        ]
    }

    public static func commitPending() throws -> (action: String, status: OPDUpdaterStatus) {
        let buildInfo = OPDSystemProbe.readBuildInfo()
        let bootGuard = OPDSystemProbe.readBootGuardInfo()
        var state = OPDSystemProbe.loadState()

        let decision = OPDCommitDecision.evaluate(pending: state.pendingCommit, buildInfo: buildInfo, bootGuard: bootGuard)
        switch decision {
        case .noPending:
            return ("no_pending", status())
        case .deferUntilTargetBoot:
            return ("deferred", status())
        case .recordRollbackAndKeepOld(let reason):
            if let p = state.pendingCommit {
                state.lastRollback = OPDRollbackRecord(
                    failedRelease: p.release,
                    failedGitSha: p.gitSha,
                    detectedAt: OPDSystemProbe.isoTimestampNow(),
                    fails: bootGuard.fails,
                    tripped: bootGuard.tripped,
                    reason: reason
                )
                try? FileManager.default.removeItem(atPath: p.pendingDir)
                state.pendingCommit = nil
                try OPDSystemProbe.saveState(state)
            }
            return ("rolled_back_kept_old", status())
        case .commitNow:
            guard let p = state.pendingCommit else { return ("no_pending", status()) }
            let hashes = try installCompanions(from: URL(fileURLWithPath: p.pendingDir), companions: p.companions)
            for (k, v) in hashes { state.installedCompanionSha256[k] = v }
            state.lastCommittedRelease = p.release
            state.lastCommittedGitSha = p.gitSha
            try? FileManager.default.removeItem(atPath: p.pendingDir)
            state.pendingCommit = nil
            try OPDSystemProbe.saveState(state)
            return ("committed", status())
        }
    }

    public static func promoteStable() throws -> OPDUpdaterStatus {
        let st = status()
        guard st.canPromoteStable else {
            throw OPDUpdaterSysError.blocked([OPDGateBlocker(
                code: .noNextCanaryConfirmed,
                title: "当前不满足升格稳定槽位条件",
                detail: "仅当设备正在运行已通过 Boot Guard 健康确认（confirmed=1）的 next 槽位时才允许升格。",
                remediation: "请先重启进入 next 槽位并等待桌面确认健康后再执行 promote-stable。"
            )])
        }

        try OPDEspMountSession.withMountedESP(writable: true) { mnt in
            let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
            let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
            let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)
            let parsed = OPDUnixnuToml.parse(existingToml)
            guard let nextArgs = parsed.entryArgs["macos-next"], !nextArgs.isEmpty else {
                throw OPDUnixnuTomlError.missingArgsLine("macos-next")
            }

            let suffixes = ["", ".adt", ".vroot", ".trustcache", ".gpuaddon"]
            var copied: [(URL, String)] = []
            for suf in suffixes {
                let src = uniDir.appendingPathComponent("Payloads/kernel-next.macho\(suf)")
                let dst = uniDir.appendingPathComponent("Payloads/kernel-stable.macho\(suf)")
                guard FileManager.default.fileExists(atPath: src.path) else {
                    throw OPDUpdaterSysError.invalidPackage("Missing next payload on ESP: \(src.lastPathComponent)")
                }
                let srcSha = try OPDOtaCrypto.sha256Hex(fileURL: src)
                try copyAtomicVerified(from: src, to: dst, expectedSha: srcSha)
                copied.append((dst, srcSha))
            }

            let patched = try OPDUnixnuToml.patchForPromoteStable(existingToml, stableArgs: nextArgs)
            let tomlTmp = uniDir.appendingPathComponent(".unixnu.toml.ota-tmp")
            try patched.write(to: tomlTmp, atomically: true, encoding: .utf8)
            if FileManager.default.fileExists(atPath: tomlURL.path) {
                try FileManager.default.removeItem(at: tomlURL)
            }
            try FileManager.default.moveItem(at: tomlTmp, to: tomlURL)

            for (dst, want) in copied {
                let actual = try OPDOtaCrypto.sha256Hex(fileURL: dst)
                guard actual == want else {
                    throw OPDUpdaterSysError.hashMismatch(dst.lastPathComponent, expected: want, actual: actual)
                }
            }
        }
        // Reset Boot Guard cell cleanly to non-pending
        _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.boot_guard_confirm", value: 2)
        return status()
    }

    public static func rollback() throws -> OPDUpdaterStatus {
        try OPDEspMountSession.withMountedESP(writable: true) { mnt in
            let uniDir = mnt.appendingPathComponent("EFI/UniXNU")
            let tomlURL = uniDir.appendingPathComponent("unixnu.toml")
            let existingToml = try String(contentsOf: tomlURL, encoding: .utf8)
            let patched = try OPDUnixnuToml.patchForRollback(existingToml)
            let tomlTmp = uniDir.appendingPathComponent(".unixnu.toml.ota-tmp")
            try patched.write(to: tomlTmp, atomically: true, encoding: .utf8)
            if FileManager.default.fileExists(atPath: tomlURL.path) {
                try FileManager.default.removeItem(at: tomlURL)
            }
            try FileManager.default.moveItem(at: tomlTmp, to: tomlURL)
        }
        // Clear pending companions if any so stable stays intact
        var state = OPDSystemProbe.loadState()
        if let p = state.pendingCommit {
            try? FileManager.default.removeItem(atPath: p.pendingDir)
            state.pendingCommit = nil
            try? OPDSystemProbe.saveState(state)
        }
        _ = OPDSystemProbe.writeSysctlInt("kern.opd2515.boot_guard_confirm", value: 2)
        return status()
    }
}

// MARK: - Root LaunchDaemon (`opd-updaterd`) Unix Socket Server + Peer CodeSign Verification

public final class OPDUpdaterDaemon {
    private static var running = true
    private static let opLock = NSLock()

    private static func verifyPeerAuthorized(_ fd: Int32) -> (isRoot: Bool, isTrustedApp: Bool) {
        var cred = xucred()
        var clen = socklen_t(MemoryLayout<xucred>.size)
        var isRoot = false
        if getsockopt(fd, SOL_LOCAL, LOCAL_PEERCRED, &cred, &clen) == 0 && cred.cr_version == XUCRED_VERSION {
            isRoot = (cred.cr_uid == 0)
        }
        if isRoot { return (true, true) }

        // Verify peer audit token against Team ID NCZGHKR266 + org.unixnu.OPDTouchControl
        var token = audit_token_t()
        var tlen = socklen_t(MemoryLayout<audit_token_t>.size)
        guard getsockopt(fd, SOL_LOCAL, LOCAL_PEERTOKEN, &token, &tlen) == 0 else {
            return (false, false)
        }
        let tokenData = withUnsafeBytes(of: token) { Data($0) }
        let attrs: NSDictionary = [kSecGuestAttributeAudit: tokenData]
        var code: SecCode?
        guard SecCodeCopyGuestWithAttributes(nil, attrs, [], &code) == errSecSuccess, let guest = code else {
            return (false, false)
        }
        let reqStr = "identifier \"\(OPDUpdaterConstants.trustedClientBundleID)\" and certificate leaf[subject.OU] = \"\(OPDUpdaterConstants.expectedTeamID)\""
        var req: SecRequirement?
        guard SecRequirementCreateWithString(reqStr as CFString, [], &req) == errSecSuccess, let requirement = req else {
            return (false, false)
        }
        let valid = SecCodeCheckValidity(guest, [], requirement) == errSecSuccess
        return (false, valid)
    }

    private static func writeLine(_ fd: Int32, _ data: Data) {
        var payload = data
        payload.append(UInt8(ascii: "\n"))
        payload.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            var off = 0
            while off < payload.count {
                let w = Darwin.write(fd, base.advanced(by: off), payload.count - off)
                if w <= 0 { break }
                off += w
            }
        }
    }

    private static func handleClient(_ fd: Int32) {
        defer { Darwin.close(fd) }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: 300, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var reqData = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while reqData.count < 65536 {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            reqData.append(buf, count: n)
            if buf[0..<n].contains(UInt8(ascii: "\n")) { break }
        }

        guard let obj = (try? JSONSerialization.jsonObject(with: reqData)) as? [String: Any],
              let cmd = obj["cmd"] as? String else {
            let err = OPDCommandEnvelope<String>(ok: false, command: "unknown", error: "bad_request")
            if let d = try? JSONEncoder().encode(err) { writeLine(fd, d) }
            return
        }

        let peer = verifyPeerAuthorized(fd)
        let isMutating = ["stage-next", "promote-stable", "rollback", "commit-pending", "update-companions", "init-builder", "reboot"].contains(cmd)
        if isMutating && !peer.isRoot && !peer.isTrustedApp {
            let err = OPDCommandEnvelope<String>(ok: false, command: cmd, error: "unauthorized", detail: "Peer failed NCZGHKR266 OPDTouchControl code-signature verification")
            if let d = try? JSONEncoder().encode(err) { writeLine(fd, d) }
            return
        }

        opLock.lock()
        defer { opLock.unlock() }

        let enc = JSONEncoder()
        do {
            switch cmd {
            case "status":
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "check":
                let ch = OPDOtaChannel(rawValue: (obj["channel"] as? String) ?? "stable") ?? .stable
                let localPath = obj["localPath"] as? String
                let ossOnly = (obj["ossOnly"] as? Bool) ?? false
                let res = try OPDUpdaterEngine.check(channel: ch, localPath: localPath, ossOnly: ossOnly)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: res)))
            case "stage-next":
                let ch = OPDOtaChannel(rawValue: (obj["channel"] as? String) ?? "stable") ?? .stable
                let rel = obj["release"] as? String
                let localPath = obj["localPath"] as? String
                let ossOnly = (obj["ossOnly"] as? Bool) ?? false
                _ = try OPDUpdaterEngine.stageNext(channel: ch, releaseTag: rel, localPath: localPath, ossOnly: ossOnly) { ev in
                    if let d = try? enc.encode(ev) { writeLine(fd, d) }
                }
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "promote-stable":
                _ = try OPDUpdaterEngine.promoteStable()
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "rollback":
                _ = try OPDUpdaterEngine.rollback()
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "commit-pending":
                _ = try OPDUpdaterEngine.commitPending()
                let st = OPDUpdaterEngine.status(daemonReachable: true)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: st)))
            case "init-builder":
                let ws = obj["workspace"] as? String
                let fwDir = obj["fwDir"] as? String
                let espDir = obj["espDir"] as? String
                let runtimeDir = obj["runtimeDir"] as? String
                let out = try OPDLocalBuilderBridge.initBuilder(workspace: ws, fwDir: fwDir, espDir: espDir, runtimeDir: runtimeDir)
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: out)))
            case "reboot":
                writeLine(fd, try enc.encode(OPDCommandEnvelope(ok: true, command: cmd, data: "rebooting")))
                DispatchQueue.global().asyncAfter(deadline: .now() + 0.4) {
                    _ = try? OPDProcessRunner.run("/sbin/reboot", [])
                }
            default:
                writeLine(fd, try enc.encode(OPDCommandEnvelope<String>(ok: false, command: cmd, error: "unknown_command")))
            }
        } catch {
            if let d = try? enc.encode(OPDCommandEnvelope<String>(ok: false, command: cmd, error: "operation_failed", detail: error.localizedDescription)) {
                writeLine(fd, d)
            }
        }
    }

    public static func runForever(socketPath: String = OPDUpdaterConstants.socketPath) throws -> Never {
        // Boot-time deferred atomic companion switch (or automatic rollback detection)
        do {
            let (action, _) = try OPDUpdaterEngine.commitPending()
            fputs("[opd-updaterd] startup commit-pending -> \(action)\n", stderr)
        } catch {
            fputs("[opd-updaterd] startup commit-pending failed: \(error.localizedDescription)\n", stderr)
        }

        signal(SIGPIPE, SIG_IGN)
        unlink(socketPath)

        let srv = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        guard srv >= 0 else {
            throw OPDUpdaterSysError.commandFailed("socket", errno, "AF_UNIX socket creation failed")
        }

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = socketPath.utf8CString
        let maxSunPath = MemoryLayout.size(ofValue: addr.sun_path)
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxSunPath) { dst in
                for i in 0..<min(pathBytes.count, maxSunPath - 1) {
                    dst[i] = pathBytes[i]
                }
            }
        }

        let bindRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.bind(srv, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        guard bindRc == 0 else {
            Darwin.close(srv)
            throw OPDUpdaterSysError.commandFailed("bind", errno, "Failed to bind \(socketPath)")
        }
        chmod(socketPath, 0o666)
        guard Darwin.listen(srv, 16) == 0 else {
            Darwin.close(srv)
            throw OPDUpdaterSysError.commandFailed("listen", errno, "Failed to listen on \(socketPath)")
        }
        fputs("[opd-updaterd] listening on \(socketPath) (Team \(OPDUpdaterConstants.expectedTeamID) peer-verified)\n", stderr)

        while running {
            let cfd = Darwin.accept(srv, nil, nil)
            if cfd < 0 { continue }
            DispatchQueue.global(qos: .userInitiated).async {
                handleClient(cfd)
            }
        }
        Darwin.close(srv)
        exit(0)
    }
}
