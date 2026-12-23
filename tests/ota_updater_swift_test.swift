// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source Swift unit test for tools/tablet/OPDUpdater/OPDUpdaterCore.swift.
// Covers: Ed25519 signature verification, build_info/boot_guard parsing, breaking-change
// hard gates, component-level SHA-256 diff planner, dual-slot unixnu.toml surgical patcher,
// and two-stage deferred companion commit / Boot Guard rollback state machine.

import CryptoKit
import Foundation

private func expect(_ cond: @autoclosure () -> Bool, _ msg: String) {
    if !cond() {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

private func testEd25519SignatureVerification() {
    let priv = Curve25519.Signing.PrivateKey()
    let pubHex = OPDOtaCrypto.dataToHex(priv.publicKey.rawRepresentation)
    let payload = Data("{\"schema_version\":1,\"release\":\"v0.3.3\"}".utf8)
    let sigRaw = try! priv.signature(for: payload)

    expect(OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigRaw, publicKeyHex: pubHex),
           "valid raw 64B Ed25519 signature must pass")

    let sigB64 = Data((sigRaw.base64EncodedString() + "\n").utf8)
    expect(OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigB64, publicKeyHex: pubHex),
           "valid base64 Ed25519 signature must pass")

    let sigHex = Data((OPDOtaCrypto.dataToHex(sigRaw) + "\n").utf8)
    expect(OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigHex, publicKeyHex: pubHex),
           "valid hex Ed25519 signature must pass")

    var tampered = payload
    tampered[0] ^= 0x01
    expect(!OPDOtaCrypto.verifyEd25519(manifestData: tampered, signatureData: sigRaw, publicKeyHex: pubHex),
           "tampered manifest MUST fail verification")

    let otherPriv = Curve25519.Signing.PrivateKey()
    let otherPubHex = OPDOtaCrypto.dataToHex(otherPriv.publicKey.rawRepresentation)
    expect(!OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigRaw, publicKeyHex: otherPubHex),
           "wrong public key MUST fail verification")

    expect(!OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: Data([1, 2, 3]), publicKeyHex: pubHex),
           "truncated signature MUST fail verification")
    expect(!OPDOtaCrypto.verifyEd25519(manifestData: payload, signatureData: sigRaw, publicKeyHex: "not-hex"),
           "malformed public key MUST fail verification")
}

private func testBuildInfoAndBootGuardParsing() {
    let rawBuild = "release=v0.3.2 git=1552facd sha=1552facd abi=v1 boot=esp vroot=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef vroot_content=01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1 esp_found=1 esp_rw=0 built=Dec_20_2026_07:45:00 model=OPD2515 klog_ring=262144"
    let bi = OPDBuildInfo.parse(rawBuild)
    expect(bi.release == "v0.3.2", "release parse")
    expect(bi.git == "1552facd", "git parse")
    expect(bi.abi == "v1", "abi parse")
    expect(bi.boot == "esp", "boot parse")
    expect(bi.vroot == "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", "vroot parse")
    expect(bi.vrootContent == OPDUpdaterConstants.pinned26C5035rRootContentSha256, "vroot_content parse")
    expect(bi.espFound && !bi.espRw, "esp flags parse")

    // Older kernel build_info without vroot_content defaults to "none"
    let oldBi = OPDBuildInfo.parse("release=v0.5.1 git=abcd1234 abi=v1 boot=esp vroot=deadbeef esp_found=1 esp_rw=0")
    expect(oldBi.vrootContent == "none", "missing vroot_content must default to none")

    // Older daemon JSON without vrootContent key must still decode cleanly
    let legacyJson = Data("{\"release\":\"v0.5.1\",\"git\":\"abcd1234\",\"abi\":\"v1\",\"boot\":\"esp\",\"vroot\":\"deadbeef\",\"espFound\":true,\"espRw\":false,\"raw\":\"\"}".utf8)
    let decodedLegacy = try! JSONDecoder().decode(OPDBuildInfo.self, from: legacyJson)
    expect(decodedLegacy.vrootContent == "none", "legacy OPDBuildInfo JSON decode must default vrootContent to none")

    let rawBg = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=245 confirmed=1 raw=0x82001847"
    let bg = OPDBootGuardInfo.parse(rawBg)
    expect(bg.sdamOk && bg.state == "valid" && bg.slot == "next", "boot_guard slot parse")
    expect(!bg.pending && !bg.tripped && bg.confirmed && bg.fails == 0, "boot_guard flags parse")
}

