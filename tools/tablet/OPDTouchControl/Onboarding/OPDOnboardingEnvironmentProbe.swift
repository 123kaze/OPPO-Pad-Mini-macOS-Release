// SPDX-License-Identifier: BSD-2-Clause-Patent
// Silent asynchronous environment probe, live permission/TIS/Pencil watcher,
// and shared suite icon loader for OPDxxx Onboarding.

import AppKit
import ApplicationServices
import Carbon
import Combine
import Darwin
import Foundation

@MainActor
final class OPDOnboardingProbeStore: ObservableObject {
    @Published var env: OPDOnboardingEnvironment = OPDOnboardingEnvironment()
    @Published var hasCompletedInitialProbe: Bool = false
    @Published var pencilConnected: Bool = false
    @Published var pencilBatteryPct: Int = -1
    @Published var pencilCharging: Bool = false
    @Published var pencilBridgeRunning: Bool = false

    private var watchTimer: Timer?
    private var watchingPermissions = false
    private var watchingPencil = false

    static let opdPinyinSourceID = "org.unixnu.inputmethod.OPDRime.Pinyin"
    static let opdPinyinParentID = "org.unixnu.inputmethod.OPDRime"

    func runSilentProbeAsync(
        externalKeyboardConnected: Bool,
        onComplete: ((OPDOnboardingEnvironment) -> Void)? = nil
    ) {
        let axTrusted = AXIsProcessTrusted()
        let imeEnabled = Self.isOPDPinyinEnabledInTIS()
        Task.detached(priority: .userInitiated) {
            let fm = FileManager.default
            let home = fm.homeDirectoryForCurrentUser.path

            let penInstalled = fm.fileExists(atPath: "/Applications/OPDPenBridge.app")
            let markInstalled = fm.fileExists(atPath: "/Applications/OPDMark.app")
            let imeInstalled = fm.fileExists(atPath: "/Library/Input Methods/OPDInputMethod.app")
                || fm.fileExists(atPath: "\(home)/Library/Input Methods/OPDInputMethod.app")
            let vpuPresent = fm.fileExists(atPath: "\(home)/Library/Firmware/vpu40_1v.mbn")
                || fm.fileExists(atPath: "/Users/macos/Library/Firmware/vpu40_1v.mbn")
            let sensorsPresent = fm.fileExists(atPath: "\(home)/Library/Firmware/sensors_registry.bin")
                || fm.fileExists(atPath: "/Users/macos/Library/Firmware/sensors_registry.bin")
            let colorspaceInstalled = fm.fileExists(atPath: "/Library/LaunchDaemons/org.unixnu.opd-colorspace.plist")

            let unlockResp = OPDUnlockDaemonClient.send(["cmd": "status"])
            let unlockReachable = (unlockResp?["ok"] as? Bool) == true

            let probed = OPDOnboardingEnvironment(
                unlockDaemonReachable: unlockReachable,
                penBridgeInstalled: penInstalled,
                inputMethodInstalled: imeInstalled,
                inputMethodEnabled: imeEnabled,
                opdMarkInstalled: markInstalled,
                accessibilityTrusted: axTrusted,
                externalKeyboardConnected: externalKeyboardConnected,
                vpuFirmwarePresent: vpuPresent,
                sensorsRegistryPresent: sensorsPresent,
                colorspaceDaemonInstalled: colorspaceInstalled
            )

            await MainActor.run { [weak self] in
                guard let self else { return }
                self.env = probed
                self.hasCompletedInitialProbe = true
                onComplete?(probed)
            }
        }
    }

    func setLiveWatch(permissions: Bool, pencil: Bool) {
        watchingPermissions = permissions
        watchingPencil = pencil
        if permissions || pencil {
            pollLiveOnce()
            if watchTimer == nil {
                watchTimer = Timer.scheduledTimer(withTimeInterval: 1.0, repeats: true) { [weak self] _ in
                    Task { @MainActor [weak self] in
                        self?.pollLiveOnce()
                    }
                }
            }
        } else {
            stopLiveWatch()
        }
    }

    func stopLiveWatch() {
        watchTimer?.invalidate()
        watchTimer = nil
        watchingPermissions = false
        watchingPencil = false
    }

    private func pollLiveOnce() {
        if watchingPermissions {
            let ax = AXIsProcessTrusted()
            let ime = Self.isOPDPinyinEnabledInTIS()
            if env.accessibilityTrusted != ax {
                env.accessibilityTrusted = ax
            }
            if env.inputMethodEnabled != ime {
                env.inputMethodEnabled = ime
            }
        }
        if watchingPencil {
            refreshPencilStatus()
        }
    }

    func refreshPencilStatus() {
        let running = !NSRunningApplication.runningApplications(withBundleIdentifier: "org.unixnu.opd-pen-bridge").isEmpty
        pencilBridgeRunning = running
        if let raw = Self.readSysctlString("kern.opd2515_penchg_soc") {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            if let pct = Int(trimmed), pct >= 0, pct <= 100 {
                pencilConnected = true
                pencilBatteryPct = pct
                pencilCharging = pct < 100
                return
            }
        }
        if let penStatus = Self.readSysctlString("hw.opd2515.pen_status") ?? Self.readSysctlString("kern.opd2515_pen_status") {
            let low = penStatus.lowercased()
            if low.contains("attached=1") || low.contains("connected=1") {
                pencilConnected = true
                return
            }
        }
    }

