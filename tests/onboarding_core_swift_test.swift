// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDOnboardingCore.swift:
//   1. Dynamic conditional step list (skip uninstalled OPDUnlock / OPDPenBridge, respect forcedStep)
//   2. Launch policy guardrails (LoginWindow never opens, OPD_SKIP_ONBOARDING=1/true/yes, version gate)
//   3. CLI step argument parser
//   4. 8.8-inch Landscape (2.0x / 2.5x / 2.625x) & Portrait window geometry clamping & centering
//   5. Navigator state machine (forward/back direction tracking, jump, async step reconciliation)
//   6. Shared onboarding_state.json round-trip persistence

import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

@main
struct OnboardingCoreSwiftTest {
    static func main() {
        testDynamicSteps()
        testLaunchPolicyGuardrails()
        testStepArgParsing()
        testWindowGeometry()
        testNavigatorTransitions()
        testSharedStatePersistence()

        if failures > 0 {
            fputs("FAILED: onboarding_core_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: onboarding_core_swift_test (6/6 suites: dynamic-steps + launch-guardrails + arg-parse + 8.8-geometry + navigator + persistence 100% GREEN)")
    }

    private static func testDynamicSteps() {
        let minimal = OPDOnboardingEnvironment(unlockDaemonReachable: false, penBridgeInstalled: false)
        check(minimal.activeSteps() == [.hello, .touch, .keyboard, .display, .usb, .ready],
              "minimal suite should skip unlock and pencil")

        let withUnlock = OPDOnboardingEnvironment(unlockDaemonReachable: true, penBridgeInstalled: false)
        check(withUnlock.activeSteps() == [.hello, .touch, .keyboard, .display, .usb, .unlock, .ready],
              "unlock reachable should include .unlock only")

        let withPen = OPDOnboardingEnvironment(unlockDaemonReachable: false, penBridgeInstalled: true)
        check(withPen.activeSteps() == [.hello, .touch, .keyboard, .display, .usb, .pencil, .ready],
              "pen installed should include .pencil only")

        let full = OPDOnboardingEnvironment(unlockDaemonReachable: true, penBridgeInstalled: true)
        check(full.activeSteps() == [.hello, .touch, .keyboard, .display, .usb, .unlock, .pencil, .ready],
              "full suite should include all 8 screens")

        // Forced step overrides conditional hiding
        check(minimal.activeSteps(forcedStep: .pencil).contains(.pencil),
              "forcedStep=.pencil must include .pencil even if uninstalled")
        check(minimal.activeSteps(includeAllOptional: true).count == 8,
              "includeAllOptional must expose all 8 screens")

        // Firmware missing helper
        check(!minimal.hasMissingFirmware, "default env has firmware present")
        var noVpu = minimal
        noVpu.vpuFirmwarePresent = false
        check(noVpu.hasMissingFirmware, "missing vpu40_1v.mbn flags hasMissingFirmware")
    }

    private static func testLaunchPolicyGuardrails() {
        // Fresh Aqua launch -> should auto-present
        check(OPDOnboardingLaunchPolicy.shouldAutoPresent(
            isLoginWindow: false, skipEnv: nil, skipDefault: false, completedVersion: 0
        ), "fresh Aqua session should auto-present")

        // LoginWindow -> NEVER auto-present
        check(!OPDOnboardingLaunchPolicy.shouldAutoPresent(
            isLoginWindow: true, skipEnv: nil, skipDefault: false, completedVersion: 0
        ), "LoginWindow must NEVER auto-present onboarding")

        // OPD_SKIP_ONBOARDING env variants -> NEVER auto-present (protects pad_ui.py / CI)
        for v in ["1", "true", "TRUE", "yes", " 1 "] {
            check(!OPDOnboardingLaunchPolicy.shouldAutoPresent(
                isLoginWindow: false, skipEnv: v, skipDefault: false, completedVersion: 0
            ), "OPD_SKIP_ONBOARDING=\(v) must suppress auto-present")
        }
        check(OPDOnboardingLaunchPolicy.shouldAutoPresent(
            isLoginWindow: false, skipEnv: "0", skipDefault: false, completedVersion: 0
        ), "OPD_SKIP_ONBOARDING=0 should still allow auto-present")

        // UserDefaults skip -> suppress
        check(!OPDOnboardingLaunchPolicy.shouldAutoPresent(
            isLoginWindow: false, skipEnv: nil, skipDefault: true, completedVersion: 0
        ), "skipDefault=true must suppress auto-present")

        // Already completed current version -> suppress
        check(!OPDOnboardingLaunchPolicy.shouldAutoPresent(
            isLoginWindow: false, skipEnv: nil, skipDefault: false, completedVersion: 1, currentVersion: 1
        ), "completedVersion == currentVersion must suppress auto-present")

        // Future onboarding version upgrade -> re-present
        check(OPDOnboardingLaunchPolicy.shouldAutoPresent(
            isLoginWindow: false, skipEnv: nil, skipDefault: false, completedVersion: 1, currentVersion: 2
        ), "older completedVersion should allow v2 onboarding")
    }

    private static func testStepArgParsing() {
        check(OPDOnboardingLaunchPolicy.parseStepArgument("hello") == .hello, "parse hello")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("0") == .hello, "parse 0")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("touch") == .touch, "parse touch")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("kbd") == .keyboard, "parse kbd")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("look") == .display, "parse look")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("usb") == .usb, "parse usb")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("OTG") == .usb, "parse OTG case-insensitive")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("PIN") == .unlock, "parse PIN case-insensitive")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("pen") == .pencil, "parse pen")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("done") == .ready, "parse done")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("") == nil, "empty returns nil")
        check(OPDOnboardingLaunchPolicy.parseStepArgument("nonexistent") == nil, "unknown returns nil")
    }

    private static func testWindowGeometry() {
        // 8.8" Landscape 2.5x HiDPI (1008 x 642 visibleFrame)
        let land25 = CGRect(x: 0, y: 0, width: 1008, height: 642)
        let f25 = OPDOnboardingWindowGeometry.targetFrame(for: land25)
        check(f25.width == 760 && f25.height == 548, "2.5x landscape should be 760x548, got \(f25)")
        check(land25.contains(f25), "2.5x landscape frame must stay inside visibleFrame")

        // 8.8" Landscape 2.625x HiDPI (960 x 610 visibleFrame)
        let land2625 = CGRect(x: 0, y: 0, width: 960, height: 610)
        let f2625 = OPDOnboardingWindowGeometry.targetFrame(for: land2625)
        check(land2625.contains(f2625), "2.625x landscape frame must stay inside visibleFrame, got \(f2625)")
        check(f2625.width <= 760 && f2625.height <= 548, "2.625x clamped cleanly")

        // 8.8" Portrait 2.5x HiDPI (672 x 978 visibleFrame)
        let port25 = CGRect(x: 0, y: 0, width: 672, height: 978)
        let fp = OPDOnboardingWindowGeometry.targetFrame(for: port25)
        check(fp.width == 600 && fp.height == 700, "2.5x portrait should be 600x700, got \(fp)")
        check(port25.contains(fp), "2.5x portrait frame must stay inside visibleFrame")
        check(abs(fp.midX - port25.midX) <= 1.0 && abs(fp.midY - port25.midY) <= 1.0, "portrait centered")
    }

    private static func testNavigatorTransitions() {
        var nav = OPDOnboardingNavigator(steps: [.hello, .touch, .keyboard, .display, .ready])
        check(nav.currentStep == .hello, "starts at hello")
        check(!nav.canGoBack && nav.canGoNext, "cannot go back at start")
        check(!nav.goBack(), "goBack at start returns false")

        check(nav.goNext() && nav.currentStep == .touch && nav.lastDirection == 1, "goNext -> touch (+1)")
        check(nav.goNext() && nav.currentStep == .keyboard && nav.lastDirection == 1, "goNext -> keyboard (+1)")
        check(nav.goBack() && nav.currentStep == .touch && nav.lastDirection == -1, "goBack -> touch (-1)")
        check(nav.jump(to: .ready) && nav.currentStep == .ready && nav.lastDirection == 1, "jump forward -> ready (+1)")
        check(!nav.canGoNext && !nav.goNext(), "cannot advance past ready")
        check(nav.jump(to: .hello) && nav.currentStep == .hello && nav.lastDirection == -1, "jump back -> hello (-1)")

        // Async probe reconciliation keeps current step intact
        nav.updateSteps([.hello, .touch, .keyboard, .display, .usb, .unlock, .pencil, .ready])
        check(nav.currentStep == .hello && nav.steps.count == 8, "updateSteps preserves current step")
    }

    private static func testSharedStatePersistence() {
        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("opd_onboarding_test_\(UUID().uuidString)", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }
        let file = tmpDir.appendingPathComponent("OPD2515/onboarding_state.json")

        let expected = OPDOnboardingSharedState(completedVersion: 1, completedAtEpochSec: 1797746400)
        do {
            try OPDOnboardingSharedState.save(expected, to: file)
            let loaded = OPDOnboardingSharedState.load(from: file)
            check(loaded == expected, "shared onboarding_state.json round-trip mismatch")
        } catch {
            check(false, "save failed: \(error)")
        }
    }
}
