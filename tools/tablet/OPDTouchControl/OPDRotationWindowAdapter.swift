// SPDX-License-Identifier: BSD-2-Clause-Patent
// Automatically adapts the frontmost application's resizable standard window
// to fit the new visible screen frame after display rotation.
//
// Design:
//   - Captures a lock-free CGWindowList snapshot immediately before rotation so
//     WindowServer's temporary clamping does not erase the pre-rotation window size.
//   - Debounces NSApplication.didChangeScreenParametersNotification (~220 ms) so
//     SLSSetDisplayRotation + preserveHiDPIScale + Dock relayout settle first.
//   - Runs all cross-process AXUIElement IPC off @MainActor on a serial queue with
//     short messaging timeouts; stays completely idle (0% CPU, 0 prompts) if untrusted.

import AppKit
@preconcurrency import ApplicationServices
import CoreGraphics
import Foundation
import QuartzCore

@available(macOS 26.0, *)
@MainActor
final class OPDRotationWindowAdapter {
    static let prefKeyEnabled = "AutoResizeWindowOnRotation"

    var isEnabled: Bool = true {
        didSet {
            UserDefaults.standard.set(isEnabled, forKey: Self.prefKeyEnabled)
        }
    }

    var localMainWindowProvider: (() -> NSWindow?)?

    private struct WindowSnapshot: Sendable {
        let name: String
        let frameAppKit: CGRect
    }

    private struct PreRotationSnapshot: Sendable {
        let timestamp: CFTimeInterval
        let deg: Int
        let visibleFrame: CGRect
        let frontPid: pid_t
        let windows: [WindowSnapshot]
    }

    private let axQueue = DispatchQueue(label: "org.unixnu.opdtouch.winadapt", qos: .userInteractive)
    private var screenObserver: NSObjectProtocol?
    private var debounceWork: DispatchWorkItem?
    private var isStarted: Bool = false

    private var lastSettledDeg: Int = 0
    private var lastSettledVisible: CGRect = .zero
    private var pendingOldDeg: Int?
    private var pendingOldVisible: CGRect?
    private var preSnapshot: PreRotationSnapshot?

    private static let ignoredBundleIDs: Set<String> = [
        "com.apple.loginwindow",
        "com.apple.dock",
        "com.apple.Spotlight",
        "com.apple.notificationcenterui",
        "com.apple.controlcenter",
        "com.apple.ScreenSaver.Engine",
        "com.apple.SecurityAgent",
        "com.apple.coreservices.uiagent",
        "com.apple.UserNotificationCenter",
        "com.apple.universalAccessAuthWarn",
    ]

    init() {
        let ud = UserDefaults.standard
        if ud.object(forKey: Self.prefKeyEnabled) != nil {
            isEnabled = ud.bool(forKey: Self.prefKeyEnabled)
        }
    }

