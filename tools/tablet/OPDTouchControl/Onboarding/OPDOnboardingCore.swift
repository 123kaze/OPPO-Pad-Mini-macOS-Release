// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure Foundation/CoreGraphics core logic for OPDxxx Suite Onboarding.
// Compiled directly into both OPDTouchControl.app and tests/onboarding_core_swift_test.swift.

import CoreGraphics
import Foundation

public enum OPDOnboardingStep: String, CaseIterable, Identifiable, Sendable {
    case hello
    case touch
    case keyboard
    case display
    case usb
    case unlock
    case pencil
    case ready

    public var id: String { rawValue }

    public var isOptionalConditional: Bool {
        self == .unlock || self == .pencil
    }
}

public struct OPDOnboardingEnvironment: Equatable, Sendable {
    public var unlockDaemonReachable: Bool
    public var penBridgeInstalled: Bool
    public var inputMethodInstalled: Bool
    public var inputMethodEnabled: Bool
    public var opdMarkInstalled: Bool
    public var accessibilityTrusted: Bool
    public var externalKeyboardConnected: Bool
    public var vpuFirmwarePresent: Bool
    public var sensorsRegistryPresent: Bool
    public var colorspaceDaemonInstalled: Bool

    public init(
        unlockDaemonReachable: Bool = false,
        penBridgeInstalled: Bool = false,
        inputMethodInstalled: Bool = false,
        inputMethodEnabled: Bool = false,
        opdMarkInstalled: Bool = false,
        accessibilityTrusted: Bool = false,
        externalKeyboardConnected: Bool = false,
        vpuFirmwarePresent: Bool = true,
        sensorsRegistryPresent: Bool = true,
        colorspaceDaemonInstalled: Bool = true
    ) {
        self.unlockDaemonReachable = unlockDaemonReachable
        self.penBridgeInstalled = penBridgeInstalled
        self.inputMethodInstalled = inputMethodInstalled
        self.inputMethodEnabled = inputMethodEnabled
        self.opdMarkInstalled = opdMarkInstalled
        self.accessibilityTrusted = accessibilityTrusted
        self.externalKeyboardConnected = externalKeyboardConnected
        self.vpuFirmwarePresent = vpuFirmwarePresent
        self.sensorsRegistryPresent = sensorsRegistryPresent
        self.colorspaceDaemonInstalled = colorspaceDaemonInstalled
    }

    public var hasMissingFirmware: Bool {
        !vpuFirmwarePresent || !sensorsRegistryPresent
    }

    /// Computes the calm, dynamically tailored step sequence.
    /// Uninstalled optional modules (`OPDUnlock`, `OPDPenBridge`) are silently skipped
    /// unless explicitly requested via `forcedStep` or `includeAllOptional`.
    public func activeSteps(
        includeAllOptional: Bool = false,
        forcedStep: OPDOnboardingStep? = nil
    ) -> [OPDOnboardingStep] {
        var steps: [OPDOnboardingStep] = [.hello, .touch, .keyboard, .display, .usb]
        if includeAllOptional || unlockDaemonReachable || forcedStep == .unlock {
            steps.append(.unlock)
        }
        if includeAllOptional || penBridgeInstalled || forcedStep == .pencil {
            steps.append(.pencil)
        }
        steps.append(.ready)
        return steps
    }
}

public enum OPDOnboardingLaunchPolicy {
    public static let currentVersion: Int = 1
    public static let completedVersionKey = "OPDOnboardingCompletedVersion"
    public static let skipDefaultKey = "OPDSkipOnboarding"
    public static let skipEnvName = "OPD_SKIP_ONBOARDING"

    /// Strict guardrails:
    /// - NEVER auto-present in LoginWindow (euid < 500)
    /// - NEVER auto-present when `OPD_SKIP_ONBOARDING` is truthy (`1`/`true`/`yes`) or skip default is set
    /// - Only auto-present once when `completedVersion < currentVersion`
    public static func shouldAutoPresent(
        isLoginWindow: Bool,
        skipEnv: String?,
        skipDefault: Bool,
        completedVersion: Int,
        currentVersion: Int = Self.currentVersion
    ) -> Bool {
        if isLoginWindow { return false }
        if skipDefault { return false }
        if let env = skipEnv?.trimmingCharacters(in: .whitespacesAndNewlines).lowercased(),
           env == "1" || env == "true" || env == "yes" {
            return false
        }
        return completedVersion < currentVersion
    }

    public static func parseStepArgument(_ raw: String?) -> OPDOnboardingStep? {
        guard let raw else { return nil }
        let key = raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if key.isEmpty { return nil }
        switch key {
        case "hello", "welcome", "0":     return .hello
        case "touch", "gesture", "1":     return .touch
        case "keyboard", "kbd", "ime", "2": return .keyboard
        case "display", "view", "look", "3": return .display
        case "usb", "otg", "usbc", "peripherals": return .usb
        case "unlock", "pin", "4":        return .unlock
        case "pencil", "pen", "5":        return .pencil
        case "ready", "done", "6":        return .ready
        default:                          return OPDOnboardingStep(rawValue: key)
        }
    }
}