private func testBreakingGates() {
    let vrootSha = String(repeating: "a", count: 64)
    let goodBuild = OPDBuildInfo(release: "v0.3.2", git: "11111111", abi: "v1", boot: "esp", vroot: vrootSha, espFound: true, espRw: false)
    let baseManifest = OPDOtaManifest(
        schemaVersion: 1,
        release: "v0.3.3",
        channel: "stable",
        gitSha: "22222222",
        abiEpoch: 1,
        breakingLevel: "none",
        minUpdaterVersion: "1.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        requiredRootVrootSha256: vrootSha,
        requiredFirmware: [OPDOtaFirmwareRequirement(path: "/private/var/ngpu/firmware/vpu40_1v.mbn", sha256: "deadbeef", label: "Iris 4 VPU")],
        kernelArgs: "cpus=8 smp=1"
    )

    // 1. All checks pass -> 0 blockers
    let ok = OPDBreakingGate.evaluate(
        manifest: baseManifest,
        buildInfo: goodBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(ok.isEmpty, "clean manifest must produce 0 blockers, got \(ok)")

    // 2. Ramdisk boot + missing ESP
    let ramBuild = OPDBuildInfo(release: "v0.3.2", git: "11111111", abi: "v1", boot: "ramdisk", vroot: vrootSha, espFound: false, espRw: false)
    let ramBlockers = OPDBreakingGate.evaluate(manifest: baseManifest, buildInfo: ramBuild, efiVersion: "0x3d,0x3e-74ed59f", firmwareVerifier: { _ in (true, true) })
    expect(ramBlockers.contains(where: { $0.code == .ramdiskBoot }), "ramdisk boot must be blocked")
    expect(ramBlockers.contains(where: { $0.code == .espNotFound }), "missing ESP must be blocked")

    // 3. Schema, ABI epoch, min_updater, min_efi, root vroot mismatch, missing firmware
    var bad = baseManifest
    bad.schemaVersion = 99
    bad.abiEpoch = 2
    bad.minUpdaterVersion = "2.5.0"
    bad.minEfiVersion = "0x3f-new-efi"
    bad.requiredRootVrootSha256 = String(repeating: "b", count: 64)
    let allBad = OPDBreakingGate.evaluate(manifest: bad, buildInfo: goodBuild, efiVersion: "0x3d-old", firmwareVerifier: { _ in (false, false) })
    let codes = Set(allBad.map(\.code))
    expect(codes.contains(.schemaUnsupported), "schema gate")
    expect(codes.contains(.abiEpochMismatch), "abi_epoch gate")
    expect(codes.contains(.updaterTooOld), "min_updater gate")
    expect(codes.contains(.efiVersionTooOld), "min_efi gate")
    expect(codes.contains(.rootVrootMismatch), "root_vroot gate")
    expect(codes.contains(.missingFirmware), "required_firmware gate")
}

private func testDifferentialPlanner() {
    let manifest = OPDOtaManifest(
        release: "v0.3.3",
        components: [
            OPDOtaComponent(id: "kernel.macho", espRelpath: "Payloads/kernel-next.macho", stableRelpath: "Payloads/kernel-stable.macho", assetName: "k", size: 40_000_000, sha256: "new_kernel_sha"),
            OPDOtaComponent(id: "kernel.macho.vroot", espRelpath: "Payloads/kernel-next.macho.vroot", stableRelpath: "Payloads/kernel-stable.macho.vroot", assetName: "v", size: 60_000_000, sha256: "same_vroot_sha"),
            OPDOtaComponent(id: "kernel.macho.gpuaddon", espRelpath: "Payloads/kernel-next.macho.gpuaddon", stableRelpath: "Payloads/kernel-stable.macho.gpuaddon", assetName: "g", size: 45_000_000, sha256: "same_gpu_sha"),
            OPDOtaComponent(id: "kernel.macho.trustcache", espRelpath: "Payloads/kernel-next.macho.trustcache", stableRelpath: "Payloads/kernel-stable.macho.trustcache", assetName: "t", size: 1_000_000, sha256: "same_tc_sha"),
        ],
        companions: [
            OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "tc.tar.gz", size: 5_000_000, sha256: "new_tc_app_sha"),
            OPDOtaCompanion(id: "OPDInputMethod", bundleId: "org.unixnu.OPDInputMethod", installPath: "/Library/Input Methods/OPDInputMethod.app", assetName: "im.tar.gz", size: 8_000_000, sha256: "same_im_app_sha"),
        ]
    )
    let installedEsp = [
        "Payloads/kernel-stable.macho": "old_kernel_sha",
        "Payloads/kernel-stable.macho.vroot": "same_vroot_sha",
        "Payloads/kernel-next.macho.gpuaddon": "same_gpu_sha",
        "Payloads/kernel-stable.macho.trustcache": "same_tc_sha",
    ]
    let installedApps = [
        "OPDTouchControl": "old_tc_app_sha",
        "OPDInputMethod": "same_im_app_sha",
    ]
    let plan = OPDDiffPlanner.plan(manifest: manifest, installedEspHashes: installedEsp, installedCompanionHashes: installedApps)
    expect(plan.downloadBytes == 45_000_000, "only changed kernel + changed app should download (got \(plan.downloadBytes))")
    expect(plan.reusedBytes == 114_000_000, "unchanged vroot + gpuaddon + trustcache + unchanged app should be reused (got \(plan.reusedBytes))")
    expect(plan.skippedCount == 4, "4 unchanged items skipped")
}

