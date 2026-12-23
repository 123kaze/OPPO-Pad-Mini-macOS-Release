// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure zero-UI OTA Core Engine for OPPO Pad Mini (OPD2515) native macOS.
// Shared directly between:
//   - opd-updater / opd-updaterd CLI & root daemon
//   - OPDTouchControl.app ("系统更新" Liquid Glass UI)
//   - Gate C Mac host unit tests (tests/ota_updater_swift_test.swift)

import CryptoKit
import Foundation

public enum OPDUpdaterConstants {
    public static let githubRepo = "GuangYiDing/OPPO-Pad-Mini-macOS-Release"
    public static let githubReleasesAPI = "https://api.github.com/repos/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases"
    public static let updaterVersion = "2.0.1"
    public static let supportedSchemaVersion = 2
    public static let currentAbiEpoch = 1
    public static let expectedTeamID = "NCZGHKR266"
    public static let trustedClientBundleID = "org.unixnu.OPDTouchControl"
    public static let socketPath = "/var/run/org.unixnu.opdupdater.sock"
    public static let supportDir = "/Library/Application Support/OPDUpdater"
    public static let pendingDirName = "pending"
    public static let stateFileName = "state.json"
    public static let efiVersionFileName = "efi_version.txt"
    public static let defaultLeaseSeconds: Int32 = 120
    public static let maxLeaseSeconds: Int32 = 180
    // Offline-generated Ed25519 public key (private key stored offline in gitignored capture/.ota_keys/)
    public static let defaultPublicKeyHex = "04b9d0d688a26abfcf2045794579697050623766800efe10643abd02779ecf1c"
    // Canonical VROOTC01 content digest for pinned macOS 27.3 (26C5035r) OS/SystemOS/App root windows
    public static let pinned26C5035rRootContentSha256 = "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1"
    // Known maintainer-signed VROOTB01 bundle SHA-256 published in legacy v0.5.0/v0.5.1 manifests,
    // cryptographically proven to carry pinned26C5035rRootContentSha256
    public static let pinnedOfficial26C5035rVrootSha256 = "51a95d311f3d4174cb2aed739a45c3eb466b995d8d89a98d4fe26f65f3f1d620"
}

public enum OPDOtaChannel: String, Codable, CaseIterable, Sendable {
    case stable
    case prerelease
}

public enum OPDBreakingLevel: String, Codable, Sendable {
    case none
    case companion
    case efi
    case rootVroot = "root_vroot"
}

public struct OPDOtaFirmwareRequirement: Codable, Equatable, Sendable {
    public var path: String
    public var sha256: String
    public var label: String

    public init(path: String, sha256: String, label: String) {
        self.path = path
        self.sha256 = sha256
        self.label = label
    }
}

public struct OPDOtaComponent: Codable, Equatable, Sendable {
    public var id: String
    public var espRelpath: String
    public var stableRelpath: String
    public var assetName: String
    public var size: UInt64
    public var sha256: String
    public var required: Bool

    enum CodingKeys: String, CodingKey {
        case id
        case espRelpath = "esp_relpath"
        case stableRelpath = "stable_relpath"
        case assetName = "asset_name"
        case size
        case sha256
        case required
    }

    public init(id: String, espRelpath: String, stableRelpath: String, assetName: String, size: UInt64, sha256: String, required: Bool = true) {
        self.id = id
        self.espRelpath = espRelpath
        self.stableRelpath = stableRelpath
        self.assetName = assetName
        self.size = size
        self.sha256 = sha256
        self.required = required
    }
}

public struct OPDOtaCompanion: Codable, Equatable, Sendable {
    public var id: String
    public var bundleId: String
    public var installPath: String
    public var assetName: String
    public var size: UInt64
    public var sha256: String
    public var teamId: String

    enum CodingKeys: String, CodingKey {
        case id
        case bundleId = "bundle_id"
        case installPath = "install_path"
        case assetName = "asset_name"
        case size
        case sha256
        case teamId = "team_id"
    }

    public init(id: String, bundleId: String, installPath: String, assetName: String, size: UInt64, sha256: String, teamId: String = OPDUpdaterConstants.expectedTeamID) {
        self.id = id
        self.bundleId = bundleId
        self.installPath = installPath
        self.assetName = assetName
        self.size = size
        self.sha256 = sha256
        self.teamId = teamId
    }
}

public struct OPDOtaSourceBuild: Codable, Equatable, Sendable {
    public var repoUrl: String
    public var ref: String
    public var commit: String
    public var sourceTarballAsset: String
    public var sourceTarballSha256: String
    public var sourceTarballSize: UInt64
    public var unixnuForkUrl: String
    public var unixnuCommit: String
    public var kernelArgs: String
    public var requiresLocalFirmwarePins: [String]

    enum CodingKeys: String, CodingKey {
        case repoUrl = "repo_url"
        case ref
        case commit
        case sourceTarballAsset = "source_tarball_asset"
        case sourceTarballSha256 = "source_tarball_sha256"
        case sourceTarballSize = "source_tarball_size"
        case unixnuForkUrl = "unixnu_fork_url"
        case unixnuCommit = "unixnu_commit"
        case kernelArgs = "kernel_args"
        case requiresLocalFirmwarePins = "requires_local_firmware_pins"
    }

    public init(
        repoUrl: String = "",
        ref: String = "",
        commit: String = "",
        sourceTarballAsset: String,
        sourceTarballSha256: String,
        sourceTarballSize: UInt64,
        unixnuForkUrl: String = "",
        unixnuCommit: String = "",
        kernelArgs: String = "",
        requiresLocalFirmwarePins: [String] = []
    ) {
        self.repoUrl = repoUrl
        self.ref = ref
        self.commit = commit
        self.sourceTarballAsset = sourceTarballAsset
        self.sourceTarballSha256 = sourceTarballSha256
        self.sourceTarballSize = sourceTarballSize
        self.unixnuForkUrl = unixnuForkUrl
        self.unixnuCommit = unixnuCommit
        self.kernelArgs = kernelArgs
        self.requiresLocalFirmwarePins = requiresLocalFirmwarePins
    }
}

public struct OPDLocalBuilderCheck: Codable, Equatable, Sendable {
    public var ready: Bool
    public var detail: String
    public var remediation: String

    public init(ready: Bool, detail: String = "", remediation: String = "") {
        self.ready = ready
        self.detail = detail
        self.remediation = remediation
    }
}

public struct OPDOtaManifest: Codable, Equatable, Sendable {
    public var schemaVersion: Int
    public var otaMode: String?
    public var release: String
    public var channel: String
    public var publishedAt: String
    public var gitSha: String
    public var abiEpoch: Int
    public var breakingLevel: String
    public var minUpdaterVersion: String
    public var minEfiVersion: String
    public var requiredRootVrootSha256: String
    public var requiredRootContentSha256: String?
    public var requiredFirmware: [OPDOtaFirmwareRequirement]
    public var kernelArgs: String
    public var changelogMd: String
    public var components: [OPDOtaComponent]
    public var companions: [OPDOtaCompanion]
    public var sourceBuild: OPDOtaSourceBuild?