    func launchPenBridgeIfNeeded() {
        let url = URL(fileURLWithPath: "/Applications/OPDPenBridge.app")
        guard FileManager.default.fileExists(atPath: url.path) else { return }
        let cfg = NSWorkspace.OpenConfiguration()
        cfg.activates = false
        NSWorkspace.shared.openApplication(at: url, configuration: cfg) { [weak self] _, _ in
            Task { @MainActor [weak self] in
                self?.refreshPencilStatus()
            }
        }
    }

    func openOPDMark() {
        let url = URL(fileURLWithPath: "/Applications/OPDMark.app")
        guard FileManager.default.fileExists(atPath: url.path) else { return }
        let cfg = NSWorkspace.OpenConfiguration()
        cfg.activates = true
        NSWorkspace.shared.openApplication(at: url, configuration: cfg, completionHandler: nil)
    }

    func requestAccessibilityPermission() {
        let opts = [kAXTrustedCheckOptionPrompt.takeUnretainedValue() as String: true] as CFDictionary
        _ = AXIsProcessTrustedWithOptions(opts)
        if let url = URL(string: "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility") {
            NSWorkspace.shared.open(url)
        }
    }

    /// Attempts to register & enable OPD 拼音（雾凇）via Carbon TIS, falling back to Keyboard Settings if needed.
    @discardableResult
    func enableOPDPinyin() -> Bool {
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        let candidates = [
            "/Library/Input Methods/OPDInputMethod.app",
            "\(home)/Library/Input Methods/OPDInputMethod.app",
        ]
        for path in candidates where FileManager.default.fileExists(atPath: path) {
            TISRegisterInputSource(URL(fileURLWithPath: path) as CFURL)
        }

        let targetIDs = [Self.opdPinyinParentID, Self.opdPinyinSourceID]
        var enabledAny = false
        for tid in targetIDs {
            let filter: [CFString: Any] = [kTISPropertyInputSourceID: tid]
            if let list = TISCreateInputSourceList(filter as CFDictionary, true)?.takeRetainedValue() as? [TISInputSource] {
                for src in list {
                    if TISEnableInputSource(src) == noErr {
                        enabledAny = true
                    }
                }
            }
        }

        let nowEnabled = Self.isOPDPinyinEnabledInTIS()
        env.inputMethodEnabled = nowEnabled
        if !nowEnabled {
            if let url = URL(string: "x-apple.systempreferences:com.apple.Keyboard-Settings.extension") {
                NSWorkspace.shared.open(url)
            }
        }
        return enabledAny || nowEnabled
    }

    static func isOPDPinyinEnabledInTIS() -> Bool {
        let filter: [CFString: Any] = [
            kTISPropertyInputSourceCategory: kTISCategoryKeyboardInputSource as Any,
            kTISPropertyInputSourceIsEnabled: kCFBooleanTrue as Any,
        ]
        guard let rawList = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource] else {
            return false
        }
        for src in rawList {
            if let ptr = TISGetInputSourceProperty(src, kTISPropertyInputSourceID) {
                let sid = Unmanaged<CFString>.fromOpaque(ptr).takeUnretainedValue() as String
                if sid.lowercased().contains("opdrime") {
                    return true
                }
            }
        }
        return false
    }

    static func readSysctlString(_ name: String) -> String? {
        var size: Int = 0
        guard sysctlbyname(name, nil, &size, nil, 0) == 0, size > 0, size < 4096 else { return nil }
        var buf = [CChar](repeating: 0, count: size + 1)
        guard sysctlbyname(name, &buf, &size, nil, 0) == 0 else { return nil }
        return String(cString: buf)
    }

    static func loadSuiteIcon(
        bundledName: String,
        appPaths: [String] = [],
        fallbackBundleMain: Bool = false
    ) -> NSImage? {
        let fm = FileManager.default
        // 1. Prefer bundled 256x256 Liquid Glass suite icon PNGs packaged at build time
        if let url = Bundle.main.url(forResource: bundledName, withExtension: "png", subdirectory: "OnboardingIcons"),
           let img = NSImage(contentsOf: url) {
            return img
        }
        // 2. Fallback to installed companion .app/Contents/Resources/AppIcon.icns
        for p in appPaths where fm.fileExists(atPath: p) {
            let icnsPath = "\(p)/Contents/Resources/AppIcon.icns"
            if fm.fileExists(atPath: icnsPath), let img = NSImage(contentsOfFile: icnsPath) {
                img.size = NSSize(width: 128, height: 128)
                return img
            }
        }
        if fallbackBundleMain {
            let img = NSApp.applicationIconImage?.copy() as? NSImage
            img?.size = NSSize(width: 128, height: 128)
            return img
        }
        return nil
    }
}