public enum OPDOnboardingWindowGeometry {
    /// Computes an ergonomic, centered Liquid Glass window frame for OPPO Pad Mini 8.8"
    /// across landscape (`2.0x`/`2.5x`/`2.625x`) and portrait orientations without clipping.
    public static func targetFrame(for visibleFrame: CGRect) -> CGRect {
        let isPortrait = visibleFrame.height > visibleFrame.width
        let targetW: CGFloat
        let targetH: CGFloat
        if isPortrait {
            targetW = min(max(visibleFrame.width - 28, 360), 600)
            targetH = min(max(visibleFrame.height - 48, 520), 700)
        } else {
            targetW = min(max(visibleFrame.width - 36, 560), 760)
            targetH = min(max(visibleFrame.height - 36, 460), 548)
        }
        let clampedW = min(targetW, max(visibleFrame.width - 16, 320))
        let clampedH = min(targetH, max(visibleFrame.height - 16, 320))
        let originX = round(visibleFrame.midX - clampedW * 0.5)
        let originY = round(visibleFrame.midY - clampedH * 0.5)
        return CGRect(x: originX, y: originY, width: round(clampedW), height: round(clampedH))
    }
}

public struct OPDOnboardingNavigator: Equatable, Sendable {
    public private(set) var steps: [OPDOnboardingStep]
    public private(set) var currentStep: OPDOnboardingStep
    /// `+1` when moving forward, `-1` when moving backward (drives directional slide transitions).
    public private(set) var lastDirection: Int = 1

    public init(steps: [OPDOnboardingStep], initialStep: OPDOnboardingStep? = nil) {
        let safeSteps = steps.isEmpty ? [.hello, .ready] : steps
        self.steps = safeSteps
        if let initStep = initialStep, safeSteps.contains(initStep) {
            self.currentStep = initStep
        } else {
            self.currentStep = safeSteps[0]
        }
    }

    public var currentIndex: Int {
        steps.firstIndex(of: currentStep) ?? 0
    }

    public var canGoBack: Bool {
        currentIndex > 0
    }

    public var canGoNext: Bool {
        currentIndex + 1 < steps.count
    }

    @discardableResult
    public mutating func goNext() -> Bool {
        let idx = currentIndex
        guard idx + 1 < steps.count else { return false }
        lastDirection = 1
        currentStep = steps[idx + 1]
        return true
    }

    @discardableResult
    public mutating func goBack() -> Bool {
        let idx = currentIndex
        guard idx > 0 else { return false }
        lastDirection = -1
        currentStep = steps[idx - 1]
        return true
    }

    @discardableResult
    public mutating func jump(to target: OPDOnboardingStep) -> Bool {
        guard let targetIdx = steps.firstIndex(of: target) else { return false }
        let curIdx = currentIndex
        if targetIdx == curIdx { return false }
        lastDirection = targetIdx > curIdx ? 1 : -1
        currentStep = target
        return true
    }

    /// Reconciles steps when an async background probe finishes without jolting the user off their current step.
    public mutating func updateSteps(_ newSteps: [OPDOnboardingStep]) {
        guard !newSteps.isEmpty else { return }
        steps = newSteps
        if !steps.contains(currentStep) {
            currentStep = steps[0]
        }
    }
}

public struct OPDOnboardingSharedState: Codable, Equatable, Sendable {
    public var completedVersion: Int
    public var completedAtEpochSec: Int64

    public init(completedVersion: Int, completedAtEpochSec: Int64) {
        self.completedVersion = completedVersion
        self.completedAtEpochSec = completedAtEpochSec
    }

    public static func defaultFileURL(homeDirectory: URL = FileManager.default.homeDirectoryForCurrentUser) -> URL {
        homeDirectory
            .appendingPathComponent("Library", isDirectory: true)
            .appendingPathComponent("Application Support", isDirectory: true)
            .appendingPathComponent("OPD2515", isDirectory: true)
            .appendingPathComponent("onboarding_state.json", isDirectory: false)
    }

    public static func save(_ state: OPDOnboardingSharedState, to url: URL) throws {
        let dir = url.deletingLastPathComponent()
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        let data = try encoder.encode(state)
        try data.write(to: url, options: .atomic)
    }

    public static func load(from url: URL) -> OPDOnboardingSharedState? {
        guard let data = try? Data(contentsOf: url) else { return nil }
        return try? JSONDecoder().decode(OPDOnboardingSharedState.self, from: data)
    }
}
