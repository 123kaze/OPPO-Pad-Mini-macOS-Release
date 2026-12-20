// SPDX-License-Identifier: BSD-2-Clause-Patent
// 8.8-inch Responsive Liquid Glass Window Controller for OPDxxx Suite Onboarding.
// Features smooth spring-like fade entrance/exit, automatic rotation recentering,
// keyboard navigation, and shared completion persistence.

import AppKit
import Combine
import Foundation
import SwiftUI

@available(macOS 26.0, *)
@MainActor
final class OPDOnboardingWindowController: NSObject, NSWindowDelegate {
    private let store: TouchControlStore
    private let kbd: OPDKeyboardController
    private let telemetry: OPDTelemetryStore
    private let probe = OPDOnboardingProbeStore()

    private let navBox = NavBox()
    private var window: NSWindow?
    private var screenObserver: NSObjectProtocol?
    private var keyMonitor: Any?

    private var onVisibilityChanged: (Bool) -> Void
    private var onCompleted: (_ launchOPDMark: Bool) -> Void

    @MainActor
    final class NavBox: ObservableObject {
        @Published var navigator = OPDOnboardingNavigator(steps: [.hello, .touch, .keyboard, .display, .ready])
    }

    var isVisible: Bool {
        window?.isVisible ?? false
    }

    init(
        store: TouchControlStore,
        kbd: OPDKeyboardController,
        telemetry: OPDTelemetryStore,
        onVisibilityChanged: @escaping (Bool) -> Void,
        onCompleted: @escaping (_ launchOPDMark: Bool) -> Void
    ) {
        self.store = store
        self.kbd = kbd
        self.telemetry = telemetry
        self.onVisibilityChanged = onVisibilityChanged
        self.onCompleted = onCompleted
        super.init()
    }

    func present(initialStep: OPDOnboardingStep? = nil, includeAllOptional: Bool = false) {
        let initialSteps = probe.env.activeSteps(includeAllOptional: includeAllOptional, forcedStep: initialStep)
        navBox.navigator = OPDOnboardingNavigator(steps: initialSteps, initialStep: initialStep)

        // Kick off silent background probe (zero UI stutter during "hello")
        probe.runSilentProbeAsync(externalKeyboardConnected: store.hasExternalHardwareKeyboard) { [weak self] env in
            guard let self else { return }
            let updated = env.activeSteps(includeAllOptional: includeAllOptional, forcedStep: initialStep)
            self.navBox.navigator.updateSteps(updated)
        }

        if window == nil {
            createWindow()
        }
        guard let win = window else { return }

        repositionWindow(win, animated: false)
        win.alphaValue = 0.0
        win.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        onVisibilityChanged(true)

        NSAnimationContext.runAnimationGroup { ctx in
            ctx.duration = 0.34
            ctx.timingFunction = CAMediaTimingFunction(name: .easeOut)
            win.animator().alphaValue = 1.0
        }

        installMonitors()
    }

    func dismiss(markCompleted: Bool, launchOPDMark: Bool = false) {
        removeMonitors()
        probe.stopLiveWatch()
        if kbd.isVisible {
            kbd.hide(animated: true, manual: false)
        }

        if markCompleted {
            Self.persistCompletion()
        }

        guard let win = window else {
            onVisibilityChanged(false)
            if markCompleted { onCompleted(launchOPDMark) }
            return
        }

        NSAnimationContext.runAnimationGroup({ ctx in
            ctx.duration = 0.24
            ctx.timingFunction = CAMediaTimingFunction(name: .easeIn)
            win.animator().alphaValue = 0.0
        }, completionHandler: { [weak self] in
            Task { @MainActor [weak self] in
                guard let self else { return }
                win.orderOut(nil)
                win.alphaValue = 1.0
                self.onVisibilityChanged(false)
                if markCompleted {
                    if launchOPDMark {
                        self.probe.openOPDMark()
                    }
                    self.onCompleted(launchOPDMark)
                }
            }
        })
    }

    static func persistCompletion() {
        UserDefaults.standard.set(OPDOnboardingLaunchPolicy.currentVersion,
                                  forKey: OPDOnboardingLaunchPolicy.completedVersionKey)
        let state = OPDOnboardingSharedState(
            completedVersion: OPDOnboardingLaunchPolicy.currentVersion,
            completedAtEpochSec: Int64(Date().timeIntervalSince1970)
        )
        try? OPDOnboardingSharedState.save(state, to: OPDOnboardingSharedState.defaultFileURL())
    }