private func testDualSlotUnixnuTomlPatcher() {
    let orig = """
    version = 1

    [boot]
    timeout = 3
    default = "macos-stable"

    [ui]
    scale = 4

    [[entry]]
    id = "macos-stable"
    title = "Stable"
    type = "xnu"
    path = "Payloads/kernel-stable.macho"
    initrd = "Payloads/scratch-data.img"
    args = "cpus=8 stable-old=1"

    [[entry]]
    id = "macos-next"
    title = "Next"
    type = "xnu"
    path = "Payloads/kernel-next.macho"
    initrd = "Payloads/scratch-data.img"
    args = "cpus=8 next-old=1"
    """

    let staged = try! OPDUnixnuToml.patchForStageNext(orig, nextArgs: "cpus=8 next-new=2")
    let ps = OPDUnixnuToml.parse(staged)
    expect(ps.defaultEntry == "macos-next", "stage-next sets default=macos-next")
    expect(ps.fallbackEntry == "macos-stable", "stage-next enforces fallback=macos-stable")
    expect(ps.maxFailures == 2, "stage-next enforces max_failures=2")
    expect(ps.bootGuardPlatform == "qcom-sm8845", "stage-next enforces boot_guard_platform=qcom-sm8845")
    expect(ps.entryArgs["macos-stable"] == "cpus=8 stable-old=1", "stage-next MUST NOT touch macos-stable args")
    expect(ps.entryArgs["macos-next"] == "cpus=8 next-new=2", "stage-next updates macos-next args")

    let promoted = try! OPDUnixnuToml.patchForPromoteStable(staged, stableArgs: "cpus=8 next-new=2")
    let pp = OPDUnixnuToml.parse(promoted)
    expect(pp.defaultEntry == "macos-stable", "promote sets default=macos-stable")
    expect(pp.fallbackEntry == "macos-stable" && pp.maxFailures == 2, "promote keeps Boot Guard")
    expect(pp.bootGuardPlatform == "qcom-sm8845", "promote preserves boot_guard_platform=qcom-sm8845")
    expect(pp.entryArgs["macos-stable"] == "cpus=8 next-new=2", "promote updates macos-stable args")

    let rolled = try! OPDUnixnuToml.patchForRollback(staged)
    let pr = OPDUnixnuToml.parse(rolled)
    expect(pr.defaultEntry == "macos-stable", "rollback restores default=macos-stable")
    expect(pr.bootGuardPlatform == "qcom-sm8845", "rollback preserves boot_guard_platform=qcom-sm8845")
    expect(pr.entryArgs["macos-stable"] == "cpus=8 stable-old=1", "rollback preserves stable args")
}