    enum CodingKeys: String, CodingKey {
        case schemaVersion = "schema_version"
        case otaMode = "ota_mode"
        case release
        case channel
        case publishedAt = "published_at"
        case gitSha = "git_sha"
        case abiEpoch = "abi_epoch"
        case breakingLevel = "breaking_level"
        case minUpdaterVersion = "min_updater_version"
        case minEfiVersion = "min_efi_version"
        case requiredRootVrootSha256 = "required_root_vroot_sha256"
        case requiredRootContentSha256 = "required_root_content_sha256"
        case requiredFirmware = "required_firmware"
        case kernelArgs = "kernel_args"
        case changelogMd = "changelog_md"
        case components
        case companions
        case sourceBuild = "source_build"
    }

    public init(
        schemaVersion: Int = 1,
        otaMode: String? = nil,
        release: String,
        channel: String = "stable",
        publishedAt: String = "",
        gitSha: String = "",
        abiEpoch: Int = 1,
        breakingLevel: String = "none",
        minUpdaterVersion: String = "1.0.0",
        minEfiVersion: String = "",
        requiredRootVrootSha256: String = "",
        requiredRootContentSha256: String? = nil,
        requiredFirmware: [OPDOtaFirmwareRequirement] = [],
        kernelArgs: String = "",
        changelogMd: String = "",
        components: [OPDOtaComponent] = [],
        companions: [OPDOtaCompanion] = [],
        sourceBuild: OPDOtaSourceBuild? = nil
    ) {
        self.schemaVersion = schemaVersion
        self.otaMode = otaMode
        self.release = release
        self.channel = channel
        self.publishedAt = publishedAt
        self.gitSha = gitSha
        self.abiEpoch = abiEpoch
        self.breakingLevel = breakingLevel
        self.minUpdaterVersion = minUpdaterVersion
        self.minEfiVersion = minEfiVersion
        self.requiredRootVrootSha256 = requiredRootVrootSha256
        self.requiredRootContentSha256 = requiredRootContentSha256
        self.requiredFirmware = requiredFirmware
        self.kernelArgs = kernelArgs
        self.changelogMd = changelogMd
        self.components = components
        self.companions = companions
        self.sourceBuild = sourceBuild
    }
}

public struct OPDBuildInfo: Codable, Equatable, Sendable {
    public var release: String
    public var git: String
    public var abi: String
    public var boot: String
    public var vroot: String
    public var vrootContent: String
    public var espFound: Bool
    public var espRw: Bool
    public var raw: String

    enum CodingKeys: String, CodingKey {
        case release, git, abi, boot, vroot, vrootContent, espFound, espRw, raw
    }

    public init(
        release: String = "unknown",
        git: String = "unknown",
        abi: String = "v1",
        boot: String = "ramdisk",
        vroot: String = "none",
        vrootContent: String = "none",
        espFound: Bool = false,
        espRw: Bool = false,
        raw: String = ""
    ) {
        self.release = release
        self.git = git
        self.abi = abi
        self.boot = boot
        self.vroot = vroot
        self.vrootContent = vrootContent
        self.espFound = espFound
        self.espRw = espRw
        self.raw = raw
    }

    public init(from decoder: Decoder) throws {
        let c = try decoder.container(keyedBy: CodingKeys.self)
        self.release = try c.decodeIfPresent(String.self, forKey: .release) ?? "unknown"
        self.git = try c.decodeIfPresent(String.self, forKey: .git) ?? "unknown"
        self.abi = try c.decodeIfPresent(String.self, forKey: .abi) ?? "v1"
        self.boot = try c.decodeIfPresent(String.self, forKey: .boot) ?? "ramdisk"
        self.vroot = try c.decodeIfPresent(String.self, forKey: .vroot) ?? "none"
        self.vrootContent = try c.decodeIfPresent(String.self, forKey: .vrootContent) ?? "none"
        self.espFound = try c.decodeIfPresent(Bool.self, forKey: .espFound) ?? false
        self.espRw = try c.decodeIfPresent(Bool.self, forKey: .espRw) ?? false
        self.raw = try c.decodeIfPresent(String.self, forKey: .raw) ?? ""
    }

    public static func parse(_ raw: String) -> OPDBuildInfo {
        var info = OPDBuildInfo(raw: raw)
        let tokens = raw.split(whereSeparator: { $0.isWhitespace })
        for tok in tokens {
            let parts = tok.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let k = String(parts[0])
            let v = String(parts[1])
            switch k {
            case "release":       info.release = v
            case "git":           info.git = v
            case "sha":           if info.git == "unknown" { info.git = v }
            case "abi":           info.abi = v
            case "boot":          info.boot = v
            case "vroot":         info.vroot = v
            case "vroot_content": info.vrootContent = v
            case "esp_found":     info.espFound = (v == "1")
            case "esp_rw":        info.espRw = (v == "1")
            default: break
            }
        }
        return info
    }
}

public struct OPDBootGuardInfo: Codable, Equatable, Sendable {
    public var sdamOk: Bool
    public var state: String
    public var slot: String
    public var pending: Bool
    public var fails: Int
    public var tripped: Bool
    public var confirmed: Bool
    public var raw: String

    public init(
        sdamOk: Bool = false,
        state: String = "empty",
        slot: String = "none",
        pending: Bool = false,
        fails: Int = 0,
        tripped: Bool = false,
        confirmed: Bool = false,
        raw: String = ""
    ) {
        self.sdamOk = sdamOk
        self.state = state
        self.slot = slot
        self.pending = pending
        self.fails = fails
        self.tripped = tripped
        self.confirmed = confirmed
        self.raw = raw
    }

    public static func parse(_ raw: String) -> OPDBootGuardInfo {
        var info = OPDBootGuardInfo(raw: raw)
        for tok in raw.split(whereSeparator: { $0.isWhitespace }) {
            let parts = tok.split(separator: "=", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let k = String(parts[0])
            let v = String(parts[1])
            switch k {
            case "sdam":      info.sdamOk = (v == "1")
            case "state":     info.state = v
            case "slot":      info.slot = v
            case "pending":   info.pending = (v == "1")
            case "fails":     info.fails = Int(v) ?? 0
            case "tripped":   info.tripped = (v == "1")
            case "confirmed": info.confirmed = (v == "1")
            default: break
            }
        }
        return info
    }
}

public enum OPDBlockerCode: String, Codable, Sendable {
    case ramdiskBoot = "ramdisk_boot"
    case espNotFound = "esp_not_found"
    case schemaUnsupported = "schema_unsupported"
    case abiEpochMismatch = "abi_epoch_mismatch"
    case updaterTooOld = "updater_too_old"
    case efiVersionTooOld = "efi_version_too_old"
    case rootVrootMismatch = "root_vroot_mismatch"
    case missingFirmware = "missing_firmware"
    case breakingLevelUnsupported = "breaking_level_unsupported"
    case invalidSignature = "invalid_signature"
    case noNextCanaryConfirmed = "no_next_canary_confirmed"
    case builderNotReady = "builder_not_ready"
}

public struct OPDGateBlocker: Codable, Equatable, Sendable, Identifiable {
    public var id: String { "\(code.rawValue):\(title)" }
    public var code: OPDBlockerCode
    public var title: String
    public var detail: String
    public var remediation: String