    func start() {
        guard !isStarted else { return }
        isStarted = true
        refreshBaseline()

        screenObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.handleScreenParametersChanged()
            }
        }
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        debounceWork?.cancel()
        debounceWork = nil
        if let obs = screenObserver {
            NotificationCenter.default.removeObserver(obs)
            screenObserver = nil
        }
    }

    /// Fast, non-blocking snapshot called right before SLSSetDisplayRotation runs.
    func capturePreRotationSnapshot() {
        guard isEnabled, Self.isSessionInteractive() else { return }
        let deg = Self.currentMainRotationDeg()
        guard let scr = Self.primaryScreen() else { return }
        let vf = scr.visibleFrame
        let maxY = scr.frame.maxY
        let frontPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? 0
        var wins: [WindowSnapshot] = []
        if frontPid > 0 {
            wins = Self.snapshotWindowsForPid(frontPid, primaryScreenMaxY: maxY)
        }
        preSnapshot = PreRotationSnapshot(
            timestamp: CACurrentMediaTime(),
            deg: deg,
            visibleFrame: vf,
            frontPid: frontPid,
            windows: wins
        )
        if pendingOldDeg == nil {
            pendingOldDeg = deg
            pendingOldVisible = vf
        }
    }

    private func refreshBaseline() {
        lastSettledDeg = Self.currentMainRotationDeg()
        lastSettledVisible = Self.primaryScreen()?.visibleFrame ?? .zero
    }

    private func handleScreenParametersChanged() {
        if pendingOldDeg == nil {
            pendingOldDeg = lastSettledDeg
            pendingOldVisible = lastSettledVisible
        }
        debounceWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            Task { @MainActor [weak self] in
                self?.onScreenParametersSettled()
            }
        }
        debounceWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.22, execute: work)
    }

    private func onScreenParametersSettled() {
        debounceWork = nil
        guard let scr = Self.primaryScreen() else {
            pendingOldDeg = nil
            pendingOldVisible = nil
            preSnapshot = nil
            return
        }
        let newDeg = Self.currentMainRotationDeg()
        let newVisible = scr.visibleFrame
        let primaryMaxY = scr.frame.maxY

        let oldDeg = pendingOldDeg ?? lastSettledDeg
        let oldVisible = pendingOldVisible ?? lastSettledVisible
        let snap = preSnapshot

        pendingOldDeg = nil
        pendingOldVisible = nil
        preSnapshot = nil
        lastSettledDeg = newDeg
        lastSettledVisible = newVisible

        guard isEnabled, Self.isSessionInteractive() else { return }
        guard opdShouldTriggerRotationAdapt(oldDeg: oldDeg, newDeg: newDeg, oldVisible: oldVisible, newVisible: newVisible) else {
            return
        }

        let effOldVisible: CGRect
        let validSnap: PreRotationSnapshot?
        if let snap, (CACurrentMediaTime() - snap.timestamp) < 2.5,
           snap.visibleFrame.width >= 200, snap.visibleFrame.height >= 200,
           opdNormalizeRotationDeg(snap.deg) == opdNormalizeRotationDeg(oldDeg) {
            effOldVisible = snap.visibleFrame
            validSnap = snap
        } else {
            effOldVisible = oldVisible
            validSnap = nil
        }

        adaptFrontmostWindow(
            oldDeg: oldDeg,
            newDeg: newDeg,
            oldVisible: effOldVisible,
            newVisible: newVisible,
            primaryMaxY: primaryMaxY,
            snapshot: validSnap
        )
    }

    private func adaptFrontmostWindow(
        oldDeg: Int,
        newDeg: Int,
        oldVisible: CGRect,
        newVisible: CGRect,
        primaryMaxY: CGFloat,
        snapshot: PreRotationSnapshot?
    ) {
        guard let front = NSWorkspace.shared.frontmostApplication else { return }
        let pid = front.processIdentifier
        let myPid = ProcessInfo.processInfo.processIdentifier
        let bundleID = front.bundleIdentifier ?? ""
        let appName = front.localizedName ?? bundleID

        if Self.ignoredBundleIDs.contains(bundleID) { return }
        guard front.activationPolicy == .regular else { return }

        // Fast path for our own OPDTouchControl Control Center window (works even without AX trust).
        if pid == myPid {
            guard let win = localMainWindowProvider?(),
                  win.isVisible,
                  !win.isMiniaturized,
                  !win.styleMask.contains(.fullScreen),
                  win.styleMask.contains(.resizable) else {
                return
            }
            let baseFrame: CGRect
            if let snapshot, snapshot.frontPid == pid,
               let matched = Self.matchSnapshotFrame(title: win.title, snapshots: snapshot.windows) {
                baseFrame = matched
            } else {
                baseFrame = win.frame
            }
            guard let target = opdComputeAdaptedWindowFrame(
                current: baseFrame,
                oldVisible: oldVisible,
                newVisible: newVisible
            ) else { return }
            win.setFrame(target, display: true, animate: false)
            if let clampedOrigin = opdClampOriginAfterResize(actual: win.frame, targetVisible: newVisible) {
                win.setFrameOrigin(clampedOrigin)
            }
            let actual = win.frame
            opdKbdPerfLog(String(
                format: "[win-adapt] local app=%@ pid=%d rot=%d->%d base=(%.0f,%.0f,%.0f,%.0f) target=(%.0f,%.0f,%.0f,%.0f) actual=(%.0f,%.0f,%.0f,%.0f)",
                appName, pid, oldDeg, newDeg,
                baseFrame.minX, baseFrame.minY, baseFrame.width, baseFrame.height,
                target.minX, target.minY, target.width, target.height,
                actual.minX, actual.minY, actual.width, actual.height
            ))
            return
        }

        guard AXIsProcessTrusted() else { return }
        let snapWindows = (snapshot?.frontPid == pid) ? (snapshot?.windows ?? []) : []

        axQueue.async {
            Self.adaptExternalWindowOffMain(
                pid: pid,
                appName: appName,
                oldDeg: oldDeg,
                newDeg: newDeg,
                oldVisible: oldVisible,
                newVisible: newVisible,
                primaryMaxY: primaryMaxY,
                snapWindows: snapWindows
            )
        }
    }

    private nonisolated static func adaptExternalWindowOffMain(
        pid: pid_t,
        appName: String,
        oldDeg: Int,
        newDeg: Int,
        oldVisible: CGRect,
        newVisible: CGRect,
        primaryMaxY: CGFloat,
        snapWindows: [WindowSnapshot]
    ) {
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)

        guard let (winElem, posSettable, title, liveQuartz) = findAdaptableWindow(in: appElem) else {
            return
        }

        let liveAppKit = opdQuartzToAppKitRect(liveQuartz, primaryScreenMaxY: primaryMaxY)
        let baseFrame: CGRect
        if let matched = matchSnapshotFrame(title: title, snapshots: snapWindows) {
            baseFrame = matched
        } else {
            baseFrame = liveAppKit
        }

        guard let targetAppKit = opdComputeAdaptedWindowFrame(
            current: baseFrame,
            oldVisible: oldVisible,
            newVisible: newVisible
        ) else { return }

        // Skip if the live window is already at target (e.g. WindowServer already matched it).
        if abs(liveAppKit.minX - targetAppKit.minX) < 2.0
            && abs(liveAppKit.minY - targetAppKit.minY) < 2.0
            && abs(liveAppKit.width - targetAppKit.width) < 2.0
            && abs(liveAppKit.height - targetAppKit.height) < 2.0 {
            return
        }

        // Temporarily disable AXEnhancedUserInterface only if already enabled (prevents Electron/Chrome
        // from animating or dropping programmatic AXPosition/AXSize updates).
        let enhancedAttr = "AXEnhancedUserInterface" as CFString
        var hadEnhanced = false
        var enhRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, enhancedAttr, &enhRef) == .success,
           let n = enhRef as? NSNumber, n.boolValue {
            hadEnhanced = true
            AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanFalse)
        }
        defer {
            if hadEnhanced {
                AXUIElementSetAttributeValue(appElem, enhancedAttr, kCFBooleanTrue)
            }
        }

        let targetQuartz = opdAppKitToQuartzRect(targetAppKit, primaryScreenMaxY: primaryMaxY)
        if posSettable {
            setPointAttr(winElem, attr: kAXPositionAttribute, value: targetQuartz.origin)
        }
        setSizeAttr(winElem, attr: kAXSizeAttribute, value: targetQuartz.size)

        // Read back actual frame and clamp origin if the app's minSize forced overflow.
        var actualQuartz = readRect(winElem) ?? targetQuartz
        var actualAppKit = opdQuartzToAppKitRect(actualQuartz, primaryScreenMaxY: primaryMaxY)
        if posSettable, let clampedOrigin = opdClampOriginAfterResize(actual: actualAppKit, targetVisible: newVisible) {
            let clampedAppKit = CGRect(origin: clampedOrigin, size: actualAppKit.size)
            let clampedQuartz = opdAppKitToQuartzRect(clampedAppKit, primaryScreenMaxY: primaryMaxY)
            setPointAttr(winElem, attr: kAXPositionAttribute, value: clampedQuartz.origin)
            actualQuartz = readRect(winElem) ?? clampedQuartz
            actualAppKit = opdQuartzToAppKitRect(actualQuartz, primaryScreenMaxY: primaryMaxY)
        }

        opdKbdPerfLog(String(
            format: "[win-adapt] app=%@ pid=%d rot=%d->%d base=(%.0f,%.0f,%.0f,%.0f) target=(%.0f,%.0f,%.0f,%.0f) actual=(%.0f,%.0f,%.0f,%.0f)",
            appName, pid, oldDeg, newDeg,
            baseFrame.minX, baseFrame.minY, baseFrame.width, baseFrame.height,
            targetAppKit.minX, targetAppKit.minY, targetAppKit.width, targetAppKit.height,
            actualAppKit.minX, actualAppKit.minY, actualAppKit.width, actualAppKit.height
        ))
    }

    private nonisolated static func findAdaptableWindow(in appElem: AXUIElement) -> (AXUIElement, Bool, String, CGRect)? {
        var candidates: [AXUIElement] = []
        for attr in [kAXFocusedWindowAttribute, kAXMainWindowAttribute] {
            var ref: CFTypeRef?
            if AXUIElementCopyAttributeValue(appElem, attr as CFString, &ref) == .success,
               let r = ref, CFGetTypeID(r) == AXUIElementGetTypeID() {
                let el = r as! AXUIElement
                if !candidates.contains(where: { CFEqual($0, el) }) {
                    candidates.append(el)
                }
            }
        }
        var listRef: CFTypeRef?
        if AXUIElementCopyAttributeValue(appElem, kAXWindowsAttribute as CFString, &listRef) == .success,
           let arr = listRef as? [AXUIElement] {
            for el in arr.prefix(8) {
                if !candidates.contains(where: { CFEqual($0, el) }) {
                    candidates.append(el)
                }
            }
        }

        for win in candidates {
            AXUIElementSetMessagingTimeout(win, 0.05)
            let role = copyStringAttr(win, attr: kAXRoleAttribute) ?? ""
            let subrole = copyStringAttr(win, attr: kAXSubroleAttribute) ?? ""
            let minimized = copyBoolAttr(win, attr: kAXMinimizedAttribute) ?? false
            let fullScreen = copyBoolAttr(win, attr: "AXFullScreen") ?? false
            var szSet = DarwinBoolean(false)
            let szSettable = (AXUIElementIsAttributeSettable(win, kAXSizeAttribute as CFString, &szSet) == .success) && szSet.boolValue
            guard opdIsAdaptableWindow(
                role: role,
                subrole: subrole,
                isMinimized: minimized,
                isFullScreen: fullScreen,
                isSizeSettable: szSettable
            ) else { continue }
            guard let rect = readRect(win) else { continue }
            var posSet = DarwinBoolean(false)
            let posSettable = (AXUIElementIsAttributeSettable(win, kAXPositionAttribute as CFString, &posSet) == .success) && posSet.boolValue
            let title = copyStringAttr(win, attr: kAXTitleAttribute) ?? ""
            return (win, posSettable, title, rect)
        }
        return nil
    }

    private nonisolated static func matchSnapshotFrame(title: String, snapshots: [WindowSnapshot]) -> CGRect? {
        guard !snapshots.isEmpty else { return nil }
        if !title.isEmpty, let exact = snapshots.first(where: { $0.name == title }) {
            return exact.frameAppKit
        }
        // Fallback to the largest standard-layer window (skips tiny browser bubbles like "Restore pages?").
        return snapshots.max(by: { ($0.frameAppKit.width * $0.frameAppKit.height) < ($1.frameAppKit.width * $1.frameAppKit.height) })?.frameAppKit
    }

    private static func snapshotWindowsForPid(_ pid: pid_t, primaryScreenMaxY: CGFloat) -> [WindowSnapshot] {
        guard let info = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else {
            return []
        }
        var out: [WindowSnapshot] = []
        for entry in info {
            guard let owner = entry[kCGWindowOwnerPID as String] as? NSNumber,
                  owner.int32Value == pid else { continue }
            let layer = (entry[kCGWindowLayer as String] as? NSNumber)?.intValue ?? 0
            guard layer == 0 else { continue }
            guard let boundsDict = entry[kCGWindowBounds as String] as? NSDictionary,
                  let qRect = CGRect(dictionaryRepresentation: boundsDict),
                  qRect.width >= 100, qRect.height >= 80 else { continue }
            let name = (entry[kCGWindowName as String] as? String) ?? ""
            out.append(WindowSnapshot(name: name, frameAppKit: opdQuartzToAppKitRect(qRect, primaryScreenMaxY: primaryScreenMaxY)))
        }
        return out
    }

    private static func primaryScreen() -> NSScreen? {
        NSScreen.screens.first ?? NSScreen.main
    }

    private static func currentMainRotationDeg() -> Int {
        opdNormalizeRotationDeg(Int(CGDisplayRotation(CGMainDisplayID()).rounded()))
    }

    private static func isSessionInteractive() -> Bool {
        guard let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else { return true }
        if let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool, !onConsole { return false }
        if let locked = dict["CGSSessionScreenIsLocked"] as? Bool, locked { return false }
        return true
    }

    private nonisolated static func copyStringAttr(_ el: AXUIElement, attr: String) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        return ref as? String
    }

    private nonisolated static func copyBoolAttr(_ el: AXUIElement, attr: String) -> Bool? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        return (ref as? NSNumber)?.boolValue
    }

    private nonisolated static func readRect(_ el: AXUIElement) -> CGRect? {
        var posRef: CFTypeRef?
        var sizeRef: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, kAXPositionAttribute as CFString, &posRef) == .success,
              AXUIElementCopyAttributeValue(el, kAXSizeAttribute as CFString, &sizeRef) == .success,
              let pr = posRef, let sr = sizeRef,
              CFGetTypeID(pr) == AXValueGetTypeID(), CFGetTypeID(sr) == AXValueGetTypeID() else {
            return nil
        }
        var pt = CGPoint.zero
        var sz = CGSize.zero
        guard AXValueGetValue(pr as! AXValue, .cgPoint, &pt),
              AXValueGetValue(sr as! AXValue, .cgSize, &sz) else {
            return nil
        }
        return CGRect(origin: pt, size: sz)
    }

    private nonisolated static func setPointAttr(_ el: AXUIElement, attr: String, value: CGPoint) {
        var pt = value
        if let axVal = AXValueCreate(.cgPoint, &pt) {
            AXUIElementSetAttributeValue(el, attr as CFString, axVal)
        }
    }

    private nonisolated static func setSizeAttr(_ el: AXUIElement, attr: String, value: CGSize) {
        var sz = value
        if let axVal = AXValueCreate(.cgSize, &sz) {
            AXUIElementSetAttributeValue(el, attr as CFString, axVal)
        }
    }
}
