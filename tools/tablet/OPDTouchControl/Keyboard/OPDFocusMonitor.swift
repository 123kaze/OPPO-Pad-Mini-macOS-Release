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

enum OPDInputContextKind: Int, Equatable, Sendable {
    case normal = 0
    case url = 1
    case email = 2
    case search = 3
    case password = 4
    case terminal = 5
    case messaging = 6

    var returnKeyLabel: String {
        switch self {
        case .url:       return "前往"
        case .search:    return "搜索"
        case .messaging: return "发送"
        case .password, .email: return "完成"
        case .terminal, .normal: return "换行"
        }
    }

    var returnKeySymbol: String {
        switch self {
        case .url:       return "arrow.right"
        case .search:    return "magnifyingglass"
        case .messaging: return "paperplane.fill"
        case .password, .email: return "checkmark"
        case .terminal, .normal: return "return"
        }
    }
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
    private var lastFocusedPID: pid_t = 0
    private var lastTapScreenLoc: NSPoint?
    private(set) var lastFocusedFrameInScreen: NSRect = .zero
    private(set) var lastInputContextKind: OPDInputContextKind = .normal
    var onFocusedElementChanged: ((OPDInputContextKind) -> Void)?
    var onScreenLockedDetected: (() -> Void)?
    private var wasScreenLocked: Bool = false

    private var hideWork: DispatchWorkItem?
    private var mouseDownCheckWork: DispatchWorkItem?
    private var tapFollowupWork: DispatchWorkItem?
    private var doubleTapUpWork: DispatchWorkItem?
    private var doubleTapBurstWorks: [DispatchWorkItem] = []
    private var secureCheckWorks: [DispatchWorkItem] = []
    private var secureWatchTimer: Timer?
    private var workspaceObservers: [NSObjectProtocol] = []
    private var mouseDownMonitor: Any?
    private var mouseUpMonitor: Any?
    private var localMouseDownMonitor: Any?
    private var directTouchMonitor: Any?
    private var lastTouchOrMouseDownTime: CFTimeInterval = -1.0
    private var lastHidTouchDownTime: CFTimeInterval = -1.0
    private var manualAxEnabledPIDs: Set<pid_t> = []
    var debugLogging: Bool = false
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

    nonisolated private static let nonEditableControlRoles: Set<String> = [
        "AXApplication",
        "AXWindow",
        "AXSheet",
        "AXDrawer",
        "AXButton",
        "AXCheckBox",
        "AXRadioButton",
        "AXPopUpButton",
        "AXMenuButton",
        "AXMenuItem",
        "AXMenuBarItem",
        "AXSlider",
        "AXImage",
        "AXToolbar",
        "AXTabGroup",
        "AXProgressIndicator",
        "AXSplitter",
        "AXGrowArea",
        "AXColorWell",
    ]