    public init(code: OPDBlockerCode, title: String, detail: String, remediation: String) {
        self.code = code
        self.title = title
        self.detail = detail
        self.remediation = remediation
    }
}

public struct OPDDiffPlanItem: Codable, Equatable, Sendable, Identifiable {
    public var id: String
    public var kind: String // "component" | "companion"
    public var assetName: String
    public var espRelpath: String
    public var size: UInt64
    public var sha256: String
    public var action: String // "download" | "reuse_local" | "skip_installed"

    public init(id: String, kind: String, assetName: String, espRelpath: String, size: UInt64, sha256: String, action: String) {
        self.id = id
        self.kind = kind
        self.assetName = assetName
        self.espRelpath = espRelpath
        self.size = size
        self.sha256 = sha256
        self.action = action
    }
}

public struct OPDDiffPlan: Codable, Equatable, Sendable {
    public var items: [OPDDiffPlanItem]
    public var totalBytes: UInt64
    public var downloadBytes: UInt64
    public var reusedBytes: UInt64
    public var skippedCount: Int

    public init(items: [OPDDiffPlanItem], totalBytes: UInt64, downloadBytes: UInt64, reusedBytes: UInt64, skippedCount: Int) {
        self.items = items
        self.totalBytes = totalBytes
        self.downloadBytes = downloadBytes
        self.reusedBytes = reusedBytes
        self.skippedCount = skippedCount
    }
}

public struct OPDPendingCommitRecord: Codable, Equatable, Sendable {
    public var release: String
    public var gitSha: String
    public var stagedAt: String
    public var pendingDir: String
    public var companions: [OPDOtaCompanion]

    public init(release: String, gitSha: String, stagedAt: String, pendingDir: String, companions: [OPDOtaCompanion]) {
        self.release = release
        self.gitSha = gitSha
        self.stagedAt = stagedAt
        self.pendingDir = pendingDir
        self.companions = companions
    }
}

public struct OPDRollbackRecord: Codable, Equatable, Sendable {
    public var failedRelease: String
    public var failedGitSha: String
    public var detectedAt: String
    public var fails: Int
    public var tripped: Bool
    public var reason: String

    public init(failedRelease: String, failedGitSha: String, detectedAt: String, fails: Int, tripped: Bool, reason: String) {
        self.failedRelease = failedRelease
        self.failedGitSha = failedGitSha
        self.detectedAt = detectedAt
        self.fails = fails
        self.tripped = tripped
        self.reason = reason
    }
}

public struct OPDUpdaterPersistentState: Codable, Equatable, Sendable {
    public var pendingCommit: OPDPendingCommitRecord?
    public var lastRollback: OPDRollbackRecord?
    public var lastCommittedRelease: String?
    public var lastCommittedGitSha: String?
    public var installedCompanionSha256: [String: String]

    public init(
        pendingCommit: OPDPendingCommitRecord? = nil,
        lastRollback: OPDRollbackRecord? = nil,
        lastCommittedRelease: String? = nil,
        lastCommittedGitSha: String? = nil,
        installedCompanionSha256: [String: String] = [:]
    ) {
        self.pendingCommit = pendingCommit
        self.lastRollback = lastRollback
        self.lastCommittedRelease = lastCommittedRelease
        self.lastCommittedGitSha = lastCommittedGitSha
        self.installedCompanionSha256 = installedCompanionSha256
    }
}

public struct OPDUpdaterStatus: Codable, Equatable, Sendable {
    public var updaterVersion: String
    public var daemonReachable: Bool
    public var buildInfo: OPDBuildInfo
    public var bootGuard: OPDBootGuardInfo
    public var efiVersion: String
    public var currentSlot: String // "stable" | "next" | "ramdisk" | "unknown"
    public var defaultEntry: String
    public var fallbackEntry: String
    public var maxFailures: Int
    public var espDevice: String
    public var canPromoteStable: Bool
    public var pendingCommit: OPDPendingCommitRecord?
    public var lastRollback: OPDRollbackRecord?
    public var installedComponentSha256: [String: String]

    public init(
        updaterVersion: String = OPDUpdaterConstants.updaterVersion,
        daemonReachable: Bool = false,
        buildInfo: OPDBuildInfo = OPDBuildInfo(),
        bootGuard: OPDBootGuardInfo = OPDBootGuardInfo(),
        efiVersion: String = "",
        currentSlot: String = "unknown",
        defaultEntry: String = "",
        fallbackEntry: String = "",
        maxFailures: Int = 0,
        espDevice: String = "",
        canPromoteStable: Bool = false,
        pendingCommit: OPDPendingCommitRecord? = nil,
        lastRollback: OPDRollbackRecord? = nil,
        installedComponentSha256: [String: String] = [:]
    ) {
        self.updaterVersion = updaterVersion
        self.daemonReachable = daemonReachable
        self.buildInfo = buildInfo
        self.bootGuard = bootGuard
        self.efiVersion = efiVersion
        self.currentSlot = currentSlot
        self.defaultEntry = defaultEntry
        self.fallbackEntry = fallbackEntry
        self.maxFailures = maxFailures
        self.espDevice = espDevice
        self.canPromoteStable = canPromoteStable
        self.pendingCommit = pendingCommit
        self.lastRollback = lastRollback
        self.installedComponentSha256 = installedComponentSha256
    }
}

public struct OPDCheckResult: Codable, Equatable, Sendable {
    public var source: String // "github_releases" | "local_opdpkg" | "local_bootimg"
    public var releaseTag: String
    public var signatureVerified: Bool
    public var updateAvailable: Bool
    public var canInstall: Bool
    public var manifest: OPDOtaManifest
    public var blockers: [OPDGateBlocker]
    public var diffPlan: OPDDiffPlan
    public var assetUrls: [String: String]