private func testDeferredCommitAndRollbackStateMachine() {
    let pending = OPDPendingCommitRecord(release: "v0.3.3", gitSha: "abcd1234", stagedAt: "2026-12-20T00:00:00Z", pendingDir: "/tmp/p", companions: [])

    // 1. Rebooted into matching new kernel on next slot -> commitNow
    let matchBuild = OPDBuildInfo(release: "v0.3.3", git: "abcd1234", abi: "v1", boot: "esp", espFound: true)
    let nextConfirmed = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next", pending: false, fails: 0, tripped: false, confirmed: true)
    expect(OPDCommitDecision.evaluate(pending: pending, buildInfo: matchBuild, bootGuard: nextConfirmed) == .commitNow,
           "matching build_info must commit pending companions")

    // 2. Boot Guard tripped back to stable -> recordRollbackAndKeepOld
    let oldBuild = OPDBuildInfo(release: "v0.3.2", git: "99998888", abi: "v1", boot: "esp", espFound: true)
    let trippedBg = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "stable", pending: false, fails: 2, tripped: true, confirmed: false)
    if case .recordRollbackAndKeepOld = OPDCommitDecision.evaluate(pending: pending, buildInfo: oldBuild, bootGuard: trippedBg) {
        // expected
    } else {
        expect(false, "tripped Boot Guard must record rollback and keep old companions")
    }

    // 3. Before reboot (still on old kernel with pending=true) -> deferUntilTargetBoot
    let preRebootBg = OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next", pending: true, fails: 0, tripped: false, confirmed: false)
    expect(OPDCommitDecision.evaluate(pending: pending, buildInfo: oldBuild, bootGuard: preRebootBg) == .deferUntilTargetBoot,
           "before reboot must defer commit")

    expect(OPDCommitDecision.evaluate(pending: nil, buildInfo: matchBuild, bootGuard: nextConfirmed) == .noPending,
           "no pending must return noPending")
}

