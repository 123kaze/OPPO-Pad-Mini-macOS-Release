// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, zero-AppKit geometry & interaction logic shared by:
//   - OPDRotationWindowAdapter (auto-adapt active resizable window after rotation)
//   - OPDFocusMonitor (double-tap focused input area to show virtual keyboard)
//   - Host-side Gate C unit tests (tests/interaction_core_swift_test.swift)

import CoreGraphics
import Foundation

// MARK: - Display Rotation & Coordinate Helpers

public func opdNormalizeRotationDeg(_ deg: Int) -> Int {
    let m = ((deg % 360) + 360) % 360
    switch m {
    case 45..<135:  return 90
    case 135..<225: return 180
    case 225..<315: return 270
    default:        return 0
    }
}

public func opdIsLandscapeRotation(_ deg: Int) -> Bool {
    opdNormalizeRotationDeg(deg) % 180 != 0
}

/// Converts a Quartz global top-left-origin rect to AppKit global bottom-left-origin coordinates.
/// `primaryScreenMaxY` is the height (`frame.maxY`) of the primary display (`NSScreen.screens.first`).
public func opdQuartzToAppKitRect(_ quartzRect: CGRect, primaryScreenMaxY: CGFloat) -> CGRect {
    guard !quartzRect.isNull else { return .zero }
    return CGRect(
        x: quartzRect.origin.x,
        y: primaryScreenMaxY - quartzRect.origin.y - quartzRect.size.height,
        width: quartzRect.size.width,
        height: quartzRect.size.height
    )
}

/// Converts an AppKit global bottom-left-origin rect to Quartz global top-left-origin coordinates.
public func opdAppKitToQuartzRect(_ appKitRect: CGRect, primaryScreenMaxY: CGFloat) -> CGRect {
    guard !appKitRect.isNull else { return .zero }
    return CGRect(
        x: appKitRect.origin.x,
        y: primaryScreenMaxY - appKitRect.origin.y - appKitRect.size.height,
        width: appKitRect.size.width,
        height: appKitRect.size.height
    )
}

// MARK: - Active Window Rotation Adaptation

public func opdIsAdaptableWindow(
    role: String,
    subrole: String,
    isMinimized: Bool,
    isFullScreen: Bool,
    isSizeSettable: Bool
) -> Bool {
    guard isSizeSettable, !isMinimized, !isFullScreen else { return false }
    if !role.isEmpty && role != "AXWindow" { return false }
    if !subrole.isEmpty && subrole != "AXStandardWindow" { return false }
    return true
}

public func opdShouldTriggerRotationAdapt(
    oldDeg: Int,
    newDeg: Int,
    oldVisible: CGRect,
    newVisible: CGRect
) -> Bool {
    guard oldVisible.width >= 200, oldVisible.height >= 200,
          newVisible.width >= 200, newVisible.height >= 200 else {
        return false
    }
    return opdNormalizeRotationDeg(oldDeg) != opdNormalizeRotationDeg(newDeg)
}

/// Computes the adapted frame for a resizable window (in a uniform coordinate space such as AppKit)
/// when the display rotates from `oldVisible` to `newVisible`.
/// Returns `nil` if the window already matches the target within `2 pt` on every edge.
public func opdComputeAdaptedWindowFrame(
    current: CGRect,
    oldVisible: CGRect,
    newVisible: CGRect
) -> CGRect? {
    guard current.width >= 40, current.height >= 40,
          oldVisible.width >= 200, oldVisible.height >= 200,
          newVisible.width >= 200, newVisible.height >= 200 else {
        return nil
    }

    let sameDims = abs(oldVisible.width - newVisible.width) <= 4.0
        && abs(oldVisible.height - newVisible.height) <= 4.0

    let targetW: CGFloat
    let targetH: CGFloat
    let targetX: CGFloat
    let targetY: CGFloat

    if sameDims {
        // Same-orientation rotation (e.g. 90 <-> 270 or 0 <-> 180): keep frame unless out of bounds.
        let tol: CGFloat = 2.0
        let fits = current.minX >= newVisible.minX - tol
            && current.maxX <= newVisible.maxX + tol
            && current.minY >= newVisible.minY - tol
            && current.maxY <= newVisible.maxY + tol
        if fits { return nil }
        targetW = round(min(current.width, newVisible.width))
        targetH = round(min(current.height, newVisible.height))
        targetX = round(min(max(current.minX, newVisible.minX), newVisible.maxX - targetW))
        targetY = round(min(max(current.minY, newVisible.minY), newVisible.maxY - targetH))
    } else {
        let ratioW = min(max(current.width / oldVisible.width, 0.0), 1.5)
        let ratioH = min(max(current.height / oldVisible.height, 0.0), 1.5)
        let nearFullW = ratioW >= 0.90 || current.width >= oldVisible.width - 24.0
        let nearFullH = ratioH >= 0.86 || current.height >= oldVisible.height - 24.0
        let nearFullBoth = (ratioW >= 0.88 && ratioH >= 0.82)
            || (current.width >= oldVisible.width - 24.0 && current.height >= oldVisible.height - 24.0)

        if nearFullBoth {
            targetW = round(newVisible.width)
            targetH = round(newVisible.height)
            targetX = round(newVisible.minX)
            targetY = round(newVisible.minY)
        } else {
            let minW = min(newVisible.width, min(current.width, 360.0))
            let minH = min(newVisible.height, min(current.height, 320.0))

            if nearFullW {
                targetW = round(newVisible.width)
                let scaledH = round(newVisible.height * min(ratioH, 1.0))
                targetH = min(round(newVisible.height), max(scaledH, round(minH)))
            } else if nearFullH {
                targetH = round(newVisible.height)
                let scaledW = round(newVisible.width * min(ratioW, 1.0))
                targetW = min(round(newVisible.width), max(scaledW, round(minW)))
            } else {
                let scaledW = round(newVisible.width * min(ratioW, 1.0))
                let scaledH = round(newVisible.height * min(ratioH, 1.0))
                targetW = min(round(newVisible.width), max(scaledW, round(minW)))
                targetH = min(round(newVisible.height), max(scaledH, round(minH)))
            }

            let oldSlackX = oldVisible.width - current.width
            let oldSlackY = oldVisible.height - current.height
            let relX: CGFloat = oldSlackX > 1.0
                ? min(max((current.minX - oldVisible.minX) / oldSlackX, 0.0), 1.0)
                : 0.5
            let relY: CGFloat = oldSlackY > 1.0
                ? min(max((current.minY - oldVisible.minY) / oldSlackY, 0.0), 1.0)
                : 0.5

            let newSlackX = max(0.0, newVisible.width - targetW)
            let newSlackY = max(0.0, newVisible.height - targetH)
            targetX = round(min(max(newVisible.minX + relX * newSlackX, newVisible.minX), newVisible.maxX - targetW))
            targetY = round(min(max(newVisible.minY + relY * newSlackY, newVisible.minY), newVisible.maxY - targetH))
        }
    }

    let result = CGRect(x: targetX, y: targetY, width: targetW, height: targetH)
    if abs(result.minX - current.minX) < 2.0
        && abs(result.minY - current.minY) < 2.0
        && abs(result.width - current.width) < 2.0
        && abs(result.height - current.height) < 2.0 {
        return nil
    }
    return result
}

