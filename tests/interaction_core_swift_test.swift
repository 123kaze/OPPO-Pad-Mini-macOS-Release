// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side real-source Swift unit tests for OPDInteractionCore.swift:
//   1. Rotation normalization & Quartz <-> AppKit rect conversion
//   2. Adaptable window filtering (resizable, non-minimized, non-fullscreen, standard window)
//   3. Rotation window adaptation geometry (near-full, single-axis full, proportional, same-orientation, min floor)
//   4. Post-resize origin clamping when app enforces a larger minSize
//   5. Double-tap detector (native clickCount == 2, touch-synthesized clickCount == 1, jitter/timeout/triple-tap)
//   6. Focused input hit-testing with tolerance and empty-frame fallback

import CoreGraphics
import Foundation

private var failures = 0

private func check(_ cond: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    if !cond {
        fputs("FAIL [\(file):\(line)]: \(msg)\n", stderr)
        failures += 1
    }
}

private func checkRect(_ a: CGRect?, _ b: CGRect, tol: CGFloat = 1.5, _ msg: String, file: StaticString = #file, line: UInt = #line) {
    guard let a else {
        fputs("FAIL [\(file):\(line)]: \(msg) — got nil, expected \(b)\n", stderr)
        failures += 1
        return
    }
    let ok = abs(a.minX - b.minX) <= tol
        && abs(a.minY - b.minY) <= tol
        && abs(a.width - b.width) <= tol
        && abs(a.height - b.height) <= tol
    if !ok {
        fputs("FAIL [\(file):\(line)]: \(msg) — got \(a), expected \(b)\n", stderr)
        failures += 1
    }
}

@main
struct InteractionCoreSwiftTest {
    static func main() {
        testRotationAndCoords()
        testAdaptableWindowFilter()
        testWindowAdaptGeometry()
        testClampOriginAfterResize()
        testDoubleTapDetector()
        testPointMatchesFocusedInput()

        if failures > 0 {
            fputs("FAILED: interaction_core_swift_test (\(failures) failures)\n", stderr)
            exit(1)
        }
        print("PASS: interaction_core_swift_test (6/6 suites: rotation/coords + AX filter + adapt geometry + clamp + double-tap + hit-test 100% GREEN)")
    }

    private static func testRotationAndCoords() {
        check(opdNormalizeRotationDeg(0) == 0, "norm 0")
        check(opdNormalizeRotationDeg(90) == 90, "norm 90")
        check(opdNormalizeRotationDeg(180) == 180, "norm 180")
        check(opdNormalizeRotationDeg(270) == 270, "norm 270")
        check(opdNormalizeRotationDeg(-90) == 270, "norm -90")
        check(opdNormalizeRotationDeg(450) == 90, "norm 450")

        check(!opdIsLandscapeRotation(0), "0 is portrait")
        check(opdIsLandscapeRotation(90), "90 is landscape")
        check(!opdIsLandscapeRotation(180), "180 is portrait")
        check(opdIsLandscapeRotation(270), "270 is landscape")

        let q = CGRect(x: 100, y: 24, width: 1000, height: 700)
        let ak = opdQuartzToAppKitRect(q, primaryScreenMaxY: 840)
        checkRect(ak, CGRect(x: 100, y: 116, width: 1000, height: 700), "quartz -> appkit")
        let back = opdAppKitToQuartzRect(ak, primaryScreenMaxY: 840)
        checkRect(back, q, "appkit -> quartz roundtrip")

        let landVF = CGRect(x: 0, y: 60, width: 1260, height: 756)
        let portVF = CGRect(x: 0, y: 60, width: 840, height: 1176)
        check(opdShouldTriggerRotationAdapt(oldDeg: 270, newDeg: 0, oldVisible: landVF, newVisible: portVF), "270->0 triggers")
        check(!opdShouldTriggerRotationAdapt(oldDeg: 270, newDeg: 270, oldVisible: landVF, newVisible: CGRect(x: 0, y: 50, width: 1008, height: 600)), "same deg scale change ignored")
    }