    public init(
        source: String,
        releaseTag: String,
        signatureVerified: Bool,
        updateAvailable: Bool,
        canInstall: Bool,
        manifest: OPDOtaManifest,
        blockers: [OPDGateBlocker],
        diffPlan: OPDDiffPlan,
        assetUrls: [String: String] = [:]
    ) {
        self.source = source
        self.releaseTag = releaseTag
        self.signatureVerified = signatureVerified
        self.updateAvailable = updateAvailable
        self.canInstall = canInstall
        self.manifest = manifest
        self.blockers = blockers
        self.diffPlan = diffPlan
        self.assetUrls = assetUrls
    }
}

public struct OPDProgressEvent: Codable, Equatable, Sendable {
    public var type: String
    public var stage: String
    public var message: String
    public var fraction: Double
    public var bytesDone: UInt64
    public var bytesTotal: UInt64

    public init(stage: String, message: String, fraction: Double, bytesDone: UInt64 = 0, bytesTotal: UInt64 = 0) {
        self.type = "progress"
        self.stage = stage
        self.message = message
        self.fraction = min(max(fraction, 0.0), 1.0)
        self.bytesDone = bytesDone
        self.bytesTotal = bytesTotal
    }
}

public struct OPDCommandEnvelope<T: Codable>: Codable {
    public var ok: Bool
    public var command: String
    public var data: T?
    public var error: String?
    public var detail: String?

    public init(ok: Bool, command: String, data: T? = nil, error: String? = nil, detail: String? = nil) {
        self.ok = ok
        self.command = command
        self.data = data
        self.error = error
        self.detail = detail
    }
}

// MARK: - Cryptography (Native Apple CryptoKit Ed25519 + SHA-256)

public enum OPDOtaCrypto {
    public static func hexToData(_ hex: String) -> Data? {
        let clean = hex.trimmingCharacters(in: .whitespacesAndNewlines)
        guard clean.count % 2 == 0, !clean.isEmpty else { return nil }
        var out = Data()
        out.reserveCapacity(clean.count / 2)
        var idx = clean.startIndex
        while idx < clean.endIndex {
            let next = clean.index(idx, offsetBy: 2)
            guard let byte = UInt8(clean[idx..<next], radix: 16) else { return nil }
            out.append(byte)
            idx = next
        }
        return out
    }

