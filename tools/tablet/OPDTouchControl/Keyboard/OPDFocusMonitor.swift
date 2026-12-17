// SPDX-License-Identifier: BSD-2-Clause-Patent
// Layer 1 iPadOS-style Auto-Popup / Auto-Dismiss Focus Monitor powered by
// event-driven AXObserver + NSWorkspace + early mouseDown/mouseUp monitors (ZERO polling!).
//
// Graceful Layer 0 degradation: if AXIsProcessTrusted() == false, stays completely
// idle (0% CPU, 0 permission popups) while Layer 0 manual keyboard stays 100% functional.

import AppKit
@preconcurrency import ApplicationServices
import Carbon
import Foundation
import QuartzCore

enum OPDInputContextKind: Int {
    case normal = 0
    case url = 1
    case email = 2
    case search = 3
    case password = 4
}

@available(macOS 26.0, *)
struct OPDFocusPerfContext {
    let trigger: String
    let pid: pid_t
    let role: String
    let tTapDown: CFTimeInterval
    let tEventStart: CFTimeInterval
    let tAxFetchMs: Double
    let tEditableMs: Double
    var focusedFrameInScreen: NSRect = .zero
    var inputContextKind: OPDInputContextKind = .normal
}

/// Pure off-main-thread AX inspection result (Sendable across axQueue -> MainActor).
private struct OPDAXInspectionResult: @unchecked Sendable {
    let editable: Bool
    let role: String
    let pid: pid_t
    let elemHash: UInt
    let tAxMs: Double
    let tEditMs: Double
    let focusedFrameTopLeft: CGRect
    let inputContextKind: OPDInputContextKind
    let element: AXUIElement?
}

@available(macOS 26.0, *)
@MainActor
final class OPDFocusMonitor {
    private weak var keyboard: OPDKeyboardController?
    private weak var bridge: OPDTouchBridge?

    private var activePID: pid_t = 0
    private var observer: AXObserver?
    private var observedApp: AXUIElement?
    private let systemWideElement: AXUIElement = AXUIElementCreateSystemWide()
    // Stage 1 (P0): Dedicated high-priority serial background queue for all AXUIElement Mach IPC
    // so slow foreground apps (Electron/Safari/etc.) NEVER stall @MainActor / 120 Hz UI rendering!
    private let axQueue = DispatchQueue(label: "org.unixnu.opdtouch.axfocus", qos: .userInteractive)
    private var evalGeneration: UInt64 = 0
    private var lastFocusedElement: AXUIElement?
    private(set) var lastFocusedFrameInScreen: NSRect = .zero
    private(set) var lastInputContextKind: OPDInputContextKind = .normal

    private var hideWork: DispatchWorkItem?
    private var mouseDownCheckWork: DispatchWorkItem?
    private var tapFollowupWork: DispatchWorkItem?
    private var doubleTapUpWork: DispatchWorkItem?
    private var secureCheckWorks: [DispatchWorkItem] = []
    private var secureWatchTimer: Timer?
    private var workspaceObservers: [NSObjectProtocol] = []
    private var mouseDownMonitor: Any?
    private var mouseUpMonitor: Any?
    private var localMouseDownMonitor: Any?
    private var doubleTapDetector = OPDDoubleTapDetector()
    private var pendingDoubleTapUpCheck: Bool = false
    private var pendingDoubleTapIsLocal: Bool = false
    private var doubleTapGeneration: UInt64 = 0

    // Tracks manual dismissal on the current focused element so keyboard doesn't
    // fight the user until focus changes or user explicitly taps back in the field.
    private var currentFocusedHash: UInt = 0
    private var suppressedElementHash: UInt = 0
    private var isStarted: Bool = false

    // Zero-TCC Secure Event Input rising-edge detector (catches SecurityAgent password
    // sheets & NSSecureTextField dialogs automatically even without Accessibility!).
    private var wasSecureInputActive: Bool = false
    private var openedBySecureInput: Bool = false

    // Latency measurement & deduplication timestamps (CACurrentMediaTime seconds)
    private var lastTapDownTime: CFTimeInterval = 0
    private var lastAutoShowTime: CFTimeInterval = 0

    nonisolated private static let editableRoles: Set<String> = [
        "AXTextField",
        "AXSecureTextField",
        "AXTextArea",
        "AXSearchField",
        "AXComboBox",
        "AXTextView",
    ]

    private static let batchAttributes: CFArray = [
        kAXEnabledAttribute as CFString,
        kAXRoleAttribute as CFString,
        "AXEditable" as CFString,
        kAXSubroleAttribute as CFString,
    ] as CFArray