    private static func testAdaptableWindowFilter() {
        check(opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "standard resizable")
        check(opdIsAdaptableWindow(role: "AXWindow", subrole: "", isMinimized: false, isFullScreen: false, isSizeSettable: true), "empty subrole resizable")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: false), "fixed size rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: true, isFullScreen: false, isSizeSettable: true), "minimized rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: true, isSizeSettable: true), "fullscreen rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXDialog", isMinimized: false, isFullScreen: false, isSizeSettable: true), "dialog rejected")
        check(!opdIsAdaptableWindow(role: "AXWindow", subrole: "AXFloatingWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "floating rejected")
        check(!opdIsAdaptableWindow(role: "AXSheet", subrole: "AXStandardWindow", isMinimized: false, isFullScreen: false, isSizeSettable: true), "sheet rejected")
    }

    private static func testWindowAdaptGeometry() {
        let landVF = CGRect(x: 0, y: 60, width: 1260, height: 756)
        let portVF = CGRect(x: 0, y: 60, width: 840, height: 1176)

        // 1. Near-full window fills new visible frame in both directions
        let nearFullLand = CGRect(x: 8, y: 66, width: 1244, height: 740)
        checkRect(opdComputeAdaptedWindowFrame(current: nearFullLand, oldVisible: landVF, newVisible: portVF), portVF, "near-full land -> port")
        checkRect(opdComputeAdaptedWindowFrame(current: portVF, oldVisible: portVF, newVisible: landVF), landVF, "full port -> land")

        // 2. Same-orientation (90 <-> 270): in-bounds stays nil, out-of-bounds clamps
        let mid = CGRect(x: 200, y: 120, width: 600, height: 500)
        check(opdComputeAdaptedWindowFrame(current: mid, oldVisible: landVF, newVisible: landVF) == nil, "same orient in-bounds unchanged")
        let oob = CGRect(x: 900, y: 120, width: 600, height: 500)
        checkRect(opdComputeAdaptedWindowFrame(current: oob, oldVisible: landVF, newVisible: landVF), CGRect(x: 660, y: 120, width: 600, height: 500), "same orient oob clamped")

        // 3. Single-axis near-full width: stays full width, height scales proportionally
        let wideOnly = CGRect(x: 0, y: 400, width: 1260, height: 378) // ratioH = 0.5
        if let adapted = opdComputeAdaptedWindowFrame(current: wideOnly, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.width - 840) <= 1, "wideOnly stays full width: \(adapted)")
            check(abs(adapted.height - 588) <= 2, "wideOnly scales height to 50%: \(adapted)")
            check(adapted.minX >= portVF.minX && adapted.maxX <= portVF.maxX && adapted.minY >= portVF.minY && adapted.maxY <= portVF.maxY, "wideOnly inside portVF")
        } else {
            check(false, "wideOnly should adapt")
        }

        // 4. Centered non-full window preserves centered alignment and scales cleanly
        let centered = CGRect(x: 315, y: 249, width: 630, height: 378) // 50% x 50%, centered
        if let adapted = opdComputeAdaptedWindowFrame(current: centered, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.width - 420) <= 2 && abs(adapted.height - 588) <= 2, "centered 50% scaled: \(adapted)")
            check(abs(adapted.midX - portVF.midX) <= 2 && abs(adapted.midY - portVF.midY) <= 2, "centered stays centered: \(adapted)")
        } else {
            check(false, "centered should adapt")
        }

        // 5. Left-docked window stays left-docked
        let leftWin = CGRect(x: 0, y: 60, width: 630, height: 756) // 50% x 100%, left
        if let adapted = opdComputeAdaptedWindowFrame(current: leftWin, oldVisible: landVF, newVisible: portVF) {
            check(abs(adapted.minX - 0) <= 1, "leftWin stays left: \(adapted)")
            check(abs(adapted.height - 1176) <= 1, "leftWin stays full height: \(adapted)")
        } else {
            check(false, "leftWin should adapt")
        }

        // 6. Small window avoids getting crushed below min floor (360x320)
        let smallPort = CGRect(x: 170, y: 400, width: 500, height: 400) // ratioH = 400/1176 = 0.34 -> 257 < 320
        if let adapted = opdComputeAdaptedWindowFrame(current: smallPort, oldVisible: portVF, newVisible: landVF) {
            check(adapted.height >= 320, "small window height floor respected: \(adapted)")
        } else {
            check(false, "smallPort should adapt")
        }
    }

    private static func testClampOriginAfterResize() {
        let vf = CGRect(x: 0, y: 60, width: 672, height: 924)
        // Fits cleanly -> nil
        check(opdClampOriginAfterResize(actual: CGRect(x: 10, y: 100, width: 600, height: 500), targetVisible: vf) == nil, "fits cleanly -> nil")
        // Overflows right edge due to minSize
        if let pt = opdClampOriginAfterResize(actual: CGRect(x: 200, y: 100, width: 600, height: 500), targetVisible: vf) {
            check(abs(pt.x - 72) <= 1 && abs(pt.y - 100) <= 1, "right overflow pushed left: \(pt)")
        } else {
            check(false, "right overflow should clamp")
        }
        // Wider than visible frame -> pin left edge at minX
        if let pt = opdClampOriginAfterResize(actual: CGRect(x: 50, y: 100, width: 720, height: 500), targetVisible: vf) {
            check(abs(pt.x - 0) <= 1, "wider than screen pinned left: \(pt)")
        } else {
            check(false, "wider than screen should clamp")
        }
    }

    private static func testDoubleTapDetector() {
        var det = OPDDoubleTapDetector()
        // Native clickCount == 2
        check(!det.recordMouseDown(timestamp: 1.00, location: CGPoint(x: 100, y: 200), clickCount: 1), "native 1st click")
        check(det.recordMouseDown(timestamp: 1.15, location: CGPoint(x: 102, y: 198), clickCount: 2), "native 2nd click")
        // Triple click does not re-trigger
        check(!det.recordMouseDown(timestamp: 1.28, location: CGPoint(x: 102, y: 198), clickCount: 3), "triple click ignored")

        // Touch-synthesized clickCount == 1 pair within interval & jitter tolerance
        check(!det.recordMouseDown(timestamp: 2.00, location: CGPoint(x: 300, y: 400), clickCount: 1), "touch 1st tap")
        check(det.recordMouseDown(timestamp: 2.22, location: CGPoint(x: 314, y: 412), clickCount: 1), "touch 2nd tap (18.4pt jitter)")
        // Immediate 3rd tap starts a fresh sequence (not another double tap)
        check(!det.recordMouseDown(timestamp: 2.38, location: CGPoint(x: 314, y: 412), clickCount: 1), "touch 3rd tap resets")

        // Too far apart in distance
        det.reset()
        check(!det.recordMouseDown(timestamp: 3.00, location: CGPoint(x: 100, y: 100), clickCount: 1), "far 1st")
        check(!det.recordMouseDown(timestamp: 3.15, location: CGPoint(x: 160, y: 100), clickCount: 1), "far 2nd rejected")

        // Too slow
        det.reset()
        check(!det.recordMouseDown(timestamp: 4.00, location: CGPoint(x: 100, y: 100), clickCount: 1, maxInterval: 0.40), "slow 1st")
        check(!det.recordMouseDown(timestamp: 4.55, location: CGPoint(x: 101, y: 100), clickCount: 1, maxInterval: 0.40), "slow 2nd rejected")

        // Reset cancels pending tap
        det.reset()
        check(!det.recordMouseDown(timestamp: 5.00, location: CGPoint(x: 100, y: 100), clickCount: 1), "reset 1st")
        det.reset()
        check(!det.recordMouseDown(timestamp: 5.10, location: CGPoint(x: 100, y: 100), clickCount: 1), "after reset 2nd")
    }

    private static func testPointMatchesFocusedInput() {
        let box = CGRect(x: 200, y: 600, width: 400, height: 36)
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 350, y: 618), focusedFrame: box), "inside box")
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 190, y: 644), focusedFrame: box, tolerance: 16), "within tolerance")
        check(!opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 50, y: 100), focusedFrame: box, tolerance: 16), "outside box")
        check(opdPointMatchesFocusedInput(clickPoint: CGPoint(x: 50, y: 100), focusedFrame: .zero), "empty frame allowed")
    }
}