/// After attempting to resize a window, an app may enforce a larger `minSize` than requested.
/// Returns a clamped origin (keeping the top-left / visible portion on screen) if `actual`
/// overflows `targetVisible` by more than `2 pt`.
public func opdClampOriginAfterResize(actual: CGRect, targetVisible: CGRect) -> CGPoint? {
    guard actual.width >= 1, actual.height >= 1,
          targetVisible.width >= 1, targetVisible.height >= 1 else {
        return nil
    }
    let clampedX: CGFloat
    if actual.width >= targetVisible.width {
        clampedX = targetVisible.minX
    } else {
        clampedX = min(max(actual.minX, targetVisible.minX), targetVisible.maxX - actual.width)
    }

    let clampedY: CGFloat
    if actual.height >= targetVisible.height {
        // In AppKit coords, maxY is the top edge (title bar); keep top edge pinned at visible maxY.
        clampedY = targetVisible.maxY - actual.height
    } else {
        clampedY = min(max(actual.minY, targetVisible.minY), targetVisible.maxY - actual.height)
    }

    let rx = round(clampedX)
    let ry = round(clampedY)
    if abs(rx - actual.minX) < 2.0 && abs(ry - actual.minY) < 2.0 {
        return nil
    }
    return CGPoint(x: rx, y: ry)
}

// MARK: - Double-Tap Focused Input Detection

/// Detects double-taps from both native `clickCount >= 2` mouse events and touch-synthesized
/// rapid `clickCount == 1` leftMouseDown pairs (with finger jitter tolerance).
public struct OPDDoubleTapDetector {
    private var lastDownTime: Double = -1.0
    private var lastDownLocation: CGPoint = .zero

    public init() {}

    public mutating func reset() {
        lastDownTime = -1.0
        lastDownLocation = .zero
    }

    public mutating func recordMouseDown(
        timestamp: Double,
        location: CGPoint,
        clickCount: Int,
        maxInterval: Double = 0.45,
        maxDistance: CGFloat = 28.0
    ) -> Bool {
        if clickCount >= 2 {
            reset()
            return clickCount == 2
        }
        let dt = timestamp - lastDownTime
        let dist = hypot(location.x - lastDownLocation.x, location.y - lastDownLocation.y)
        if lastDownTime >= 0.0 && dt >= 0.02 && dt <= maxInterval && dist <= maxDistance {
            reset()
            return true
        }
        lastDownTime = timestamp
        lastDownLocation = location
        return false
    }
}

/// Checks whether a click point lies inside (or within `tolerance` of) the focused input element frame.
/// If the element reports an empty/unknown frame, returns `true` so custom inputs without AX geometry still work.
public func opdPointMatchesFocusedInput(
    clickPoint: CGPoint,
    focusedFrame: CGRect,
    tolerance: CGFloat = 16.0
) -> Bool {
    if focusedFrame.isNull || focusedFrame.isEmpty || focusedFrame.width <= 1.0 || focusedFrame.height <= 1.0 {
        return true
    }
    return focusedFrame.insetBy(dx: -tolerance, dy: -tolerance).contains(clickPoint)
}