func testCompliantSchemaV2SourceBuildAndOssOnly() {
    let sb = OPDOtaSourceBuild(
        repoUrl: "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release.git",
        ref: "v0.4.1",
        commit: "e897fb21",
        sourceTarballAsset: "opd2515-v0.4.1-src.tar.gz",
        sourceTarballSha256: "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
        sourceTarballSize: 2_500_000,
        unixnuForkUrl: "https://github.com/GuangYiDing/UniXNU.git",
        unixnuCommit: "8a9f5f3d",
        kernelArgs: "rootdev=md0 armcpu-edge=1",
        requiresLocalFirmwarePins: ["board/opd2515/configs/gpu-firmware.pins"]
    )
    let srcManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.4.1",
        gitSha: "e897fb21",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        components: [],
        companions: [],
        sourceBuild: sb
    )
    let goodBuild = OPDBuildInfo(release: "v0.4.0", git: "1111aaaa", abi: "v1", boot: "esp", vroot: "vroot", espFound: true, espRw: false)

    // 1. Uninitialized local builder MUST emit builder_not_ready blocker
    let blocked = OPDBreakingGate.evaluate(
        manifest: srcManifest,
        buildInfo: goodBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) },
        builderVerifier: { _ in OPDLocalBuilderCheck(ready: false, detail: "missing UniXNU", remediation: "run init-builder") }
    )
    expect(blocked.contains(where: { $0.code == .builderNotReady }), "source_build must block when local builder not ready")

    // 2. Ready local builder passes cleanly & diffPlan includes source-tarball
    let okBlockers = OPDBreakingGate.evaluate(
        manifest: srcManifest,
        buildInfo: goodBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) },
        builderVerifier: { _ in OPDLocalBuilderCheck(ready: true, detail: "ready", remediation: "") }
    )
    expect(okBlockers.isEmpty, "ready local builder must have 0 blockers")
    let plan = OPDDiffPlanner.plan(manifest: srcManifest, installedEspHashes: [:], installedCompanionHashes: [:])
    expect(plan.downloadBytes == 2_500_000, "diffPlan must include source tarball download bytes")
    expect(plan.items.contains(where: { $0.id == "source-tarball" && $0.kind == "source" }), "diffPlan must list source-tarball")

    // 3. Companion-only oss_only manifest allowed even on ramdisk boot
    let ossCompOnly = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "oss_only",
        release: "v0.4.1",
        gitSha: "e897fb21",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "",
        components: [],
        companions: [OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "OPDTouchControl-v0.4.1.tar.gz", size: 3_000_000, sha256: "bbbb")]
    )
    let ramBuild = OPDBuildInfo(release: "v0.4.0", git: "1111aaaa", abi: "v1", boot: "ramdisk", vroot: "vroot", espFound: false, espRw: false)
    let ossBlockers = OPDBreakingGate.evaluate(
        manifest: ossCompOnly,
        buildInfo: ramBuild,
        efiVersion: "",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(ossBlockers.isEmpty, "companion-only oss_only OTA should not require ESP boot")

    // 4. Explicit ossOnly fallback on a source_build manifest bypasses builder_not_ready & ramdisk_boot and skips source-tarball
    var srcWithComp = srcManifest
    srcWithComp.companions = ossCompOnly.companions
    let ossFallbackBlockers = OPDBreakingGate.evaluate(
        manifest: srcWithComp,
        buildInfo: ramBuild,
        efiVersion: "",
        firmwareVerifier: { _ in (true, true) },
        builderVerifier: { _ in OPDLocalBuilderCheck(ready: false, detail: "no llvm", remediation: "init") },
        ossOnly: true
    )
    expect(ossFallbackBlockers.isEmpty, "explicit ossOnly fallback must allow companion update even without builder/ESP")
    let ossPlan = OPDDiffPlanner.plan(
        manifest: srcWithComp,
        installedEspHashes: [:],
        installedCompanionHashes: [:],
        ossOnly: true,
        includeComponents: false
    )
    expect(ossPlan.downloadBytes == 3_000_000, "ossOnly diffPlan must only download companions (got \(ossPlan.downloadBytes))")
    expect(!ossPlan.items.contains(where: { $0.kind == "source" }), "ossOnly diffPlan must omit source-tarball")
}

private func makeSignedVrootHeader(
    uuidHex: String,
    imageBytes: UInt64,
    blocks: UInt64,
    imageShaHex: String,
    tableShaHex: String,
    keyFill: UInt8,
    generation: UInt64,
    sigFill: UInt8
) -> Data {
    var d = Data()
    d.reserveCapacity(544)
    d.append(contentsOf: [0x56, 0x52, 0x4f, 0x4f, 0x54, 0x30, 0x31, 0x00]) // "VROOT01\0"
    func appendLE32(_ v: UInt32) { var le = v.littleEndian; withUnsafeBytes(of: &le) { d.append(contentsOf: $0) } }
    func appendLE64(_ v: UInt64) { var le = v.littleEndian; withUnsafeBytes(of: &le) { d.append(contentsOf: $0) } }
    appendLE32(1)
    appendLE32(160)
    appendLE32(4096)
    appendLE32(0)
    appendLE64(imageBytes)
    appendLE64(blocks)
    d.append(OPDOtaCrypto.hexToData(uuidHex.replacingOccurrences(of: "-", with: ""))!)
    d.append(OPDOtaCrypto.hexToData(imageShaHex)!)
    d.append(OPDOtaCrypto.hexToData(tableShaHex)!)
    d.append(Data(repeating: keyFill, count: 32))
    appendLE64(generation)
    d.append(Data(repeating: sigFill, count: 384))
    expect(d.count == 544, "VROOT01 signed header must be 544 bytes")
    return d
}