    public static func dataToHex(_ data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    public static func decodeSignature(_ raw: Data) -> Data? {
        if raw.count == 64 { return raw }
        if let str = String(data: raw, encoding: .utf8) {
            let trimmed = str.trimmingCharacters(in: .whitespacesAndNewlines)
            if trimmed.count == 128, let hex = hexToData(trimmed), hex.count == 64 {
                return hex
            }
            if let b64 = Data(base64Encoded: trimmed, options: .ignoreUnknownCharacters), b64.count == 64 {
                return b64
            }
        }
        return nil
    }

    public static func verifyEd25519(
        manifestData: Data,
        signatureData: Data,
        publicKeyHex: String = OPDUpdaterConstants.defaultPublicKeyHex
    ) -> Bool {
        guard let keyData = hexToData(publicKeyHex), keyData.count == 32,
              let sig = decodeSignature(signatureData), sig.count == 64 else {
            return false
        }
        guard let pubKey = try? Curve25519.Signing.PublicKey(rawRepresentation: keyData) else {
            return false
        }
        return pubKey.isValidSignature(sig, for: manifestData)
    }

    public static func sha256Hex(data: Data) -> String {
        let digest = SHA256.hash(data: data)
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    public static func sha256Hex(fileURL: URL) throws -> String {
        let fh = try FileHandle(forReadingFrom: fileURL)
        defer { try? fh.close() }
        var hasher = SHA256()
        while true {
            let chunk = try fh.read(upToCount: 1 << 20) ?? Data()
            if chunk.isEmpty { break }
            hasher.update(data: chunk)
        }
        let digest = hasher.finalize()
        return digest.map { String(format: "%02x", $0) }.joined()
    }
}

// MARK: - Canonical VerifiedRoot Content Digest (VROOTC01)

public enum OPDVrootBundle {
    public static let maxPolicies = 16
    public static let headerBytes = 160
    public static let signatureBytes = 384
    public static let signedHeaderBytes = headerBytes + signatureBytes // 544 B
    public static let contentPrefixBytes = 120
    public static let blockBytes: UInt64 = 4096
    public static let volumeUuidOffset = 40
    public static let volumeUuidBytes = 16

    /// Computes canonical VROOTC01 SHA-256 over a serialized VROOTB01 bundle (`kernel.macho.vroot`),
    /// excluding per-installation RSA-3072 `key_sha256`, `generation`, and `signature`.
    /// Must match `Opd2515RootPoliciesProto.h` and `prepare_runtime_inputs.py` byte-for-byte.
    public static func contentSha256Hex(bundleData: Data) -> String? {
        return bundleData.withUnsafeBytes { raw -> String? in
            let n = raw.count
            guard n >= 32 else { return nil }
            let buf = raw.bindMemory(to: UInt8.self)

            func read32Le(_ off: Int) -> UInt32 {
                UInt32(buf[off]) |
                (UInt32(buf[off + 1]) << 8) |
                (UInt32(buf[off + 2]) << 16) |
                (UInt32(buf[off + 3]) << 24)
            }
            func read64Le(_ off: Int) -> UInt64 {
                var v: UInt64 = 0
                for i in 0..<8 { v |= UInt64(buf[off + i]) << UInt64(i * 8) }
                return v
            }
            func matchesMagic(_ off: Int, _ expected: [UInt8]) -> Bool {
                for i in 0..<expected.count {
                    if buf[off + i] != expected[i] { return false }
                }
                return true
            }

            let bundleMagic: [UInt8] = [0x56, 0x52, 0x4f, 0x4f, 0x54, 0x42, 0x30, 0x31] // "VROOTB01"
            let policyMagic: [UInt8] = [0x56, 0x52, 0x4f, 0x4f, 0x54, 0x30, 0x31, 0x00] // "VROOT01\0"
            guard matchesMagic(0, bundleMagic),
                  read64Le(8) == 1,
                  read64Le(24) == UInt64(n) else {
                return nil
            }
            let count64 = read64Le(16)
            guard count64 >= 1, count64 <= UInt64(maxPolicies) else { return nil }
            let count = Int(count64)
            let tableEnd = 32 + count * 16
            guard tableEnd <= n else { return nil }

            var entries: [(uuid: Data, prefix: Data)] = []
            entries.reserveCapacity(count)
            var cursor = tableEnd
            for i in 0..<count {
                let off64 = read64Le(32 + i * 16)
                let sz64 = read64Le(40 + i * 16)
                guard off64 == UInt64(cursor),
                      sz64 >= UInt64(signedHeaderBytes),
                      sz64 <= UInt64(n - cursor) else {
                    return nil
                }
                let p = cursor
                guard matchesMagic(p, policyMagic),
                      read32Le(p + 8) == 1,
                      read32Le(p + 12) == UInt32(headerBytes),
                      read32Le(p + 16) == UInt32(blockBytes),
                      read32Le(p + 20) == 0 else {
                    return nil
                }
                let imageBytes = read64Le(p + 24)
                let blocks = read64Le(p + 32)
                guard imageBytes > 0 else { return nil }
                let expectedBlocks = (imageBytes / blockBytes) + (imageBytes % blockBytes != 0 ? 1 : 0)
                guard blocks == expectedBlocks else { return nil }
                if sz64 != UInt64(signedHeaderBytes) {
                    let maxFullBlocks = (UInt64.max - UInt64(signedHeaderBytes)) / 32
                    guard blocks <= maxFullBlocks, sz64 == UInt64(signedHeaderBytes) + blocks * 32 else {
                        return nil
                    }
                }
                let prefix = Data(bytes: raw.baseAddress!.advanced(by: p), count: contentPrefixBytes)
                let uuid = Data(bytes: raw.baseAddress!.advanced(by: p + volumeUuidOffset), count: volumeUuidBytes)
                entries.append((uuid: uuid, prefix: prefix))
                cursor += Int(sz64)
            }
            guard cursor == n else { return nil }

            entries.sort { $0.uuid.lexicographicallyPrecedes($1.uuid) }
            for i in 1..<entries.count {
                if entries[i - 1].uuid == entries[i].uuid { return nil }
            }

            var hasher = SHA256()
            hasher.update(data: Data("VROOTC01".utf8))
            var countLe = UInt32(count).littleEndian
            withUnsafeBytes(of: &countLe) { hasher.update(bufferPointer: $0) }
            for e in entries {
                hasher.update(data: e.prefix)
            }
            let digest = hasher.finalize()
            return digest.map { String(format: "%02x", $0) }.joined()
        }
    }

    public static func contentSha256Hex(fileURL: URL) -> String? {
        guard let attrs = try? FileManager.default.attributesOfItem(atPath: fileURL.path),
              let sz = (attrs[.size] as? NSNumber)?.uint64Value,
              sz >= 32, sz <= 128 * 1024 * 1024,
              let data = try? Data(contentsOf: fileURL) else {
            return nil
        }
        return contentSha256Hex(bundleData: data)
    }
}

// MARK: - SemVer & Version Comparison

public enum OPDSemVer {
    public struct Parsed: Comparable, Equatable {
        public let major: Int
        public let minor: Int
        public let patch: Int
        public let prerelease: String?

        public static func < (lhs: Parsed, rhs: Parsed) -> Bool {
            if lhs.major != rhs.major { return lhs.major < rhs.major }
            if lhs.minor != rhs.minor { return lhs.minor < rhs.minor }
            if lhs.patch != rhs.patch { return lhs.patch < rhs.patch }
            switch (lhs.prerelease, rhs.prerelease) {
            case (nil, nil): return false
            case (nil, .some): return false
            case (.some, nil): return true
            case (.some(let a), .some(let b)): return a.localizedStandardCompare(b) == .orderedAscending
            }
        }
    }

    public static func parse(_ raw: String) -> Parsed? {
        var s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.hasPrefix("v") || s.hasPrefix("V") {
            s.removeFirst()
        }
        let mainAndPre = s.split(separator: "-", maxSplits: 1)
        let nums = mainAndPre[0].split(separator: ".")
        guard !nums.isEmpty, let maj = Int(nums[0]) else { return nil }
        let min = nums.count > 1 ? (Int(nums[1]) ?? 0) : 0
        let pat = nums.count > 2 ? (Int(nums[2]) ?? 0) : 0
        let pre = mainAndPre.count > 1 ? String(mainAndPre[1]) : nil
        return Parsed(major: maj, minor: min, patch: pat, prerelease: pre)
    }

    /// Returns -1 if a < b, 0 if a == b, +1 if a > b.
    public static func compare(_ a: String, _ b: String) -> Int {
        if let pa = parse(a), let pb = parse(b) {
            if pa < pb { return -1 }
            if pb < pa { return 1 }
            return 0
        }
        let ord = a.localizedStandardCompare(b)
        switch ord {
        case .orderedAscending: return -1
        case .orderedDescending: return 1
        case .orderedSame: return 0
        }
    }
}

// MARK: - Breaking-Change Hard Gates

public enum OPDBreakingGate {
    public static func efiSatisfies(current: String, required: String) -> Bool {
        let req = required.trimmingCharacters(in: .whitespacesAndNewlines)
        if req.isEmpty { return true }
        let cur = current.trimmingCharacters(in: .whitespacesAndNewlines)
        if cur.isEmpty { return false }
        if cur == req { return true }
        // Support comma-separated capability tags like "0x3d,0x3e-74ed59f" or semver
        if let pCur = OPDSemVer.parse(cur), let pReq = OPDSemVer.parse(req) {
            return pCur >= pReq
        }
        return cur.contains(req)
    }

    public static func evaluate(
        manifest: OPDOtaManifest,
        buildInfo: OPDBuildInfo,
        efiVersion: String,
        updaterVersion: String = OPDUpdaterConstants.updaterVersion,
        currentAbiEpoch: Int = OPDUpdaterConstants.currentAbiEpoch,
        firmwareVerifier: (OPDOtaFirmwareRequirement) -> (exists: Bool, shaMatches: Bool),
        allowRamdiskCheckOnly: Bool = false,
        builderVerifier: ((OPDOtaSourceBuild) -> OPDLocalBuilderCheck)? = nil,
        ossOnly: Bool = false,
        rootContentDigestProvider: (() -> String?)? = nil
    ) -> [OPDGateBlocker] {
        var blockers: [OPDGateBlocker] = []

        if manifest.schemaVersion < 1 || manifest.schemaVersion > OPDUpdaterConstants.supportedSchemaVersion {
            blockers.append(OPDGateBlocker(
                code: .schemaUnsupported,
                title: "清单协议版本不兼容 (schema v\(manifest.schemaVersion))",
                detail: "当前更新器仅支持 schema_version 1..\(OPDUpdaterConstants.supportedSchemaVersion)。",
                remediation: "请先升级 OPPO Pad 控制中心与 opd-updater 至最新版本。"
            ))
        }

        if manifest.abiEpoch != currentAbiEpoch {
            blockers.append(OPDGateBlocker(
                code: .abiEpochMismatch,
                title: "内核/用户态 ABI 世代不匹配 (epoch \(manifest.abiEpoch) ≠ \(currentAbiEpoch))",
                detail: "目标版本包含跨代 ABI 变更，不可通过增量 OTA 直接原地切换。",
                remediation: "请按升级指南通过电脑端完整刷入引导与系统镜像。"
            ))
        }

        if OPDSemVer.compare(updaterVersion, manifest.minUpdaterVersion) < 0 {
            blockers.append(OPDGateBlocker(
                code: .updaterTooOld,
                title: "更新器版本过低 (需 >= \(manifest.minUpdaterVersion))",
                detail: "当前 opd-updater 为 v\(updaterVersion)，无法安全处理目标版本格式。",
                remediation: "请先安装新版 OPPO Pad 控制中心（含 opd-updater）后再试。"
            ))
        }

        let isCompanionOnlyOss = (manifest.otaMode == "oss_only" && manifest.sourceBuild == nil && manifest.components.isEmpty)
        let skipEspGates = allowRamdiskCheckOnly || isCompanionOnlyOss || (ossOnly && (buildInfo.boot != "esp" || !buildInfo.espFound))
        if !skipEspGates {
            if buildInfo.boot != "esp" {
                blockers.append(OPDGateBlocker(
                    code: .ramdiskBoot,
                    title: "当前为电脑联机 RAMDisk 启动",
                    detail: "系统当前通过 fastboot boot 内存盘运行，并非从物理 p17 unixnu_esp 脱线启动。",
                    remediation: "请拔掉数据线并重启进入脱线双系统（p17 unixnu_esp）后再执行免电脑 OTA 更新。"
                ))
            }
            if !buildInfo.espFound {
                blockers.append(OPDGateBlocker(
                    code: .espNotFound,
                    title: "未检测到受控 p17 unixnu_esp 分区",
                    detail: "内核启动未校验通过 LUN0 unixnu_esp（需 0700 Basic Data + 256MiB..1GiB + FAT32）。",
                    remediation: "请先参照 docs/DUALBOOT_GUIDE.md 创建并初始化 p17 unixnu_esp 双槽分区。"
                ))
            }
        }

        if !skipEspGates && !efiSatisfies(current: efiVersion, required: manifest.minEfiVersion) {
            blockers.append(OPDGateBlocker(
                code: .efiVersionTooOld,
                title: "UEFI / efisp 引导版本过低 (需 \(manifest.minEfiVersion))",
                detail: "当前检测到的引导版本为「\(efiVersion.isEmpty ? "未知" : efiVersion)」。",
                remediation: "请先按 docs/UPGRADE_GUIDE.md 更新 efisp / UniXNU.efi 后再进行 OTA。"
            ))
        }

        func normalizedDigest(_ s: String?) -> String {
            let t = (s ?? "").trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
            return (t.isEmpty || t == "none") ? "" : t
        }

        let explicitReqContent = normalizedDigest(manifest.requiredRootContentSha256)
        let reqVroot = normalizedDigest(manifest.requiredRootVrootSha256)
        // Legacy v0.5.0/v0.5.1 manifests omitted required_root_content_sha256; map ONLY the known
        // maintainer-signed 26C5035r VROOTB01 bundle hash to its proven VROOTC01 content digest.
        let mappedLegacyReqContent = (explicitReqContent.isEmpty && reqVroot == OPDUpdaterConstants.pinnedOfficial26C5035rVrootSha256)
            ? OPDUpdaterConstants.pinned26C5035rRootContentSha256
            : ""
        let reqContent = !explicitReqContent.isEmpty ? explicitReqContent : mappedLegacyReqContent
        if !ossOnly && (!reqContent.isEmpty || !reqVroot.isEmpty) {
            let curVroot = normalizedDigest(buildInfo.vroot)
            var liveContent = normalizedDigest(buildInfo.vrootContent)
            if liveContent.isEmpty, let provider = rootContentDigestProvider {
                liveContent = normalizedDigest(provider())
            }

            if !reqContent.isEmpty {
                // Prefer canonical content digest (VROOTC01): immune to per-installation RSA-3072 owner keys.
                let contentMatches = !liveContent.isEmpty && liveContent == reqContent
                let legacyExactMatches = liveContent.isEmpty && !reqVroot.isEmpty && !curVroot.isEmpty && curVroot == reqVroot
                if !contentMatches && !legacyExactMatches {
                    if liveContent.isEmpty && !curVroot.isEmpty {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: "未能读取本机 p16 根盘内容摘要 (vroot_content)",
                            detail: "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，但当前旧版内核未上报 vroot_content，且本次只读检查未能挂载 p17 校验当前槽位 .vroot（本机签名指纹为 \(String(curVroot.prefix(16)))…）。",
                            remediation: "无需重刷 p16 根盘！请先点击上方「一键升级守护进程」升级/连接 root 后台服务 opd-updaterd（或在终端运行 sudo opd-updater check）后再重试。"
                        ))
                    } else {
                        let detail: String
                        if liveContent.isEmpty {
                            detail = "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，但当前内核未提供 vroot_content 且未能从 p17 校验当前槽位 .vroot。"
                        } else {
                            detail = "此更新要求 p16 根盘内容摘要 (vroot_content) 为 \(String(reqContent.prefix(16)))…，当前设备为 \(String(liveContent.prefix(16)))…（与本机 RSA-3072 签名密钥无关，说明 p16 根盘镜像内容不同）。"
                        }
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: "p16 根盘 (VerifiedRoot) 内容版本不匹配",
                            detail: detail,
                            remediation: "涉及 p16 前 20 GiB 根盘镜像变更，OTA 严禁写 p16；请使用电脑端按安装指南刷入新版根盘。"
                        ))
                    }
                }
            } else {
                // Unknown legacy manifest without required_root_content_sha256: keep strict check, but clearly
                // distinguish local owner-key signature identity mismatch from an actual p16 content mismatch.
                if curVroot.isEmpty || curVroot != reqVroot {
                    if !liveContent.isEmpty && liveContent == OPDUpdaterConstants.pinned26C5035rRootContentSha256 {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: "旧版发布清单仅锁定官方签名指纹 (vroot)",
                            detail: "当前 p16 根盘内容摘要 (vroot_content=\(String(liveContent.prefix(16)))…) 与 macOS 27.3 (26C5035r) 基线一致，但该旧版清单未提供 required_root_content_sha256，仅比对签名后的 vroot=\(String(reqVroot.prefix(16)))…（本机自签为 \(curVroot.isEmpty ? "未知" : String(curVroot.prefix(16)) + "…")）。",
                            remediation: "无需重刷 p16 根盘！请升级至包含 required_root_content_sha256 的新版 Release，或使用电脑端本地构建镜像经离线导入升级。"
                        ))
                    } else {
                        blockers.append(OPDGateBlocker(
                            code: .rootVrootMismatch,
                            title: "p16 根盘 (VerifiedRoot) 版本不匹配",
                            detail: "此更新要求根盘 vroot 指纹为 \(String(reqVroot.prefix(16)))…，当前为 \(curVroot.isEmpty ? "未知" : String(curVroot.prefix(16)) + "…")。",
                            remediation: "涉及 p16 前 20 GiB 根盘镜像变更，OTA 严禁写 p16；请使用电脑端按安装指南刷入新版根盘。"
                        ))
                    }
                }
            }
        }

        if manifest.breakingLevel == OPDBreakingLevel.rootVroot.rawValue && reqVroot.isEmpty && reqContent.isEmpty {
            blockers.append(OPDGateBlocker(
                code: .breakingLevelUnsupported,
                title: "目标版本标记为根盘破坏性升级 (root_vroot)",
                detail: "需人工核验并更新 p16 根盘镜像，不能由免电脑 OTA 自动写入。",
                remediation: "请查看该版本 Release Notes，按电脑端升级步骤操作。"
            ))
        }

        for fw in manifest.requiredFirmware {
            let check = firmwareVerifier(fw)
            if !check.exists || !check.shaMatches {
                let why = check.exists ? "SHA-256 校验不一致" : "本地文件缺失"
                blockers.append(OPDGateBlocker(
                    code: .missingFirmware,
                    title: "缺少原厂固件：\(fw.label)",
                    detail: "\(fw.path)（\(why)）。",
                    remediation: "请先按 docs/FIRST_TIME_INSTALL.md 从本机 Android 提取原厂固件并放置到对应路径。"
                ))
            }
        }

        if !ossOnly, let sb = manifest.sourceBuild, let verifyBuilder = builderVerifier {
            let bCheck = verifyBuilder(sb)
            if !bCheck.ready {
                blockers.append(OPDGateBlocker(
                    code: .builderNotReady,
                    title: "本机合规构建环境尚未就绪",
                    detail: bCheck.detail.isEmpty ? "本版本采用开源源码本机增量编译 OTA，需先初始化本机工作区。" : bCheck.detail,
                    remediation: bCheck.remediation.isEmpty
                        ? "在平板终端运行 `sudo opd-updater init-builder` 初始化本地 UniXNU 工作区与固件缓存（仅需一次）。"
                        : bCheck.remediation
                ))
            }
        }

        return blockers
    }
}

