// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C pure Swift unit test for OPDTouchControl "系统更新" UI state machine
// (`OPDUpdateStateCore.swift` + `OPDUpdaterCore.swift`).

import Foundation

private func expect(_ cond: @autoclosure () -> Bool, _ msg: String) {
    if !cond() {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

private func testBannerOrderingAndCanaryPromote() {
    let rb = OPDRollbackRecord(
        failedRelease: "v0.3.3",
        failedGitSha: "deadbeef",
        detectedAt: "2026-12-20T00:00:00Z",
        fails: 2,
        tripped: true,
        reason: "Boot Guard tripped"
    )
    let st = OPDUpdaterStatus(
        buildInfo: OPDBuildInfo(release: "v0.3.3", git: "cafe1234", abi: "v1", boot: "esp", espFound: true),
        bootGuard: OPDBootGuardInfo(sdamOk: true, state: "valid", slot: "next", pending: false, fails: 0, tripped: false, confirmed: true),
        currentSlot: "next",
        defaultEntry: "macos-next",
        fallbackEntry: "macos-stable",
        maxFailures: 2,
        canPromoteStable: true,
        lastRollback: rb
    )
    let snap = OPDUpdateUIStateMachine.deriveSnapshot(status: st, checkResult: nil, phase: .idle)
    expect(snap.banners.count == 2, "must display rollback + canary promote banners (got \(snap.banners.count))")
    if case .autoRollbackDetected(let gotRb) = snap.banners[0] {
        expect(gotRb.failedRelease == "v0.3.3", "orange rollback warning must be first banner")
    } else {
        expect(false, "expected rollback banner first")
    }
    if case .canaryReadyToPromote(let rel, _) = snap.banners[1] {
        expect(rel == "v0.3.3", "canary promote banner must follow")
    } else {
        expect(false, "expected canary promote banner second")
    }
    expect(snap.slotBadgeText.contains("已验稳"), "confirmed next slot badge")
}

private func testPrimaryActionsAndBlockers() {
    let stEsp = OPDUpdaterStatus(
        buildInfo: OPDBuildInfo(release: "v0.3.2", git: "11111111", abi: "v1", boot: "esp", espFound: true),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let plan = OPDDiffPlan(items: [], totalBytes: 145_000_000, downloadBytes: 38_000_000, reusedBytes: 107_000_000, skippedCount: 3)
    let manifest = OPDOtaManifest(release: "v0.3.3")

    // 1. Clean online update available
    let resOk = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.3.3",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: true,
        manifest: manifest,
        blockers: [],
        diffPlan: plan
    )
    let snapOk = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resOk, phase: .available)
    expect(snapOk.primaryAction == .installUpdate(release: "v0.3.3", downloadBytes: 38_000_000, isLocal: false),
           "clean check must yield installUpdate action")
    expect(snapOk.diffSummary.contains("已跳过 3 项"), "diff summary must report skipped count")

    // 2. Blocked by ramdisk + missing firmware + efi + root vroot
    let blockers = [
        OPDGateBlocker(code: .ramdiskBoot, title: "RAMDisk", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .missingFirmware, title: "FW", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .efiVersionTooOld, title: "EFI", detail: "d", remediation: "r"),
        OPDGateBlocker(code: .rootVrootMismatch, title: "VRoot", detail: "d", remediation: "r"),
    ]
    let resBlocked = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.3.3",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: false,
        manifest: manifest,
        blockers: blockers,
        diffPlan: plan
    )
    let snapBlk = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resBlocked, phase: .blocked)
    expect(snapBlk.blockerCards.count == 4, "all 4 blocker cards must map cleanly")
    if case .blocked(let why) = snapBlk.primaryAction {
        expect(why == "RAMDisk", "primary action must surface first blocker")
    } else {
        expect(false, "blocked check must produce .blocked action")
    }

    // 3. Staged ready to reboot
    let snapStaged = OPDUpdateUIStateMachine.deriveSnapshot(status: stEsp, checkResult: resOk, phase: .stagedReadyToReboot(release: "v0.3.3"))
    expect(snapStaged.primaryAction == .rebootToTryCanary(release: "v0.3.3"), "staged state must show reboot CTA")
    expect(snapStaged.banners.contains(where: {
        if case .stagedAwaitingReboot(let r) = $0 { return r == "v0.3.3" }
        return false
    }), "staged awaiting reboot banner")

    // 4. Outdated v1.0.0 daemon banner + ossOnly fallback when source_build blocked by builder_not_ready
    let stOldDaemon = OPDUpdaterStatus(
        updaterVersion: "1.0.0",
        daemonReachable: true,
        buildInfo: OPDBuildInfo(release: "v0.5.0", git: "d5e45ff2", abi: "v1", boot: "esp", espFound: true),
        currentSlot: "stable",
        defaultEntry: "macos-stable",
        fallbackEntry: "macos-stable",
        maxFailures: 2
    )
    let manifestWithComp = OPDOtaManifest(
        schemaVersion: 2,
        otaMode: "source_build",
        release: "v0.5.1",
        companions: [OPDOtaCompanion(id: "OPDTouchControl", bundleId: "org.unixnu.OPDTouchControl", installPath: "/Applications/OPDTouchControl.app", assetName: "tc.tar.gz", size: 4_200_000, sha256: "aaaa")]
    )
    let resBuilderBlocked = OPDCheckResult(
        source: "github_releases",
        releaseTag: "v0.5.1",
        signatureVerified: true,
        updateAvailable: true,
        canInstall: false,
        manifest: manifestWithComp,
        blockers: [OPDGateBlocker(code: .builderNotReady, title: "Builder", detail: "d", remediation: "r")],
        diffPlan: plan
    )
    let snapFallback = OPDUpdateUIStateMachine.deriveSnapshot(status: stOldDaemon, checkResult: resBuilderBlocked, phase: .blocked)
    expect(snapFallback.daemonNeedsUpgrade, "v1.0.0 reachable daemon must trigger daemonNeedsUpgrade")
    expect(snapFallback.banners.contains(where: {
        if case .daemonNeedsUpgrade(let cur, _, _) = $0 { return cur == "1.0.0" }
        return false
    }), "daemonNeedsUpgrade banner must be present")
    expect(snapFallback.canInstallOssOnly && snapFallback.ossOnlyBytes == 4_200_000, "builder_not_ready with signed companions must enable ossOnly fallback")
}

private func testLocalDropFilteringAndFormatting() {
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/opd2515-v0.3.3.opdpkg")), ".opdpkg accepted")
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/opd2515-macos-27.3-boot.img.zst")), ".img.zst accepted")
    expect(OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/boot.img")), ".img accepted")
    expect(!OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/readme.txt")), ".txt rejected")
    expect(!OPDUpdateUIStateMachine.isSupportedLocalPackageURL(URL(fileURLWithPath: "/tmp/foo.dmg")), ".dmg rejected")

    expect(OPDUpdateUIStateMachine.formatBytes(512) == "512 B", "bytes format")
    expect(OPDUpdateUIStateMachine.formatBytes(10 * 1024 * 1024) == "10.0 MiB", "MiB format")
}

@main
struct UpdateUIStateSwiftTestMain {
    static func main() {
        testBannerOrderingAndCanaryPromote()
        testPrimaryActionsAndBlockers()
        testLocalDropFilteringAndFormatting()
        print("PASS: update_ui_state_swift_test (3/3 suites: banner priority/canary promote, primary actions/4-gate blocker cards, local drop filter/format 100% GREEN)")
    }
}