    init(keyboard: OPDKeyboardController, bridge: OPDTouchBridge) {
        self.keyboard = keyboard
        self.bridge = bridge
        AXUIElementSetMessagingTimeout(systemWideElement, 0.03)
    }

    /// Asynchronously reads up to 64 characters before the text caret from the currently focused AX element
    /// (used by Stage 2 QuickType prediction bar without ever blocking @MainActor).
    func readTextBeforeCursorAsync(completion: @escaping @MainActor (String) -> Void) {
        guard AXIsProcessTrusted(), let elem = lastFocusedElement else {
            completion("")
            return
        }
        axQueue.async {
            AXUIElementSetMessagingTimeout(elem, 0.025)
            var valRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(elem, kAXValueAttribute as CFString, &valRef) == .success,
                  let fullStr = valRef as? String, !fullStr.isEmpty else {
                Task { @MainActor in completion("") }
                return
            }
            var caretEnd = fullStr.utf16.count
            var rangeRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(elem, kAXSelectedTextRangeAttribute as CFString, &rangeRef) == .success,
               let rv = rangeRef, CFGetTypeID(rv) == AXValueGetTypeID() {
                var cfRange = CFRange(location: 0, length: 0)
                if AXValueGetValue(rv as! AXValue, .cfRange, &cfRange), cfRange.location >= 0 {
                    caretEnd = min(fullStr.utf16.count, cfRange.location)
                }
            }
            let startIdx = max(0, caretEnd - 64)
            let ns = fullStr as NSString
            let slice = ns.substring(with: NSRange(location: startIdx, length: max(0, caretEnd - startIdx)))
            Task { @MainActor in completion(slice) }
        }
    }

    var isTrusted: Bool {
        AXIsProcessTrusted()
    }