// MARK: - Component-Level Differential Planner

public enum OPDDiffPlanner {
    public static func plan(
        manifest: OPDOtaManifest,
        installedEspHashes: [String: String],
        installedCompanionHashes: [String: String],
        ossOnly: Bool = false,
        includeComponents: Bool = true
    ) -> OPDDiffPlan {
        var items: [OPDDiffPlanItem] = []
        var total: UInt64 = 0
        var download: UInt64 = 0
        var reused: UInt64 = 0
        var skipped = 0

        if !ossOnly, let sb = manifest.sourceBuild, !sb.sourceTarballAsset.isEmpty {
            total &+= sb.sourceTarballSize
            download &+= sb.sourceTarballSize
            items.append(OPDDiffPlanItem(
                id: "source-tarball",
                kind: "source",
                assetName: sb.sourceTarballAsset,
                espRelpath: "builder/src",
                size: sb.sourceTarballSize,
                sha256: sb.sourceTarballSha256.lowercased(),
                action: "download"
            ))
        }

        if includeComponents {
            for comp in manifest.components {
                total &+= comp.size
                let want = comp.sha256.lowercased()
                // Check if current `next` or `stable` slot on ESP already has an identical copy.
                let nextHash = installedEspHashes[comp.espRelpath]?.lowercased()
                let stableHash = installedEspHashes[comp.stableRelpath]?.lowercased()
                if nextHash == want || stableHash == want {
                    reused &+= comp.size
                    skipped += 1
                    items.append(OPDDiffPlanItem(
                        id: comp.id,
                        kind: "component",
                        assetName: comp.assetName,
                        espRelpath: comp.espRelpath,
                        size: comp.size,
                        sha256: want,
                        action: "reuse_local"
                    ))
                } else {
                    download &+= comp.size
                    items.append(OPDDiffPlanItem(
                        id: comp.id,
                        kind: "component",
                        assetName: comp.assetName,
                        espRelpath: comp.espRelpath,
                        size: comp.size,
                        sha256: want,
                        action: "download"
                    ))
                }
            }
        }

        for app in manifest.companions {
            total &+= app.size
            let want = app.sha256.lowercased()
            let cur = installedCompanionHashes[app.id]?.lowercased()
            if cur == want {
                reused &+= app.size
                skipped += 1
                items.append(OPDDiffPlanItem(
                    id: app.id,
                    kind: "companion",
                    assetName: app.assetName,
                    espRelpath: app.installPath,
                    size: app.size,
                    sha256: want,
                    action: "skip_installed"
                ))
            } else {
                download &+= app.size
                items.append(OPDDiffPlanItem(
                    id: app.id,
                    kind: "companion",
                    assetName: app.assetName,
                    espRelpath: app.installPath,
                    size: app.size,
                    sha256: want,
                    action: "download"
                ))
            }
        }

        return OPDDiffPlan(
            items: items,
            totalBytes: total,
            downloadBytes: download,
            reusedBytes: reused,
            skippedCount: skipped
        )
    }
}