private func packVrootBundle(_ policies: [Data]) -> Data {
    var d = Data()
    func appendLE64(_ v: UInt64) { var le = v.littleEndian; withUnsafeBytes(of: &le) { d.append(contentsOf: $0) } }
    let headerAndTable = 32 + policies.count * 16
    let total = headerAndTable + policies.reduce(0) { $0 + $1.count }
    d.append(Data("VROOTB01".utf8))
    appendLE64(1)
    appendLE64(UInt64(policies.count))
    appendLE64(UInt64(total))
    var cursor = headerAndTable
    for p in policies {
        appendLE64(UInt64(cursor))
        appendLE64(UInt64(p.count))
        cursor += p.count
    }
    for p in policies { d.append(p) }
    return d
}

private func testVrootContentDigestAndLocalOwnerKeyCompatibility() {
    let windows: [(String, UInt64, UInt64, String, String)] = [
        ("84581E99-85BE-4957-AC53-2947E887B3E4", 14493417472, 3538432,
         "40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70",
         "f10b77a0b2f0475c296a66c69ec3c1d26598dbca3e6b09751a0b1cc31af533b0"),
        ("6678E466-2F88-4C56-9408-DC7361BAA0BA", 2917138432, 712192,
         "14330ed990fe7022114b10718f4defe3049d49b6e5d52fd3ac71a487541cd1f3",
         "48402d8eccea26cd5e226830f97a08fe3c1d8d2265bdd38977c39b761a79d608"),
        ("F2AEA010-C8EB-4AF8-92A9-4B90781CD668", 54525952, 13312,
         "797bb1e07e354e80e75d3be2658d8f586b343dbdc05cb93cb880e772ab0d23d1",
         "8e0bfe4d34f4bda99b8f04fb2dc7af157ebf587631ed093b344023c4a092ec62"),
    ]

    // Two installations with DIFFERENT RSA-3072 keys, generations, signatures, and entry orderings
    let bundleMaintainer = packVrootBundle(windows.map {
        makeSignedVrootHeader(uuidHex: $0.0, imageBytes: $0.1, blocks: $0.2, imageShaHex: $0.3, tableShaHex: $0.4, keyFill: 0x11, generation: 1, sigFill: 0xaa)
    })
    let bundleSelfBuilt = packVrootBundle([windows[2], windows[0], windows[1]].map {
        makeSignedVrootHeader(uuidHex: $0.0, imageBytes: $0.1, blocks: $0.2, imageShaHex: $0.3, tableShaHex: $0.4, keyFill: 0x77, generation: 3, sigFill: 0x55)
    })

    let vrootMaintainer = OPDOtaCrypto.sha256Hex(data: bundleMaintainer)
    let vrootSelfBuilt = OPDOtaCrypto.sha256Hex(data: bundleSelfBuilt)
    expect(vrootMaintainer != vrootSelfBuilt, "different owner keys MUST yield different full vroot hashes")

    let contentMaintainer = OPDVrootBundle.contentSha256Hex(bundleData: bundleMaintainer)
    let contentSelfBuilt = OPDVrootBundle.contentSha256Hex(bundleData: bundleSelfBuilt)
    expect(contentMaintainer == OPDUpdaterConstants.pinned26C5035rRootContentSha256,
           "Swift VROOTC01 digest must match C++/Python pinned constant (got \(contentMaintainer ?? "nil"))")
    expect(contentSelfBuilt == contentMaintainer, "different owner keys/orderings MUST yield identical VROOTC01 digest")

    // Flipping 1 bit in image_sha256, table_sha256, or volume_uuid MUST change digest
    for bitOff in [40, 56, 88] {
        var mutated = windows.map {
            makeSignedVrootHeader(uuidHex: $0.0, imageBytes: $0.1, blocks: $0.2, imageShaHex: $0.3, tableShaHex: $0.4, keyFill: 0x77, generation: 1, sigFill: 0x55)
        }
        mutated[0][bitOff] ^= 0x01
        let mDigest = OPDVrootBundle.contentSha256Hex(bundleData: packVrootBundle(mutated))
        expect(mDigest != nil && mDigest != contentMaintainer, "1-bit mutation at offset \(bitOff) must change VROOTC01")
    }

    // 1. Self-built device with DIFFERENT vroot signature hash but MATCHING vroot_content MUST PASS new manifest
    let newManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.2",
        gitSha: "feed1234",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        requiredRootVrootSha256: vrootMaintainer,
        requiredRootContentSha256: contentMaintainer
    )
    let selfBuiltNewKernel = OPDBuildInfo(
        release: "v0.5.1", git: "1111aaaa", abi: "v1", boot: "esp",
        vroot: vrootSelfBuilt, vrootContent: contentSelfBuilt!, espFound: true, espRw: false
    )
    let passNew = OPDBreakingGate.evaluate(
        manifest: newManifest,
        buildInfo: selfBuiltNewKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(passNew.isEmpty, "local owner-key build with matching vroot_content must PASS gate, got \(passNew)")

    // 2. Older v0.5.1 kernel (vroot_content=none) passes via injected ESP fallback provider
    let selfBuiltOldKernel = OPDBuildInfo(
        release: "v0.5.1", git: "1111aaaa", abi: "v1", boot: "esp",
        vroot: vrootSelfBuilt, vrootContent: "none", espFound: true, espRw: false
    )
    let passFallback = OPDBreakingGate.evaluate(
        manifest: newManifest,
        buildInfo: selfBuiltOldKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) },
        rootContentDigestProvider: { contentSelfBuilt }
    )
    expect(passFallback.isEmpty, "older kernel with verified local .vroot fallback must PASS gate, got \(passFallback)")

    // 3. 1-bit flipped p16 root content MUST be BLOCKED with .rootVrootMismatch
    var mutatedHdr = makeSignedVrootHeader(
        uuidHex: windows[0].0, imageBytes: windows[0].1, blocks: windows[0].2,
        imageShaHex: windows[0].3, tableShaHex: windows[0].4, keyFill: 0x77, generation: 1, sigFill: 0x55
    )
    mutatedHdr[60] ^= 0x01
    let badContent = OPDVrootBundle.contentSha256Hex(bundleData: packVrootBundle([
        mutatedHdr,
        makeSignedVrootHeader(uuidHex: windows[1].0, imageBytes: windows[1].1, blocks: windows[1].2, imageShaHex: windows[1].3, tableShaHex: windows[1].4, keyFill: 0x77, generation: 1, sigFill: 0x55),
        makeSignedVrootHeader(uuidHex: windows[2].0, imageBytes: windows[2].1, blocks: windows[2].2, imageShaHex: windows[2].3, tableShaHex: windows[2].4, keyFill: 0x77, generation: 1, sigFill: 0x55),
    ]))!
    let badContentBuild = OPDBuildInfo(
        release: "v0.5.1", git: "1111aaaa", abi: "v1", boot: "esp",
        vroot: vrootSelfBuilt, vrootContent: badContent, espFound: true, espRw: false
    )
    let blockedMutated = OPDBreakingGate.evaluate(
        manifest: newManifest,
        buildInfo: badContentBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(blockedMutated.contains(where: { $0.code == .rootVrootMismatch }), "1-bit content mutation MUST be blocked")

    // 4. Unknown legacy manifest WITHOUT required_root_content_sha256: still safely blocks mismatched vroot,
    //    but clearly explains owner-key mismatch instead of instructing user to reflash p16!
    let legacyManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.1",
        gitSha: "abcd1234",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        requiredRootVrootSha256: vrootMaintainer,
        requiredRootContentSha256: nil
    )
    let legacyBlocked = OPDBreakingGate.evaluate(
        manifest: legacyManifest,
        buildInfo: selfBuiltNewKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(legacyBlocked.count == 1 && legacyBlocked[0].code == .rootVrootMismatch, "unknown legacy manifest must still block mismatched vroot")
    expect(legacyBlocked[0].remediation.contains("无需重刷 p16"), "legacy owner-key mismatch must not instruct p16 reflash")

    // 5. Known official legacy v0.5.0/v0.5.1 manifest (51a95d31... without required_root_content_sha256)
    //    maps cryptographically to pinned26C5035rRootContentSha256: matching self-signed device PASSES,
    //    while 1-bit mutated content MUST STILL BLOCK!
    let officialLegacyVrootLiteral = "51a95d311f3d4174cb2aed739a45c3eb466b995d8d89a98d4fe26f65f3f1d620"
    expect(OPDUpdaterConstants.pinnedOfficial26C5035rVrootSha256 == officialLegacyVrootLiteral, "pinned official legacy vroot must match published v0.5.0/v0.5.1 manifest")
    let officialLegacyManifest = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.1",
        gitSha: "8b534e70",
        abiEpoch: 1,
        minUpdaterVersion: "2.0.0",
        minEfiVersion: "0x3d,0x3e-74ed59f",
        requiredRootVrootSha256: officialLegacyVrootLiteral,
        requiredRootContentSha256: nil
    )
    let officialLegacyPass = OPDBreakingGate.evaluate(
        manifest: officialLegacyManifest,
        buildInfo: selfBuiltNewKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(officialLegacyPass.isEmpty, "known official 26C5035r legacy manifest must PASS when VROOTC01 matches, got \(officialLegacyPass)")

    let officialLegacyPassFallback = OPDBreakingGate.evaluate(
        manifest: officialLegacyManifest,
        buildInfo: selfBuiltOldKernel,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) },
        rootContentDigestProvider: { contentSelfBuilt }
    )
    expect(officialLegacyPassFallback.isEmpty, "known official legacy manifest must PASS via ESP fallback, got \(officialLegacyPassFallback)")

    let officialLegacyMutated = OPDBreakingGate.evaluate(
        manifest: officialLegacyManifest,
        buildInfo: badContentBuild,
        efiVersion: "0x3d,0x3e-74ed59f",
        firmwareVerifier: { _ in (true, true) }
    )
    expect(officialLegacyMutated.contains(where: { $0.code == .rootVrootMismatch }), "known official legacy manifest MUST still block mutated p16 content")

    // 6. Older kernel without vroot_content AND unavailable ESP fallback (e.g. non-root GUI check before daemon upgrade):
    //    must fail closed, yet clearly guide user to upgrade/connect opd-updaterd instead of reflashing p16.
    for (label, m) in [("modern", newManifest), ("official-legacy", officialLegacyManifest)] {
        let unreadable = OPDBreakingGate.evaluate(
            manifest: m,
            buildInfo: selfBuiltOldKernel,
            efiVersion: "0x3d,0x3e-74ed59f",
            firmwareVerifier: { _ in (true, true) },
            rootContentDigestProvider: { nil }
        )
        expect(unreadable.count == 1 && unreadable[0].code == .rootVrootMismatch, "\(label): unavailable vroot_content must still fail closed")
        expect(unreadable[0].title.contains("未能读取"), "\(label): unavailable vroot_content must report unreadable digest, got \(unreadable[0].title)")
        expect(unreadable[0].remediation.contains("opd-updaterd") && unreadable[0].remediation.contains("无需重刷 p16"), "\(label): remediation must guide opd-updaterd upgrade instead of p16 reflash")
    }
}

@main
struct OtaUpdaterSwiftTestMain {
    static func main() {
        testEd25519SignatureVerification()
        testBuildInfoAndBootGuardParsing()
        testBreakingGates()
        testDifferentialPlanner()
        testDualSlotUnixnuTomlPatcher()
        testDeferredCommitAndRollbackStateMachine()
        testCompliantSchemaV2SourceBuildAndOssOnly()
        testVrootContentDigestAndLocalOwnerKeyCompatibility()
        print("PASS: ota_updater_swift_test (8/8 suites: Ed25519 sig, build_info/boot_guard parse, breaking gates, SHA-256 diff planner, dual-slot toml, deferred commit/rollback, schema v2 compliant source_build & oss_only, VROOTC01 local-key compatibility 100% GREEN)")
    }
}