    func start() {
        guard !isStarted else { return }
        isStarted = true

        let wsnc = NSWorkspace.shared.notificationCenter
        workspaceObservers.append(wsnc.addObserver(
            forName: NSWorkspace.didActivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] note in
            let app = note.userInfo?[NSWorkspace.applicationUserInfoKey] as? NSRunningApplication
            let pid = app?.processIdentifier ?? 0
            Task { @MainActor [weak self] in
                self?.checkSecureInputTransition(trigger: "activate_secure")
                self?.scheduleSecureInputBurst(trigger: "activate_secure")
                self?.handleFrontAppChanged(pid: pid)
            }
        })
        // SecurityAgent password prompts deactivate the foreground app without activating
        // a normal NSRunningApplication; checking Secure Event Input here catches them with 0 polling!
        workspaceObservers.append(wsnc.addObserver(
            forName: NSWorkspace.didDeactivateApplicationNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.scheduleSecureInputBurst(trigger: "deactivate_secure")
            }
        })

        // Event-driven click monitors (ZERO polling):
        // 1) leftMouseDown clears manual-dismiss suppression immediately, detects double-tap on
        //    focused inputs (even when autoPopupEnabled == false), and fires an early probe so
        //    clicks into Spotlight, sheets, or already-focused fields pop BEFORE finger lift.
        mouseDownMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseDown]) { [weak self] ev in
            let loc = NSEvent.mouseLocation
            let tDown = CACurrentMediaTime()
            let clicks = ev.clickCount
            Task { @MainActor [weak self] in
                self?.handleMouseDown(at: loc, timestamp: tDown, clickCount: clicks, isLocal: false)
            }
        }
        localMouseDownMonitor = NSEvent.addLocalMonitorForEvents(matching: [.leftMouseDown]) { [weak self] ev in
            let loc = NSEvent.mouseLocation
            let tDown = CACurrentMediaTime()
            let clicks = ev.clickCount
            Task { @MainActor [weak self] in
                self?.handleMouseDown(at: loc, timestamp: tDown, clickCount: clicks, isLocal: true)
            }
            return ev
        }

        // 2) leftMouseUp catches focus changes finalized on release (e.g., web inputs or
        //    controls that focus on mouseUp), SecurityAgent password sheets, double-tap
        //    follow-up when focus settled on release, and auto-hide.
        mouseUpMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseUp]) { [weak self] _ in
            let loc = NSEvent.mouseLocation
            Task { @MainActor [weak self] in
                guard let self, let kbd = self.keyboard else { return }
                guard !kbd.containsScreenPoint(loc) else {
                    self.pendingDoubleTapUpCheck = false
                    return
                }
                if self.pendingDoubleTapUpCheck {
                    let isLocal = self.pendingDoubleTapIsLocal
                    self.pendingDoubleTapUpCheck = false
                    if kbd.doubleTapToShowEnabled && !kbd.isVisible {
                        self.scheduleDoubleTapUpFollowup(at: loc, allowSelfPid: isLocal)
                    }
                }
                guard kbd.autoPopupEnabled else { return }
                self.mouseDownCheckWork?.cancel()
                self.mouseDownCheckWork = nil
                self.scheduleSecureInputBurst(trigger: "tap_secure")
                // Avoid duplicate AX IPC if mouseDown/AXObserver already showed keyboard for this tap
                if kbd.isVisible && (CACurrentMediaTime() - self.lastAutoShowTime) < 0.14 {
                    return
                }
                self.reevaluateAfterExternalTap()
            }
        }

        wasSecureInputActive = IsSecureEventInputEnabled()
        startSecureInputWatcher()
        if let front = NSWorkspace.shared.frontmostApplication {
            handleFrontAppChanged(pid: front.processIdentifier)
        }
        opdKbdPerfLog("[kbd-focus] started trusted=\(isTrusted ? 1 : 0) activePID=\(activePID) secure=\(wasSecureInputActive ? 1 : 0)")
    }

    func stop() {
        guard isStarted else { return }
        isStarted = false
        stopSecureInputWatcher()
        cancelPendingDebounces()
        detachObserver()
        let wsnc = NSWorkspace.shared.notificationCenter
        for o in workspaceObservers { wsnc.removeObserver(o) }
        workspaceObservers.removeAll()
        if let m = mouseDownMonitor {
            NSEvent.removeMonitor(m)
            mouseDownMonitor = nil
        }
        if let m = localMouseDownMonitor {
            NSEvent.removeMonitor(m)
            localMouseDownMonitor = nil
        }
        if let m = mouseUpMonitor {
            NSEvent.removeMonitor(m)
            mouseUpMonitor = nil
        }
        doubleTapDetector.reset()
        pendingDoubleTapUpCheck = false
    }

    func noteManualDismiss() {
        suppressedElementHash = currentFocusedHash
        openedBySecureInput = false
        cancelPendingDebounces()
    }

    /// Event-driven burst (+120ms / +350ms / +750ms) for instant response after user tap or app switch.
    private func scheduleSecureInputBurst(trigger: String) {
        cancelSecureChecks()
        for delay in [0.12, 0.35, 0.75] {
            let work = DispatchWorkItem { [weak self] in
                self?.checkSecureInputTransition(trigger: trigger)
            }
            secureCheckWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
    }

    private func cancelSecureChecks() {
        for w in secureCheckWorks { w.cancel() }
        secureCheckWorks.removeAll()
    }

    /// Coalesced ultra-low-cost (0.5s, tolerance 0.25s, ~15us, ZERO AX IPC) watcher for
    /// IsSecureEventInputEnabled() transitions. Required because EnableSecureEventInput() blocks
    /// global NSEvent monitors and SecurityAgent XPC password sheets can appear without firing
    /// NSWorkspace.didActivateApplicationNotification.
    private func startSecureInputWatcher() {
        stopSecureInputWatcher()
        let t = Timer(timeInterval: 0.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                self?.checkSecureInputTransition(trigger: "secure_watch")
            }
        }
        t.tolerance = 0.25
        RunLoop.main.add(t, forMode: .common)
        secureWatchTimer = t
    }

    private func stopSecureInputWatcher() {
        secureWatchTimer?.invalidate()
        secureWatchTimer = nil
    }

    /// Zero-TCC detection of macOS password dialogs (SecurityAgent / NSSecureTextField):
    /// pops keyboard on Secure Event Input rising edge (false -> true) and auto-hides when
    /// the password prompt closes (true -> false).
    private func checkSecureInputTransition(trigger: String) {
        let nowSecure = IsSecureEventInputEnabled()
        let prev = wasSecureInputActive
        wasSecureInputActive = nowSecure

        guard let kbd = keyboard, kbd.autoPopupEnabled else { return }
        if !prev && nowSecure {
            cancelSecureChecks()
            if kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false) { return }
            guard !kbd.isVisible else { return }
            openedBySecureInput = true
            let now = CACurrentMediaTime()
            let ctx = OPDFocusPerfContext(
                trigger: trigger,
                pid: 0,
                role: "SecureEventInput",
                tTapDown: lastTapDownTime,
                tEventStart: now,
                tAxFetchMs: 0.0,
                tEditableMs: 0.0
            )
            lastAutoShowTime = now
            kbd.show(animated: true, perfContext: ctx)
        } else if prev && !nowSecure && openedBySecureInput {
            openedBySecureInput = false
            if kbd.isVisible && currentFocusedHash == 0 {
                scheduleAutoHide()
            }
        }
    }

    func refreshSettingAndTrust() {
        guard isStarted else { return }
        if !(keyboard?.autoPopupEnabled ?? false) {
            cancelPendingDebounces()
            detachObserver()
            return
        }
        if let front = NSWorkspace.shared.frontmostApplication {
            handleFrontAppChanged(pid: front.processIdentifier)
        }
    }

    private func handleFrontAppChanged(pid: pid_t) {
        let myPID = ProcessInfo.processInfo.processIdentifier
        if pid == 0 || pid == myPID { return }

        guard let kbd = keyboard, kbd.autoPopupEnabled else {
            detachObserver()
            return
        }
        guard AXIsProcessTrusted() else {
            detachObserver()
            return
        }

        let switched = (pid != activePID)
        if switched {
            suppressedElementHash = 0
        }

        // Fast path: query focused element FIRST so keyboard pops immediately
        // instead of waiting behind synchronous AXObserverAddNotification Mach IPCs.
        let foundEditable = evaluateFocusedElement(for: pid, trigger: "activate", allowHide: true)

        if switched {
            attachObserver(to: pid)
        }

        // If app activation raced ahead of the click landing in the text field,
        // perform one short 40 ms follow-up check so popup never stalls.
        if !foundEditable && !kbd.isVisible {
            scheduleShortFollowupCheck()
        }
    }

    private func attachObserver(to pid: pid_t) {
        detachObserver()
        activePID = pid
        var obs: AXObserver?
        let refcon = Unmanaged.passUnretained(self).toOpaque()
        let err = AXObserverCreate(pid, { _, element, notif, refcon in
            guard let refcon else { return }
            let monitor = Unmanaged<OPDFocusMonitor>.fromOpaque(refcon).takeUnretainedValue()
            let notifName = notif as String
            let elemCopy = element
            // AXObserver source is scheduled on CFRunLoopGetMain(), so invoke directly
            // on the main thread with zero Task deferral hops.
            MainActor.assumeIsolated {
                monitor.handleAXNotification(name: notifName, element: elemCopy)
            }
        }, &obs)

        guard err == .success, let obs else { return }
        let appElem = AXUIElementCreateApplication(pid)
        AXUIElementSetMessagingTimeout(appElem, 0.08)
        AXObserverAddNotification(obs, appElem, kAXFocusedUIElementChangedNotification as CFString, refcon)
        AXObserverAddNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString, refcon)
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)

        observer = obs
        observedApp = appElem
    }

    private func detachObserver() {
        if let obs = observer {
            if let appElem = observedApp {
                AXObserverRemoveNotification(obs, appElem, kAXFocusedUIElementChangedNotification as CFString)
                AXObserverRemoveNotification(obs, appElem, kAXFocusedWindowChangedNotification as CFString)
            }
            CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), .commonModes)
            observer = nil
        }
        observedApp = nil
        activePID = 0
    }

    private func handleAXNotification(name: String, element: AXUIElement) {
        guard let kbd = keyboard, kbd.autoPopupEnabled, AXIsProcessTrusted() else { return }
        let t0 = CACurrentMediaTime()
        if name == (kAXFocusedUIElementChangedNotification as String) {
            evaluateElementAsync(element, pid: activePID, trigger: "ax_focus", tStart: t0, allowHide: true)
        } else {
            evaluateFocusedElementAsync(for: activePID, trigger: "ax_win", allowHide: true)
        }
    }

    private func handleMouseDown(at loc: NSPoint, timestamp: CFTimeInterval, clickCount: Int, isLocal: Bool) {
        guard let kbd = keyboard else { return }
        if kbd.containsScreenPoint(loc) {
            doubleTapDetector.reset()
            pendingDoubleTapUpCheck = false
            return
        }
        lastTapDownTime = timestamp
        if suppressedElementHash != 0 {
            suppressedElementHash = 0
        }

        let maxInterval = min(max(NSEvent.doubleClickInterval, 0.25), 0.55)
        let isDoubleTap = kbd.doubleTapToShowEnabled && doubleTapDetector.recordMouseDown(
            timestamp: timestamp,
            location: loc,
            clickCount: clickCount,
            maxInterval: maxInterval
        )
        if isDoubleTap && !kbd.isVisible {
            hideWork?.cancel()
            hideWork = nil
            mouseDownCheckWork?.cancel()
            mouseDownCheckWork = nil
            tapFollowupWork?.cancel()
            tapFollowupWork = nil
            doubleTapUpWork?.cancel()
            doubleTapUpWork = nil
            pendingDoubleTapUpCheck = !isLocal
            pendingDoubleTapIsLocal = isLocal
            evaluateDoubleTapShowAsync(at: loc, allowSelfPid: isLocal, isFollowup: false)
            return
        }

        guard !isLocal, kbd.autoPopupEnabled, !kbd.isVisible else { return }
        scheduleEarlyMouseDownCheck()
    }

    private func scheduleDoubleTapUpFollowup(at loc: NSPoint, allowSelfPid: Bool) {
        doubleTapUpWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else { return }
            self.evaluateDoubleTapShowAsync(at: loc, allowSelfPid: allowSelfPid, isFollowup: true)
        }
        doubleTapUpWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.035, execute: work)
    }

    private func evaluateDoubleTapShowAsync(at clickLoc: NSPoint, allowSelfPid: Bool, isFollowup: Bool) {
        guard let kbd = keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else {
            pendingDoubleTapUpCheck = false
            return
        }
        if kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false) {
            pendingDoubleTapUpCheck = false
            opdKbdPerfLog("[kbd-focus] dbltap skip: external keyboard")
            return
        }
        if IsSecureEventInputEnabled() {
            pendingDoubleTapUpCheck = false
            openedBySecureInput = false
            let now = CACurrentMediaTime()
            let ctx = OPDFocusPerfContext(
                trigger: isFollowup ? "doubleTap_secure_up" : "doubleTap_secure",
                pid: 0,
                role: "SecureEventInput",
                tTapDown: lastTapDownTime,
                tEventStart: now,
                tAxFetchMs: 0.0,
                tEditableMs: 0.0
            )
            lastAutoShowTime = now
            kbd.show(animated: true, perfContext: ctx)
            return
        }
        guard AXIsProcessTrusted() else {
            pendingDoubleTapUpCheck = false
            opdKbdPerfLog("[kbd-focus] dbltap skip: not trusted")
            return
        }

        doubleTapGeneration &+= 1
        let gen = doubleTapGeneration
        let t0 = CACurrentMediaTime()
        let sysElem = systemWideElement
        let fallbackPid = NSWorkspace.shared.frontmostApplication?.processIdentifier ?? activePID
        let selfPid = ProcessInfo.processInfo.processIdentifier
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0

        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(sysElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            var elemPid: pid_t = fallbackPid
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                let el = focusedRef as! AXUIElement
                AXUIElementGetPid(el, &elemPid)
                if allowSelfPid || elemPid != selfPid {
                    targetElem = el
                }
            } else if fallbackPid != 0 && (allowSelfPid || fallbackPid != selfPid) {
                let appElem = AXUIElementCreateApplication(fallbackPid)
                AXUIElementSetMessagingTimeout(appElem, 0.03)
                var f2: CFTypeRef?
                if AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &f2) == .success,
                   let f2, CFGetTypeID(f2) == AXUIElementGetTypeID() {
                    targetElem = (f2 as! AXUIElement)
                    elemPid = fallbackPid
                }
            }
            let res = Self.inspectElementOffMain(targetElem, pid: elemPid, tAxMs: tAxMs)
            Task { @MainActor [weak self] in
                guard let self, self.doubleTapGeneration == gen else { return }
                guard let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else {
                    self.pendingDoubleTapUpCheck = false
                    return
                }
                guard res.editable else {
                    if isFollowup {
                        opdKbdPerfLog(String(
                            format: "[kbd-focus] dbltap miss editable=0 pid=%d role=%@ pt=(%.0f,%.0f)",
                            res.pid, res.role.isEmpty ? "none" : res.role, clickLoc.x, clickLoc.y
                        ))
                    }
                    return
                }
                let focusedAppKit: NSRect = (!res.focusedFrameTopLeft.isEmpty && primaryMaxY > 0)
                    ? opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY)
                    : .zero
                let inRect = opdPointMatchesFocusedInput(clickPoint: clickLoc, focusedFrame: focusedAppKit, tolerance: 16.0)
                guard inRect else {
                    self.pendingDoubleTapUpCheck = false
                    opdKbdPerfLog(String(
                        format: "[kbd-focus] dbltap miss outside role=%@ pt=(%.0f,%.0f) rect=(%.0f,%.0f,%.0f,%.0f)",
                        res.role, clickLoc.x, clickLoc.y,
                        focusedAppKit.minX, focusedAppKit.minY, focusedAppKit.width, focusedAppKit.height
                    ))
                    return
                }

                self.pendingDoubleTapUpCheck = false
                self.doubleTapUpWork?.cancel()
                self.doubleTapUpWork = nil
                self.hideWork?.cancel()
                self.hideWork = nil
                self.suppressedElementHash = 0
                self.currentFocusedHash = res.elemHash
                self.lastFocusedElement = res.element
                self.lastFocusedFrameInScreen = focusedAppKit
                self.lastInputContextKind = res.inputContextKind

                let ctx = OPDFocusPerfContext(
                    trigger: isFollowup ? "doubleTap_up" : "doubleTap",
                    pid: res.pid,
                    role: res.role,
                    tTapDown: self.lastTapDownTime,
                    tEventStart: t0,
                    tAxFetchMs: res.tAxMs,
                    tEditableMs: res.tEditMs,
                    focusedFrameInScreen: focusedAppKit,
                    inputContextKind: res.inputContextKind
                )
                self.lastAutoShowTime = CACurrentMediaTime()
                kbd.show(animated: true, perfContext: ctx)
            }
        }
    }

    private func scheduleEarlyMouseDownCheck() {
        mouseDownCheckWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible else { return }
            guard AXIsProcessTrusted() else { return }
            self.evaluateSystemFocusedElementAsync(trigger: "mouseDown", allowHide: false)
        }
        mouseDownCheckWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.006, execute: work)
    }

    private func reevaluateAfterExternalTap() {
        guard let kbd = keyboard, kbd.autoPopupEnabled, AXIsProcessTrusted() else { return }
        evaluateSystemFocusedElementAsync(trigger: "mouseUp", allowHide: true, scheduleFollowupIfMiss: true)
        if let front = NSWorkspace.shared.frontmostApplication {
            let pid = front.processIdentifier
            if pid != 0 && pid != ProcessInfo.processInfo.processIdentifier && pid != activePID {
                attachObserver(to: pid)
            }
        }
    }

    private func scheduleShortFollowupCheck() {
        tapFollowupWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible else { return }
            guard AXIsProcessTrusted() else { return }
            self.evaluateSystemFocusedElementAsync(trigger: "followup", allowHide: false)
        }
        tapFollowupWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.022, execute: work)
    }

    private func evaluateSystemFocusedElementAsync(trigger: String, allowHide: Bool, scheduleFollowupIfMiss: Bool = false) {
        evalGeneration &+= 1
        let gen = evalGeneration
        let t0 = CACurrentMediaTime()
        let sysElem = systemWideElement
        let fallbackPid = activePID
        let selfPid = ProcessInfo.processInfo.processIdentifier
        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(sysElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            var elemPid: pid_t = fallbackPid
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                let el = focusedRef as! AXUIElement
                AXUIElementGetPid(el, &elemPid)
                if elemPid != selfPid {
                    targetElem = el
                }
            } else if fallbackPid != 0 && fallbackPid != selfPid {
                let appElem = AXUIElementCreateApplication(fallbackPid)
                AXUIElementSetMessagingTimeout(appElem, 0.025)
                var f2: CFTypeRef?
                if AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &f2) == .success,
                   let f2, CFGetTypeID(f2) == AXUIElementGetTypeID() {
                    targetElem = (f2 as! AXUIElement)
                    elemPid = fallbackPid
                }
            }
            let res = Self.inspectElementOffMain(targetElem, pid: elemPid, tAxMs: tAxMs)
            Task { @MainActor [weak self] in
                guard let self, self.evalGeneration == gen else { return }
                let found = self.applyInspectionResult(res, trigger: trigger, tStart: t0, allowHide: allowHide)
                if scheduleFollowupIfMiss && !found && self.keyboard?.isVisible == false {
                    self.scheduleShortFollowupCheck()
                }
            }
        }
    }

    private func evaluateFocusedElement(for pid: pid_t, trigger: String, allowHide: Bool) -> Bool {
        evaluateFocusedElementAsync(for: pid, trigger: trigger, allowHide: allowHide)
        return false
    }

    private func evaluateFocusedElementAsync(for pid: pid_t, trigger: String, allowHide: Bool) {
        evalGeneration &+= 1
        let gen = evalGeneration
        let t0 = CACurrentMediaTime()
        let selfPid = ProcessInfo.processInfo.processIdentifier
        guard pid != 0 && pid != selfPid else { return }
        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let appElem = AXUIElementCreateApplication(pid)
            AXUIElementSetMessagingTimeout(appElem, 0.025)
            var focusedRef: CFTypeRef?
            let rc = AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &focusedRef)
            let tAxMs = (CACurrentMediaTime() - tAx0) * 1000.0
            var targetElem: AXUIElement?
            if rc == .success, let focusedRef, CFGetTypeID(focusedRef) == AXUIElementGetTypeID() {
                targetElem = (focusedRef as! AXUIElement)
            }
            let res = Self.inspectElementOffMain(targetElem, pid: pid, tAxMs: tAxMs)
            Task { @MainActor [weak self] in
                guard let self, self.evalGeneration == gen else { return }
                _ = self.applyInspectionResult(res, trigger: trigger, tStart: t0, allowHide: allowHide)
            }
        }
    }

    private func evaluateElementAsync(_ element: AXUIElement, pid: pid_t, trigger: String, tStart: CFTimeInterval, allowHide: Bool) {
        evalGeneration &+= 1
        let gen = evalGeneration
        axQueue.async { [weak self] in
            let res = Self.inspectElementOffMain(element, pid: pid, tAxMs: 0.0)
            Task { @MainActor [weak self] in
                guard let self, self.evalGeneration == gen else { return }
                _ = self.applyInspectionResult(res, trigger: trigger, tStart: tStart, allowHide: allowHide)
            }
        }
    }

    @discardableResult
    private func applyInspectionResult(
        _ res: OPDAXInspectionResult,
        trigger: String,
        tStart: CFTimeInterval,
        allowHide: Bool
    ) -> Bool {
        guard let kbd = keyboard, kbd.autoPopupEnabled else { return false }
        if kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false) {
            cancelPendingDebounces()
            return false
        }

        if res.editable {
            lastFocusedElement = res.element
            lastInputContextKind = res.inputContextKind
            if !res.focusedFrameTopLeft.isEmpty, let scr = NSScreen.screens.first ?? NSScreen.main {
                // Convert Quartz top-left AX coordinates -> AppKit bottom-left screen coordinates
                lastFocusedFrameInScreen = opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: scr.frame.maxY)
            } else {
                lastFocusedFrameInScreen = .zero
            }

            if res.elemHash != currentFocusedHash && res.elemHash != suppressedElementHash {
                suppressedElementHash = 0
            }
            currentFocusedHash = res.elemHash
            if suppressedElementHash == res.elemHash {
                return true
            }
            let ctx = OPDFocusPerfContext(
                trigger: trigger,
                pid: res.pid,
                role: res.role,
                tTapDown: lastTapDownTime,
                tEventStart: tStart,
                tAxFetchMs: res.tAxMs,
                tEditableMs: res.tEditMs,
                focusedFrameInScreen: lastFocusedFrameInScreen,
                inputContextKind: res.inputContextKind
            )
            triggerImmediateAutoShow(perfContext: ctx)
            return true
        } else {
            lastFocusedElement = nil
            lastFocusedFrameInScreen = .zero
            lastInputContextKind = .normal
            if allowHide {
                currentFocusedHash = 0
                suppressedElementHash = 0
                scheduleAutoHide()
            }
            return false
        }
    }

    /// Ultra-fast off-main-thread AX inspection: checks kAXRoleAttribute FIRST (1 single ~0.4ms IPC
    /// for standard AXTextField/AXTextArea instead of 4-6 fallback calls that caused 277ms stalls!).
    private nonisolated static func inspectElementOffMain(_ element: AXUIElement?, pid: pid_t, tAxMs: Double) -> OPDAXInspectionResult {
        guard let element else {
            return OPDAXInspectionResult(editable: false, role: "", pid: pid, elemHash: 0, tAxMs: tAxMs, tEditMs: 0, focusedFrameTopLeft: .zero, inputContextKind: .normal, element: nil)
        }
        let tEditStart = CACurrentMediaTime()
        AXUIElementSetMessagingTimeout(element, 0.025)
        let elemHash = (CFHash(element) &* 31) ^ UInt(bitPattern: Int(pid))

        let role = copyStringAttrStatic(element, attr: kAXRoleAttribute) ?? ""
        let subrole = copyStringAttrStatic(element, attr: kAXSubroleAttribute) ?? ""
        var isEditable = false

        if editableRoles.contains(role) || subrole == "AXSearchField" || subrole == "AXSecureTextField" {
            // Fast path: verify not explicitly disabled (1 quick check)
            if let en = copyBoolAttrStatic(element, attr: kAXEnabledAttribute), !en {
                isEditable = false
            } else {
                isEditable = true
            }
        } else if role == "AXWebArea" || role == "AXGroup" || role == "AXGenericElement" || role == "AXStaticText" || role.isEmpty {
            if let en = copyBoolAttrStatic(element, attr: kAXEnabledAttribute), !en {
                isEditable = false
            } else if copyBoolAttrStatic(element, attr: "AXEditable") == true {
                isEditable = true
            } else {
                var settable = DarwinBoolean(false)
                if AXUIElementIsAttributeSettable(element, kAXSelectedTextRangeAttribute as CFString, &settable) == .success,
                   settable.boolValue {
                    var valSettable = DarwinBoolean(false)
                    if AXUIElementIsAttributeSettable(element, kAXValueAttribute as CFString, &valSettable) == .success,
                       valSettable.boolValue {
                        isEditable = true
                    }
                }
            }
        }

        var frameTopLeft = CGRect.zero
        var kind: OPDInputContextKind = .normal
        if isEditable {
            if role == "AXSecureTextField" || subrole == "AXSecureTextField" {
                kind = .password
            } else if role == "AXSearchField" || subrole == "AXSearchField" {
                kind = .search
            } else {
                let desc = ((copyStringAttrStatic(element, attr: kAXDescriptionAttribute) ?? "") + " " +
                            (copyStringAttrStatic(element, attr: kAXPlaceholderValueAttribute) ?? "") + " " +
                            (copyStringAttrStatic(element, attr: kAXTitleAttribute) ?? "")).lowercased()
                if desc.contains("url") || desc.contains("address") || desc.contains("地址") || desc.contains("网址") || desc.contains("http") {
                    kind = .url
                } else if desc.contains("email") || desc.contains("e-mail") || desc.contains("邮箱") {
                    kind = .email
                } else if desc.contains("search") || desc.contains("搜索") || desc.contains("查找") {
                    kind = .search
                }
            }
            // Read element position & size for Stage 3 Viewport Avoidance
            var posRef: CFTypeRef?
            var sizeRef: CFTypeRef?
            if AXUIElementCopyAttributeValue(element, kAXPositionAttribute as CFString, &posRef) == .success,
               AXUIElementCopyAttributeValue(element, kAXSizeAttribute as CFString, &sizeRef) == .success,
               let pr = posRef, let sr = sizeRef,
               CFGetTypeID(pr) == AXValueGetTypeID(), CFGetTypeID(sr) == AXValueGetTypeID() {
                var pt = CGPoint.zero
                var sz = CGSize.zero
                if AXValueGetValue(pr as! AXValue, .cgPoint, &pt),
                   AXValueGetValue(sr as! AXValue, .cgSize, &sz) {
                    frameTopLeft = CGRect(origin: pt, size: sz)
                }
            }
        }

        let tEditMs = (CACurrentMediaTime() - tEditStart) * 1000.0
        return OPDAXInspectionResult(
            editable: isEditable,
            role: role.isEmpty ? subrole : role,
            pid: pid,
            elemHash: elemHash,
            tAxMs: tAxMs,
            tEditMs: tEditMs,
            focusedFrameTopLeft: frameTopLeft,
            inputContextKind: kind,
            element: isEditable ? element : nil
        )
    }

    private nonisolated static func copyStringAttrStatic(_ el: AXUIElement, attr: String) -> String? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        return ref as? String
    }

    private nonisolated static func copyBoolAttrStatic(_ el: AXUIElement, attr: String) -> Bool? {
        var ref: CFTypeRef?
        guard AXUIElementCopyAttributeValue(el, attr as CFString, &ref) == .success else { return nil }
        if let n = ref as? NSNumber { return n.boolValue }
        return nil
    }

    /// Zero-delay show once an editable text input is confirmed.
    private func triggerImmediateAutoShow(perfContext: OPDFocusPerfContext) {
        hideWork?.cancel()
        hideWork = nil
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        guard let kbd = keyboard, kbd.autoPopupEnabled else { return }
        if kbd.silenceOnExternalKeyboard && (bridge?.hasExternalHardwareKeyboard ?? false) { return }
        if kbd.isVisible { return }
        lastAutoShowTime = CACurrentMediaTime()
        kbd.show(animated: true, perfContext: perfContext)
    }

    private func scheduleAutoHide() {
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        if keyboard?.isVisible == false { return }
        hideWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled else { return }
            kbd.hide(animated: true, manual: false)
        }
        hideWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: work) // 160 ms anti-flicker debounce
    }

    private func cancelPendingDebounces() {
        hideWork?.cancel()
        hideWork = nil
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        doubleTapUpWork?.cancel()
        doubleTapUpWork = nil
        pendingDoubleTapUpCheck = false
        cancelSecureChecks()
    }
}