// MARK: - Dual-Slot unixnu.toml Safe Surgical Patcher

public enum OPDUnixnuTomlError: Error, LocalizedError, Equatable {
    case missingBootSection
    case missingEntry(String)
    case missingArgsLine(String)

    public var errorDescription: String? {
        switch self {
        case .missingBootSection: return "unixnu.toml missing [boot] section"
        case .missingEntry(let id): return "unixnu.toml missing [[entry]] with id = \"\(id)\""
        case .missingArgsLine(let id): return "unixnu.toml entry \"\(id)\" missing args = \"...\""
        }
    }
}

public struct OPDParsedUnixnuToml: Equatable, Sendable {
    public var defaultEntry: String = ""
    public var fallbackEntry: String = ""
    public var maxFailures: Int = 0
    public var bootGuardPlatform: String = ""
    public var entryArgs: [String: String] = [:]
    public var entryPaths: [String: String] = [:]
}

public enum OPDUnixnuToml {
    private static func unquote(_ raw: String) -> String {
        let s = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.count >= 2 && s.hasPrefix("\"") && s.hasSuffix("\"") {
            return String(s.dropFirst().dropLast())
        }
        return s
    }

    private static func splitKeyVal(_ line: String) -> (String, String)? {
        let s = line.trimmingCharacters(in: .whitespacesAndNewlines)
        if s.isEmpty || s.hasPrefix("#") || s.hasPrefix("[") { return nil }
        guard let eq = s.firstIndex(of: "=") else { return nil }
        let k = s[..<eq].trimmingCharacters(in: .whitespaces)
        let v = s[s.index(after: eq)...].trimmingCharacters(in: .whitespaces)
        return (k, v)
    }