    nonisolated private static let textContainerRoles: Set<String> = [
        "AXWebArea",
        "AXGroup",
        "AXGenericElement",
        "AXStaticText",
        "AXUnknown",
        "AXScrollArea",
        "AXDocument",
        "AXParagraph",
        "AXHeading",
        "AXCell",
        "AXLayoutArea",
        "",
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
        AXUIElementSetMessagingTimeout(systemWideElement, 0.08)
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
                guard let self else { return }
                self.scheduleSecureInputBurst(trigger: "deactivate_secure")
                // Non-activating overlays (Spotlight, XPC sheets) deactivate the front app
                // without firing didActivateApplicationNotification; probe system-wide focus!
                for delay in [0.08, 0.25, 0.50] {
                    DispatchQueue.main.asyncAfter(deadline: .now() + delay) { [weak self] in
                        guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible, AXIsProcessTrusted() else { return }
                        self.evaluateSystemFocusedElementAsync(trigger: "deactivate_focus", allowHide: false)
                    }
                }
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

        // 1b) Direct MultiTouch global monitor: in kModeTouch (native macOS 27 direct touch),
        //     some apps/sheets (TextEdit Save sheet, Safari, Electron/WebKit) consume direct
        //     touch without synthesizing a global .leftMouseDown event. Listen to .directTouch
        //     began/ended (deduplicated against .leftMouseDown within 40 ms) so double-tap works!
        directTouchMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.directTouch]) { [weak self] ev in
            let began = ev.touches(matching: .began, in: nil)
            let ended = ev.touches(matching: .ended, in: nil)
            let loc = NSEvent.mouseLocation
            let tNow = CACurrentMediaTime()
            if !began.isEmpty && ev.touches(matching: .touching, in: nil).count == 1 {
                Task { @MainActor [weak self] in
                    guard let self else { return }
                    if self.debugLogging {
                        opdKbdPerfLog(String(format: "[kbd-focus] directTouch began loc=(%.0f,%.0f) dt=%.3f", loc.x, loc.y, tNow - self.lastTouchOrMouseDownTime))
                    }
                    // Deduplicate if .leftMouseDown already fired for this exact tap
                    if (tNow - self.lastTouchOrMouseDownTime) < 0.04 { return }
                    self.handleMouseDown(at: loc, timestamp: tNow, clickCount: 1, isLocal: false, fromHidTouch: true)
                }
            } else if !ended.isEmpty && ev.touches(matching: .touching, in: nil).isEmpty {
                Task { @MainActor [weak self] in
                    guard let self, let kbd = self.keyboard else { return }
                    if self.pendingDoubleTapUpCheck && kbd.doubleTapToShowEnabled && !kbd.isVisible {
                        let isLocal = self.pendingDoubleTapIsLocal
                        self.pendingDoubleTapUpCheck = false
                        self.scheduleDoubleTapUpFollowup(at: loc, allowSelfPid: isLocal)
                    }
                }
            }
        }

        // 1c) Zero-TCC kernel TouchScreen HID edge observer (0x27c6:0x9966): in macOS 27
        //     kModeTouch, global NSEvent monitors do NOT receive direct-touch events consumed
        //     by other apps/sheets. Observing 0->1 / 1->0 transitions straight from our driver
        //     guarantees reliable double-tap summoning across ALL apps (0 CPU while dragging).
        bridge?.onTouchScreenEdge = { [weak self] isDown, normX, normY in
            Task { @MainActor [weak self] in
                guard let self, let scr = (NSScreen.screens.first ?? NSScreen.main)?.frame else { return }
                let loc = NSPoint(x: normX * scr.width, y: scr.height - normY * scr.height)
                let tNow = CACurrentMediaTime()
                if isDown {
                    if self.debugLogging {
                        opdKbdPerfLog(String(format: "[kbd-focus] hidTouch down loc=(%.0f,%.0f) dt=%.3f", loc.x, loc.y, tNow - self.lastTouchOrMouseDownTime))
                    }
                    self.handleMouseDown(at: loc, timestamp: tNow, clickCount: 1, isLocal: false, fromHidTouch: true)
                } else if let kbd = self.keyboard, self.pendingDoubleTapUpCheck, kbd.doubleTapToShowEnabled, !kbd.isVisible {
                    let isLocal = self.pendingDoubleTapIsLocal
                    self.pendingDoubleTapUpCheck = false
                    self.scheduleDoubleTapUpFollowup(at: loc, allowSelfPid: isLocal)
                }
            }
        }

        // 2) leftMouseUp catches focus changes finalized on release (e.g., web inputs or
        //    controls that focus on mouseUp), SecurityAgent password sheets, double-tap
        //    follow-up when focus settled on release, and auto-hide.
        mouseUpMonitor = NSEvent.addGlobalMonitorForEvents(matching: [.leftMouseUp]) { [weak self] _ in
            let mouseLoc = NSEvent.mouseLocation
            Task { @MainActor [weak self] in
                guard let self, let kbd = self.keyboard else { return }
                // In macOS 27 kModeTouch, NSEvent.mouseLocation can lag behind the actual finger
                // coordinate from hidTouch; prefer lastTapScreenLoc when recorded < 0.8s ago.
                let loc: NSPoint = {
                    if let tloc = self.lastTapScreenLoc, (CACurrentMediaTime() - self.lastTapDownTime) < 0.8 {
                        return tloc
                    }
                    return mouseLoc
                }()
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
                self.reevaluateAfterExternalTap(at: loc)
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
        if let m = directTouchMonitor {
            NSEvent.removeMonitor(m)
            directTouchMonitor = nil
        }
        bridge?.onTouchScreenEdge = nil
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

    private func isSessionScreenLocked() -> Bool {
        guard geteuid() >= 500,
              let dict = CGSessionCopyCurrentDictionary() as? [String: Any] else {
            return false
        }
        return (dict["CGSSessionScreenIsLocked"] as? Bool) == true
            || (dict["CGSSessionScreenIsLocked"] as? Int) == 1
    }

    /// Zero-TCC detection of macOS password dialogs (SecurityAgent / NSSecureTextField):
    /// pops keyboard on Secure Event Input rising edge (false -> true) and auto-hides when
    /// the password prompt closes (true -> false).
    private func checkSecureInputTransition(trigger: String) {
        let nowSecure = IsSecureEventInputEnabled()
        let locked = nowSecure && isSessionScreenLocked()
        let prevLocked = wasScreenLocked
        wasScreenLocked = locked
        // If native LockScreen (e.g. Ctrl+Cmd+Q) is active, notify on rising edge ONLY
        // (fallback in case distnoted delayed com.apple.screenIsLocked) and skip showing
        // the hidden Aqua keyboard.
        if locked {
            wasSecureInputActive = nowSecure
            if !prevLocked {
                onScreenLockedDetected?()
            }
            return
        }
        let prev = wasSecureInputActive
        wasSecureInputActive = nowSecure

        if !prev && nowSecure {
            // Even if the keyboard is already visible (or autoPopup is off), immediately enforce
            // password context so candidates/predictions are hidden and Shift one-shot is cleared.
            onFocusedElementChanged?(.password)
            guard let kbd = keyboard, kbd.autoPopupEnabled else { return }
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
                tEditableMs: 0.0,
                inputContextKind: .password
            )
            lastAutoShowTime = now
            kbd.show(animated: true, perfContext: ctx)
        } else if prev && !nowSecure && openedBySecureInput {
            openedBySecureInput = false
            if let kbd = keyboard, kbd.isVisible && currentFocusedHash == 0 {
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
            // If a non-activating overlay (e.g. Spotlight) currently owns keyboard focus,
            // don't let the underlying frontmost app's stale AX notification hide the keyboard.
            let allowHide = (lastFocusedPID == 0 || lastFocusedPID == activePID)
            evaluateElementAsync(element, pid: activePID, trigger: "ax_focus", tStart: t0, allowHide: allowHide)
        } else {
            evaluateFocusedElementAsync(for: activePID, trigger: "ax_win", allowHide: true)
        }
    }

    private func handleMouseDown(at loc: NSPoint, timestamp: CFTimeInterval, clickCount: Int, isLocal: Bool, fromHidTouch: Bool = false) {
        if debugLogging {
            opdKbdPerfLog(String(format: "[kbd-focus] mouseDown loc=(%.0f,%.0f) cc=%d local=%d hid=%d vis=%d dt=%.3f", loc.x, loc.y, clickCount, isLocal ? 1 : 0, fromHidTouch ? 1 : 0, (keyboard?.isVisible ?? false) ? 1 : 0, timestamp - lastTouchOrMouseDownTime))
        }
        // When GT9966 direct-touch HID just fired, suppress macOS's delayed/synthesized
        // leftMouseDown / directTouch (including clickCount==2) so stale NSEvent.mouseLocation
        // cannot poison doubleTapDetector or cancel the in-flight AX double-tap query.
        if !fromHidTouch && !isLocal && (timestamp - lastHidTouchDownTime) < 0.14 {
            return
        }
        if (timestamp - lastTouchOrMouseDownTime) < 0.035 && clickCount == 1 {
            return
        }
        lastTouchOrMouseDownTime = timestamp
        if fromHidTouch {
            lastHidTouchDownTime = timestamp
        }
        guard let kbd = keyboard else { return }
        if kbd.containsScreenPoint(loc) {
            doubleTapDetector.reset()
            cancelDoubleTapBurst()
            pendingDoubleTapUpCheck = false
            return
        }
        lastTapDownTime = timestamp
        lastTapScreenLoc = loc
        if suppressedElementHash != 0 {
            suppressedElementHash = 0
        }

        let maxInterval = min(max(NSEvent.doubleClickInterval, 0.25), 0.60)
        let isDoubleTap = kbd.doubleTapToShowEnabled && doubleTapDetector.recordMouseDown(
            timestamp: timestamp,
            location: loc,
            clickCount: clickCount,
            maxInterval: maxInterval,
            maxDistance: 52.0
        )
        if isDoubleTap && !kbd.isVisible {
            hideWork?.cancel()
            hideWork = nil
            mouseDownCheckWork?.cancel()
            mouseDownCheckWork = nil
            tapFollowupWork?.cancel()
            tapFollowupWork = nil
            cancelDoubleTapBurst()
            pendingDoubleTapUpCheck = !isLocal
            pendingDoubleTapIsLocal = isLocal
            evaluateDoubleTapShowAsync(at: loc, allowSelfPid: isLocal, isFollowup: false)
            // Safety-net staggered burst: catches cross-app / WebKit / Electron / SwiftUI focus
            // shifts (and lazy AXManualAccessibility activation) that finalize after mouseDown.
            scheduleDoubleTapBurst(at: loc, allowSelfPid: isLocal, delays: [0.055, 0.16, 0.32, 0.52])
            return
        }

        // If the user taps outside the keyboard while composing (e.g. blank area inside TextEdit
        // where the focused AXTextArea hash does not change), immediately clear active composition.
        if !isLocal && kbd.isVisible && kbd.isComposing {
            kbd.clearCompositionOnExternalTap()
        }

        guard !isLocal, kbd.autoPopupEnabled, !kbd.isVisible else { return }
        scheduleEarlyMouseDownCheck(at: loc)
    }

    private func cancelDoubleTapBurst() {
        doubleTapUpWork?.cancel()
        doubleTapUpWork = nil
        for w in doubleTapBurstWorks { w.cancel() }
        doubleTapBurstWorks.removeAll()
    }

    private func scheduleDoubleTapBurst(at loc: NSPoint, allowSelfPid: Bool, delays: [TimeInterval]) {
        for delay in delays {
            let work = DispatchWorkItem { [weak self] in
                guard let self, let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else { return }
                self.evaluateDoubleTapShowAsync(at: loc, allowSelfPid: allowSelfPid, isFollowup: true)
            }
            doubleTapBurstWorks.append(work)
            DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
        }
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
        let shouldTryManualAx = !isFollowup && fallbackPid != 0 && fallbackPid != selfPid && !manualAxEnabledPIDs.contains(fallbackPid)

        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let axTimeout: Float = 0.12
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
                AXUIElementSetMessagingTimeout(appElem, axTimeout)
                var f2: CFTypeRef?
                if AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &f2) == .success,
                   let f2, CFGetTypeID(f2) == AXUIElementGetTypeID() {
                    targetElem = (f2 as! AXUIElement)
                    elemPid = fallbackPid
                }
            }

            // Walk up to 8 ancestors on the focused element too: WebKit/Electron/Notes/SwiftUI
            // frequently report a leaf AXStaticText or inline wrapper as AXFocusedUIElement.
            var res = Self.inspectElementWithAncestorsOffMain(targetElem, pid: elemPid, tAxMs: tAxMs, timeout: axTimeout, maxDepth: 8)
            var matchedByHitTest = false
            var hitRoleForLog = ""
            let focusedMatchesPoint: Bool = {
                guard res.editable else { return false }
                let focusedAppKit: NSRect = (!res.focusedFrameTopLeft.isEmpty && primaryMaxY > 0)
                    ? opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY)
                    : .zero
                return opdPointMatchesFocusedInput(clickPoint: clickLoc, focusedFrame: focusedAppKit, tolerance: 40.0)
            }()

            // Fallback: when switching focus between fields or apps (e.g. WebKit/Electron/Notes/
            // System Settings), kAXFocusedUIElementAttribute can lag behind or still report the
            // PREVIOUS field. Hit-test the exact element under the user's finger (walking up to
            // 10 parent elements to step out of deeply nested DOM/SwiftUI leaves).
            if (!res.editable || !focusedMatchesPoint) && primaryMaxY > 0 {
                let qx = Float(clickLoc.x)
                let qy = Float(primaryMaxY - clickLoc.y)
                var hitRef: AXUIElement?
                if AXUIElementCopyElementAtPosition(sysElem, qx, qy, &hitRef) == .success, let hitEl = hitRef {
                    var cur: AXUIElement? = hitEl
                    for depth in 0..<10 {
                        guard let el = cur else { break }
                        var hPid: pid_t = 0
                        AXUIElementGetPid(el, &hPid)
                        if allowSelfPid || hPid != selfPid {
                            let hRes = Self.inspectElementOffMain(el, pid: hPid, tAxMs: tAxMs, timeout: axTimeout)
                            if depth == 0 { hitRoleForLog = hRes.role }
                            if hRes.editable {
                                res = hRes
                                matchedByHitTest = true
                                break
                            }
                            if hRes.role == "AXWindow" || hRes.role == "AXApplication" {
                                break
                            }
                        }
                        var pRef: CFTypeRef?
                        if AXUIElementCopyAttributeValue(el, kAXParentAttribute as CFString, &pRef) == .success,
                           let pRef, CFGetTypeID(pRef) == AXUIElementGetTypeID() {
                            cur = (pRef as! AXUIElement)
                        } else {
                            break
                        }
                    }
                }
            }

            // Lazily activate Chromium/Electron accessibility trees once per PID on initial miss
            // so the staggered follow-up burst (+55/+160/+320/+520 ms) can see editable DOM nodes.
            var didEnableManualAx = false
            if !res.editable && shouldTryManualAx {
                let appElem = AXUIElementCreateApplication(fallbackPid)
                AXUIElementSetMessagingTimeout(appElem, 0.05)
                let setRC = AXUIElementSetAttributeValue(appElem, "AXManualAccessibility" as CFString, kCFBooleanTrue)
                if setRC == .success || setRC == .attributeUnsupported || setRC == .cannotComplete {
                    didEnableManualAx = true
                }
            }

            Task { @MainActor [weak self] in
                guard let self else { return }
                if didEnableManualAx {
                    self.manualAxEnabledPIDs.insert(fallbackPid)
                }
                guard self.doubleTapGeneration == gen else { return }
                guard let kbd = self.keyboard, kbd.doubleTapToShowEnabled, !kbd.isVisible else {
                    self.pendingDoubleTapUpCheck = false
                    self.cancelDoubleTapBurst()
                    return
                }
                guard res.editable else {
                    if isFollowup || self.debugLogging {
                        opdKbdPerfLog(String(
                            format: "[kbd-focus] dbltap miss editable=0 pid=%d role=%@ hit=%@ pt=(%.0f,%.0f)",
                            res.pid, res.role.isEmpty ? "none" : res.role,
                            hitRoleForLog.isEmpty ? "none" : hitRoleForLog,
                            clickLoc.x, clickLoc.y
                        ))
                    }
                    return
                }
                let focusedAppKit: NSRect = (!res.focusedFrameTopLeft.isEmpty && primaryMaxY > 0)
                    ? opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: primaryMaxY)
                    : .zero
                let inRect = matchedByHitTest || opdPointMatchesFocusedInput(clickPoint: clickLoc, focusedFrame: focusedAppKit, tolerance: 40.0)
                guard inRect else {
                    // Do NOT clear pendingDoubleTapUpCheck on the initial mouseDown probe:
                    // AXFocusedUIElement may still point to the previous field until mouseUp!
                    if isFollowup {
                        opdKbdPerfLog(String(
                            format: "[kbd-focus] dbltap miss outside role=%@ pt=(%.0f,%.0f) rect=(%.0f,%.0f,%.0f,%.0f)",
                            res.role, clickLoc.x, clickLoc.y,
                            focusedAppKit.minX, focusedAppKit.minY, focusedAppKit.width, focusedAppKit.height
                        ))
                    }
                    return
                }

                self.pendingDoubleTapUpCheck = false
                self.cancelDoubleTapBurst()
                self.hideWork?.cancel()
                self.hideWork = nil
                self.suppressedElementHash = 0
                self.currentFocusedHash = res.elemHash
                self.lastFocusedElement = res.element
                self.lastFocusedPID = res.pid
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

    private func scheduleEarlyMouseDownCheck(at loc: NSPoint? = nil) {
        mouseDownCheckWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled, !kbd.isVisible else { return }
            guard AXIsProcessTrusted() else { return }
            self.evaluateSystemFocusedElementAsync(trigger: "mouseDown", allowHide: false, clickLoc: loc)
        }
        mouseDownCheckWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.006, execute: work)
    }

    private func reevaluateAfterExternalTap(at loc: NSPoint? = nil) {
        guard let kbd = keyboard, kbd.autoPopupEnabled, AXIsProcessTrusted() else { return }
        evaluateSystemFocusedElementAsync(trigger: "mouseUp", allowHide: true, scheduleFollowupIfMiss: true, clickLoc: loc)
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

    private func evaluateSystemFocusedElementAsync(trigger: String, allowHide: Bool, scheduleFollowupIfMiss: Bool = false, clickLoc: NSPoint? = nil) {
        evalGeneration &+= 1
        let gen = evalGeneration
        let t0 = CACurrentMediaTime()
        let sysElem = systemWideElement
        let fallbackPid = activePID
        let selfPid = ProcessInfo.processInfo.processIdentifier
        let primaryMaxY = (NSScreen.screens.first ?? NSScreen.main)?.frame.maxY ?? 0
        axQueue.async { [weak self] in
            let tAx0 = CACurrentMediaTime()
            let axTimeout: Float = 0.08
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
                AXUIElementSetMessagingTimeout(appElem, 0.04)
                var f2: CFTypeRef?
                if AXUIElementCopyAttributeValue(appElem, kAXFocusedUIElementAttribute as CFString, &f2) == .success,
                   let f2, CFGetTypeID(f2) == AXUIElementGetTypeID() {
                    targetElem = (f2 as! AXUIElement)
                    elemPid = fallbackPid
                }
            }
            var res = Self.inspectElementOffMain(targetElem, pid: elemPid, tAxMs: tAxMs, timeout: axTimeout)
            // Fallback hit-test under clickLoc for non-activating overlays (e.g. Spotlight, XPC sheets)
            // whose focused element is not exposed via the previous app's activePID.
            if !res.editable, let pt = clickLoc, primaryMaxY > 0 {
                let qx = Float(pt.x)
                let qy = Float(primaryMaxY - pt.y)
                var hitRef: AXUIElement?
                if AXUIElementCopyElementAtPosition(sysElem, qx, qy, &hitRef) == .success, let hitEl = hitRef {
                    var cur: AXUIElement? = hitEl
                    for _ in 0..<5 {
                        guard let el = cur else { break }
                        var hPid: pid_t = 0
                        AXUIElementGetPid(el, &hPid)
                        if hPid != selfPid {
                            let hRes = Self.inspectElementOffMain(el, pid: hPid, tAxMs: tAxMs, timeout: axTimeout)
                            if hRes.editable {
                                res = hRes
                                break
                            }
                        }
                        var pRef: CFTypeRef?
                        if AXUIElementCopyAttributeValue(el, kAXParentAttribute as CFString, &pRef) == .success,
                           let pRef, CFGetTypeID(pRef) == AXUIElementGetTypeID() {
                            cur = (pRef as! AXUIElement)
                        } else {
                            break
                        }
                    }
                }
            }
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
            // Never pop the Aqua-session virtual keyboard over macOS's native LockScreen
            // (e.g. spurious AXTextField focus on loginwindow while switching to OPDUnlock).
            if (trigger == "ax_focus" || IsSecureEventInputEnabled()) && isSessionScreenLocked() {
                return false
            }
            lastFocusedElement = res.element
            lastFocusedPID = res.pid
            lastInputContextKind = res.inputContextKind
            if !res.focusedFrameTopLeft.isEmpty, let scr = NSScreen.screens.first ?? NSScreen.main {
                // Convert Quartz top-left AX coordinates -> AppKit bottom-left screen coordinates
                lastFocusedFrameInScreen = opdQuartzToAppKitRect(res.focusedFrameTopLeft, primaryScreenMaxY: scr.frame.maxY)
            } else {
                lastFocusedFrameInScreen = .zero
            }

            if res.elemHash != currentFocusedHash {
                if res.elemHash != suppressedElementHash {
                    suppressedElementHash = 0
                }
                currentFocusedHash = res.elemHash
                onFocusedElementChanged?(res.inputContextKind)
            }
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
            lastFocusedPID = 0
            lastFocusedFrameInScreen = .zero
            lastInputContextKind = .normal
            if allowHide {
                // Never auto-hide while Secure Event Input is active (Safari/WebKit password
                // fields transiently fail AX editable checks while typing) or right after a
                // keystroke on the virtual keyboard!
                if IsSecureEventInputEnabled() || kbd.isTypingRecently {
                    return false
                }
                currentFocusedHash = 0
                suppressedElementHash = 0
                onFocusedElementChanged?(.normal)
                scheduleAutoHide()
            }
            return false
        }
    }

    private nonisolated static func inspectElementWithAncestorsOffMain(
        _ element: AXUIElement?,
        pid: pid_t,
        tAxMs: Double,
        timeout: Float,
        maxDepth: Int
    ) -> OPDAXInspectionResult {
        let first = inspectElementOffMain(element, pid: pid, tAxMs: tAxMs, timeout: timeout)
        if first.editable || element == nil || first.role == "AXWindow" || first.role == "AXApplication" {
            return first
        }
        var cur = element
        for _ in 1..<maxDepth {
            guard let el = cur else { break }
            var pRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(el, kAXParentAttribute as CFString, &pRef) == .success,
                  let pRef, CFGetTypeID(pRef) == AXUIElementGetTypeID() else {
                break
            }
            let parent = pRef as! AXUIElement
            var pPid: pid_t = pid
            AXUIElementGetPid(parent, &pPid)
            let pRes = inspectElementOffMain(parent, pid: pPid, tAxMs: tAxMs, timeout: timeout)
            if pRes.editable {
                return pRes
            }
            if pRes.role == "AXWindow" || pRes.role == "AXApplication" {
                break
            }
            cur = parent
        }
        return first
    }

    /// Ultra-fast off-main-thread AX inspection: checks kAXRoleAttribute FIRST (1 single ~0.4ms IPC
    /// for standard AXTextField/AXTextArea instead of 4-6 fallback calls that caused 277ms stalls!).
    private nonisolated static func inspectElementOffMain(_ element: AXUIElement?, pid: pid_t, tAxMs: Double, timeout: Float = 0.025) -> OPDAXInspectionResult {
        guard let element else {
            return OPDAXInspectionResult(editable: false, role: "", pid: pid, elemHash: 0, tAxMs: tAxMs, tEditMs: 0, focusedFrameTopLeft: .zero, inputContextKind: .normal, element: nil)
        }
        let tEditStart = CACurrentMediaTime()
        AXUIElementSetMessagingTimeout(element, timeout)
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
        } else if !nonEditableControlRoles.contains(role) {
            if let en = copyBoolAttrStatic(element, attr: kAXEnabledAttribute), !en {
                isEditable = false
            } else if copyBoolAttrStatic(element, attr: "AXEditable") == true {
                isEditable = true
            } else if textContainerRoles.contains(role) {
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
            let bundleID = NSRunningApplication(processIdentifier: pid)?.bundleIdentifier?.lowercased() ?? ""
            let terminalBundles: Set<String> = [
                "com.apple.terminal", "com.googlecode.iterm2", "com.mitchellh.ghostty",
                "org.alacritty", "net.kovidgoyal.kitty", "com.github.wez.wezterm",
                "dev.warp.warp-stable", "com.microsoft.vscode", "com.todesktop.230313mzl4w4u92",
                "com.apple.dt.xcode", "dev.zed.zed", "com.sublimetext.4",
            ]
            let messagingBundles: Set<String> = [
                "com.apple.mobilesms", "com.tencent.xinwechat", "com.tinyspeck.slackmacgap",
                "com.hnc.discord", "ru.keepcoder.telegram", "com.apple.mail",
            ]
            if role == "AXSecureTextField" || subrole == "AXSecureTextField" {
                kind = .password
            } else if role == "AXSearchField" || subrole == "AXSearchField" {
                kind = .search
            } else {
                let desc = ((copyStringAttrStatic(element, attr: kAXDescriptionAttribute) ?? "") + " " +
                            (copyStringAttrStatic(element, attr: kAXPlaceholderValueAttribute) ?? "") + " " +
                            (copyStringAttrStatic(element, attr: kAXTitleAttribute) ?? "")).lowercased()
                if desc.contains("url") || desc.contains("address") || desc.contains("地址") || desc.contains("网址") || desc.contains("http") || desc.contains("website") {
                    kind = .url
                } else if desc.contains("email") || desc.contains("e-mail") || desc.contains("邮箱") {
                    kind = .email
                } else if desc.contains("search") || desc.contains("搜索") || desc.contains("查找") {
                    kind = .search
                } else if terminalBundles.contains(bundleID) || role == "AXTextArea" && (desc.contains("terminal") || desc.contains("shell") || desc.contains("editor")) {
                    kind = .terminal
                } else if messagingBundles.contains(bundleID) || desc.contains("message") || desc.contains("发送") || desc.contains("回复") {
                    kind = .messaging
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
        if IsSecureEventInputEnabled() { return }
        hideWork?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self, let kbd = self.keyboard, kbd.autoPopupEnabled else { return }
            if IsSecureEventInputEnabled() || kbd.isTypingRecently { return }
            opdKbdPerfLog("[kbd-focus] autoHide firing activePID=\(self.activePID) lastFocusedPID=\(self.lastFocusedPID)")
            kbd.hide(animated: true, manual: false)
        }
        hideWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.16, execute: work) // 160 ms anti-flicker debounce
    }

    // MARK: - Tier 1 Window Avoidance AX Helpers (Non-Activating, Off-Main-Thread)

    struct AvoidedWindowRecord: @unchecked Sendable {
        let windowElement: AXUIElement
        let pid: pid_t
        let originalFrameAppKit: CGRect
        let appliedFrameAppKit: CGRect
    }

    private var avoidedWindow: AvoidedWindowRecord?

    /// Attempts to gently lift/shrink the currently focused window via Accessibility so
    /// `focusedFrame.minY >= keyboardFrame.maxY + 16pt` without stealing focus.
    func applyDockedWindowAvoidance(keyboardFrameAppKit: CGRect, focusedFrameAppKit: CGRect) {
        guard AXIsProcessTrusted(), let elem = lastFocusedElement,
              let scr = NSScreen.screens.first ?? NSScreen.main else { return }
        let primaryMaxY = scr.frame.maxY
        let visibleAppKit = scr.visibleFrame
        let pid = activePID
        axQueue.async { [weak self] in
            var winRef: CFTypeRef?
            guard AXUIElementCopyAttributeValue(elem, kAXWindowAttribute as CFString, &winRef) == .success,
                  let wf = winRef, CFGetTypeID(wf) == AXUIElementGetTypeID() else { return }
            let winEl = wf as! AXUIElement
            AXUIElementSetMessagingTimeout(winEl, 0.04)

            let role = Self.copyStringAttrStatic(winEl, attr: kAXRoleAttribute) ?? ""
            let subrole = Self.copyStringAttrStatic(winEl, attr: kAXSubroleAttribute) ?? ""
            let isMin = Self.copyBoolAttrStatic(winEl, attr: kAXMinimizedAttribute) ?? false
            let isFS = Self.copyBoolAttrStatic(winEl, attr: "AXFullScreen") ?? false
            guard !isMin, !isFS, (role.isEmpty || role == "AXWindow"),
                  (subrole.isEmpty || subrole == "AXStandardWindow") else { return }

            var posSettable = DarwinBoolean(false)
            guard AXUIElementIsAttributeSettable(winEl, kAXPositionAttribute as CFString, &posSettable) == .success,
                  posSettable.boolValue else { return }

            guard let curQuartz = Self.copyRectAttrStatic(winEl) else { return }
            let curAppKit = opdQuartzToAppKitRect(curQuartz, primaryScreenMaxY: primaryMaxY)

            guard let plan = OPDViewportAvoidancePlanner.planDockedAvoidance(
                windowFrame: curAppKit,
                focusedFrame: focusedFrameAppKit,
                keyboardFrame: keyboardFrameAppKit,
                visibleScreenFrame: visibleAppKit,
                clearance: 16.0
            ) else { return }

            let targetQuartz = opdAppKitToQuartzRect(plan.newWindowFrame, primaryScreenMaxY: primaryMaxY)
            Self.setRectAttrStatic(winEl, quartzRect: targetQuartz, updateSize: plan.didShrink)
            // Read back the actual WindowServer-clamped frame (e.g. menu bar / min-size clamp)
            // so restoreDockedWindowAvoidance() never mistakes OS clamping for a manual user drag.
            let actualQuartz = Self.copyRectAttrStatic(winEl) ?? targetQuartz
            let actualAppKit = opdQuartzToAppKitRect(actualQuartz, primaryScreenMaxY: primaryMaxY)

            let rec = AvoidedWindowRecord(
                windowElement: winEl,
                pid: pid,
                originalFrameAppKit: curAppKit,
                appliedFrameAppKit: actualAppKit
            )
            Task { @MainActor [weak self] in
                if self?.avoidedWindow == nil {
                    self?.avoidedWindow = rec
                }
            }
        }
    }

    /// Restores the shifted window to its original frame on keyboard hide, UNLESS the user
    /// manually dragged/resized the window in the meantime.
    func restoreDockedWindowAvoidance() {
        guard let rec = avoidedWindow else { return }
        avoidedWindow = nil
        guard let scr = NSScreen.screens.first ?? NSScreen.main else { return }
        let primaryMaxY = scr.frame.maxY
        axQueue.async {
            AXUIElementSetMessagingTimeout(rec.windowElement, 0.04)
            guard let curQuartz = Self.copyRectAttrStatic(rec.windowElement) else { return }
            let curAppKit = opdQuartzToAppKitRect(curQuartz, primaryScreenMaxY: primaryMaxY)
            guard let restoreAppKit = OPDViewportAvoidancePlanner.planDockedRestore(
                originalFrame: rec.originalFrameAppKit,
                appliedFrame: rec.appliedFrameAppKit,
                currentFrame: curAppKit,
                tolerance: 6.0
            ) else { return }
            let restoreQuartz = opdAppKitToQuartzRect(restoreAppKit, primaryScreenMaxY: primaryMaxY)
            let sizeChanged = abs(restoreAppKit.width - curAppKit.width) > 1.0 ||
                              abs(restoreAppKit.height - curAppKit.height) > 1.0
            Self.setRectAttrStatic(rec.windowElement, quartzRect: restoreQuartz, updateSize: sizeChanged)
        }
    }

    private nonisolated static func copyRectAttrStatic(_ el: AXUIElement) -> CGRect? {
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
              AXValueGetValue(sr as! AXValue, .cgSize, &sz) else { return nil }
        return CGRect(origin: pt, size: sz)
    }

    private nonisolated static func setRectAttrStatic(_ el: AXUIElement, quartzRect: CGRect, updateSize: Bool) {
        var pt = quartzRect.origin
        if let pv = AXValueCreate(.cgPoint, &pt) {
            _ = AXUIElementSetAttributeValue(el, kAXPositionAttribute as CFString, pv)
        }
        if updateSize {
            var sz = quartzRect.size
            if let sv = AXValueCreate(.cgSize, &sz) {
                _ = AXUIElementSetAttributeValue(el, kAXSizeAttribute as CFString, sv)
            }
        }
    }

    private func cancelPendingDebounces() {
        hideWork?.cancel()
        hideWork = nil
        mouseDownCheckWork?.cancel()
        mouseDownCheckWork = nil
        tapFollowupWork?.cancel()
        tapFollowupWork = nil
        cancelDoubleTapBurst()
        pendingDoubleTapUpCheck = false
        cancelSecureChecks()
    }
}