    static func shouldAutoPresentNow(isLoginWindow: Bool) -> Bool {
        let ud = UserDefaults.standard
        return OPDOnboardingLaunchPolicy.shouldAutoPresent(
            isLoginWindow: isLoginWindow,
            skipEnv: ProcessInfo.processInfo.environment[OPDOnboardingLaunchPolicy.skipEnvName],
            skipDefault: ud.bool(forKey: OPDOnboardingLaunchPolicy.skipDefaultKey),
            completedVersion: ud.integer(forKey: OPDOnboardingLaunchPolicy.completedVersionKey)
        )
    }

    private func createWindow() {
        let vf = (NSScreen.main ?? NSScreen.screens.first)?.visibleFrame
            ?? NSRect(x: 0, y: 0, width: 1008, height: 672)
        let rect = OPDOnboardingWindowGeometry.targetFrame(for: vf)

        let win = NSWindow(
            contentRect: rect,
            styleMask: [.titled, .closable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        win.title = "OPPO Pad Mini"
        win.titleVisibility = .hidden
        win.titlebarAppearsTransparent = true
        win.isMovableByWindowBackground = true
        win.isReleasedWhenClosed = false
        win.backgroundColor = .windowBackgroundColor
        win.isOpaque = true
        win.hasShadow = true
        win.minSize = NSSize(width: 520, height: 460)
        win.delegate = self

        let wrapper = WrapperView(
            store: store,
            kbd: kbd,
            telemetry: telemetry,
            probe: probe,
            navBox: navBox,
            onFinish: { [weak self] launchMark in
                self?.dismiss(markCompleted: true, launchOPDMark: launchMark)
            },
            onDismissEarly: { [weak self] in
                self?.dismiss(markCompleted: true, launchOPDMark: false)
            }
        )
        let host = NSHostingController(rootView: wrapper)
        win.contentViewController = host
        win.setFrame(rect, display: false)
        window = win
    }

    private func repositionWindow(_ win: NSWindow, animated: Bool) {
        guard let scr = win.screen ?? NSScreen.main ?? NSScreen.screens.first else { return }
        let target = OPDOnboardingWindowGeometry.targetFrame(for: scr.visibleFrame)
        if animated {
            NSAnimationContext.runAnimationGroup { ctx in
                ctx.duration = 0.28
                ctx.timingFunction = CAMediaTimingFunction(name: .easeInEaseOut)
                win.animator().setFrame(target, display: true)
            }
        } else {
            win.setFrame(target, display: true)
        }
    }

    private func installMonitors() {
        removeMonitors()
        screenObserver = NotificationCenter.default.addObserver(
            forName: NSApplication.didChangeScreenParametersNotification,
            object: nil,
            queue: .main
        ) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self, let win = self.window, win.isVisible else { return }
                self.repositionWindow(win, animated: true)
            }
        }
        keyMonitor = NSEvent.addLocalMonitorForEvents(matching: [.keyDown]) { [weak self] ev in
            guard let self, let win = self.window, win.isKeyWindow else { return ev }
            // Do not hijack arrow/Return keys while typing inside the live Keyboard sandbox TextField
            if self.navBox.navigator.currentStep == .keyboard && ev.keyCode != 53 {
                return ev
            }
            switch ev.keyCode {
            case 53: // Escape
                self.dismiss(markCompleted: true, launchOPDMark: false)
                return nil
            case 124, 36, 76: // Right Arrow / Return / Enter
                if self.navBox.navigator.currentStep == .ready {
                    self.dismiss(markCompleted: true, launchOPDMark: false)
                } else {
                    withAnimation(OPDOnboardingTheme.pageSpring) {
                        _ = self.navBox.navigator.goNext()
                    }
                }
                return nil
            case 123: // Left Arrow
                withAnimation(OPDOnboardingTheme.pageSpring) {
                    _ = self.navBox.navigator.goBack()
                }
                return nil
            default:
                return ev
            }
        }
    }

    private func removeMonitors() {
        if let obs = screenObserver {
            NotificationCenter.default.removeObserver(obs)
            screenObserver = nil
        }
        if let m = keyMonitor {
            NSEvent.removeMonitor(m)
            keyMonitor = nil
        }
    }

    func windowWillClose(_ notification: Notification) {
        removeMonitors()
        probe.stopLiveWatch()
        Self.persistCompletion()
        onVisibilityChanged(false)
    }

    private struct WrapperView: View {
        @ObservedObject var store: TouchControlStore
        @ObservedObject var kbd: OPDKeyboardController
        @ObservedObject var telemetry: OPDTelemetryStore
        @ObservedObject var probe: OPDOnboardingProbeStore
        @ObservedObject var navBox: NavBox
        let onFinish: (Bool) -> Void
        let onDismissEarly: () -> Void

        var body: some View {
            OPDOnboardingRootView(
                store: store,
                kbd: kbd,
                telemetry: telemetry,
                probe: probe,
                navigator: $navBox.navigator,
                onFinish: onFinish,
                onDismissEarly: onDismissEarly
            )
        }
    }
}
