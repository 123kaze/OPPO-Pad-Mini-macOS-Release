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
    let rawBuild = "release=v0.3.2 git=1552facd sha=1552facd abi=v1 boot=esp vroot=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef esp_found=1 esp_rw=0 built=Dec_20_2026_07:45:00 model=OPD2515 klog_ring=262144"
    let bi = OPDBuildInfo.parse(rawBuild)
    expect(bi.release == "v0.3.2", "release parse")
    expect(bi.git == "1552facd", "git parse")
    expect(bi.abi == "v1", "abi parse")
    expect(bi.boot == "esp", "boot parse")
    expect(bi.vroot == "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", "vroot parse")
    expect(bi.espFound && !bi.espRw, "esp flags parse")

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
        print("PASS: ota_updater_swift_test (7/7 suites: Ed25519 sig, build_info/boot_guard parse, breaking gates, SHA-256 diff planner, dual-slot toml, deferred commit/rollback, schema v2 compliant source_build & oss_only 100% GREEN)")
    }
}