    public static func parse(_ text: String) -> OPDParsedUnixnuToml {
        var res = OPDParsedUnixnuToml()
        var section = ""
        var curEntryId = ""
        var curArgs: String? = nil
        var curPath: String? = nil

        func flushEntry() {
            if !curEntryId.isEmpty {
                if let a = curArgs { res.entryArgs[curEntryId] = a }
                if let p = curPath { res.entryPaths[curEntryId] = p }
            }
            curEntryId = ""
            curArgs = nil
            curPath = nil
        }

        for rawLine in text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline) {
            let s = rawLine.trimmingCharacters(in: .whitespaces)
            if s.hasPrefix("[") {
                if section == "[[entry]]" { flushEntry() }
                section = s
                continue
            }
            guard let (k, v) = splitKeyVal(s) else { continue }
            if section == "[boot]" {
                switch k {
                case "default":             res.defaultEntry = unquote(v)
                case "fallback":            res.fallbackEntry = unquote(v)
                case "max_failures":        res.maxFailures = Int(v) ?? 0
                case "boot_guard_platform": res.bootGuardPlatform = unquote(v)
                default: break
                }
            } else if section == "[[entry]]" {
                switch k {
                case "id":   curEntryId = unquote(v)
                case "args": curArgs = unquote(v)
                case "path": curPath = unquote(v)
                default: break
                }
            }
        }
        if section == "[[entry]]" { flushEntry() }
        return res
    }

    /// Updates `[boot]` (`default`, enforcing `fallback = "macos-stable"` & `max_failures = 2`)
    /// and optionally updates ONLY `args = "..."` for `targetEntryId`.
    /// Leaves every other `[[entry]]` (including `macos-stable` during stage-next) untouched.
    public static func patch(
        _ existing: String,
        defaultEntry: String,
        targetEntryId: String? = nil,
        newArgs: String? = nil,
        fallbackEntry: String = "macos-stable",
        maxFailures: Int = 2,
        bootGuardPlatform: String = "qcom-sm8845"
    ) throws -> String {
        let eol = existing.contains("\r\n") ? "\r\n" : "\n"
        let rawLines = existing.components(separatedBy: eol)
        var out: [String] = []
        out.reserveCapacity(rawLines.count + 5)

        var inBoot = false
        var sawBoot = false
        var wroteDefault = false
        var wroteFallback = false
        var wroteMaxFail = false
        var wroteBgPlatform = bootGuardPlatform.isEmpty

        var inEntry = false
        var matchedTarget = false
        var sawTargetEntry = (targetEntryId == nil)
        var replacedArgs = (targetEntryId == nil || newArgs == nil)

        func flushBootKeys() {
            if !wroteDefault {
                out.append("default = \"\(defaultEntry)\"")
                wroteDefault = true
            }
            if !wroteFallback {
                out.append("fallback = \"\(fallbackEntry)\"")
                wroteFallback = true
            }
            if !wroteMaxFail {
                out.append("max_failures = \(maxFailures)")
                wroteMaxFail = true
            }
            if !wroteBgPlatform {
                out.append("boot_guard_platform = \"\(bootGuardPlatform)\"")
                wroteBgPlatform = true
            }
        }

        for line in rawLines {
            let s = line.trimmingCharacters(in: .whitespaces)
            if s.hasPrefix("[") {
                if inBoot { flushBootKeys() }
                inBoot = (s == "[boot]")
                if inBoot { sawBoot = true }
                inEntry = (s == "[[entry]]")
                matchedTarget = false
                out.append(line)
                continue
            }

            if inBoot, let (k, _) = splitKeyVal(s) {
                switch k {
                case "default":
                    out.append("default = \"\(defaultEntry)\"")
                    wroteDefault = true
                    continue
                case "fallback":
                    out.append("fallback = \"\(fallbackEntry)\"")
                    wroteFallback = true
                    continue
                case "max_failures":
                    out.append("max_failures = \(maxFailures)")
                    wroteMaxFail = true
                    continue
                case "boot_guard_platform":
                    if !bootGuardPlatform.isEmpty {
                        out.append("boot_guard_platform = \"\(bootGuardPlatform)\"")
                        wroteBgPlatform = true
                        continue
                    }
                default:
                    break
                }
            }

            if inEntry, let wantId = targetEntryId, let (k, v) = splitKeyVal(s) {
                if k == "id" && unquote(v) == wantId {
                    matchedTarget = true
                    sawTargetEntry = true
                    out.append(line)
                    continue
                }
                if matchedTarget && k == "args", let argsVal = newArgs, !replacedArgs {
                    out.append("args = \"\(argsVal)\"")
                    replacedArgs = true
                    continue
                }
            }

            out.append(line)
        }

        if inBoot { flushBootKeys() }
        if !sawBoot { throw OPDUnixnuTomlError.missingBootSection }
        if let wantId = targetEntryId {
            if !sawTargetEntry { throw OPDUnixnuTomlError.missingEntry(wantId) }
            if newArgs != nil && !replacedArgs { throw OPDUnixnuTomlError.missingArgsLine(wantId) }
        }
        return out.joined(separator: eol)
    }

    public static func patchForStageNext(_ existing: String, nextArgs: String) throws -> String {
        try patch(existing, defaultEntry: "macos-next", targetEntryId: "macos-next", newArgs: nextArgs)
    }

    public static func patchForPromoteStable(_ existing: String, stableArgs: String) throws -> String {
        try patch(existing, defaultEntry: "macos-stable", targetEntryId: "macos-stable", newArgs: stableArgs)
    }

    public static func patchForRollback(_ existing: String) throws -> String {
        try patch(existing, defaultEntry: "macos-stable", targetEntryId: nil, newArgs: nil)
    }
}

// MARK: - Deferred Two-Stage Companion Commit State Machine

public enum OPDCommitDecision: Equatable, Sendable {
    case noPending
    case commitNow
    case deferUntilTargetBoot
    case recordRollbackAndKeepOld(reason: String)

    public static func evaluate(
        pending: OPDPendingCommitRecord?,
        buildInfo: OPDBuildInfo,
        bootGuard: OPDBootGuardInfo
    ) -> OPDCommitDecision {
        guard let p = pending else { return .noPending }
        let releaseMatch = !p.release.isEmpty && buildInfo.release == p.release
        let gitMatch = p.gitSha.isEmpty || buildInfo.git.hasPrefix(p.gitSha) || p.gitSha.hasPrefix(buildInfo.git)
        if releaseMatch && gitMatch {
            return .commitNow
        }
        if bootGuard.tripped {
            return .recordRollbackAndKeepOld(
                reason: "新内核 \(p.release) 连续启动失败 \(bootGuard.fails) 次，Boot Guard 已自动回退至稳定槽位，旧版随行套件已保留。"
            )
        }
        if bootGuard.slot == "stable" && !bootGuard.pending {
            return .recordRollbackAndKeepOld(
                reason: "当前已回退至稳定槽位（\(buildInfo.release)），未切换到目标内核 \(p.release)，旧版随行套件已保留。"
            )
        }
        return .deferUntilTargetBoot
    }
}
