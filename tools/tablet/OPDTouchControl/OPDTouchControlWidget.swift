// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 27 Control Center Widgets (6 ControlWidget tiles + AppIntents)
// Allows adding frequently used OPD2515 hardware toggles directly into Control Center & Menu Bar.

import AppIntents
import Foundation
import SwiftUI
import WidgetKit

private let kControlStateFile = "/tmp/opd2515_control_state.json"
private let kLegacyModeFile = "/tmp/opd2515_touch_mode.txt"
private let kNotifControlAction = Notification.Name("org.unixnu.opdtouch.ControlAction")

private struct OPDControlStateSnapshot: Codable {
    var touchMode: String = "touch" // "touch" | "trackpad" | "mouse"
    var keyboardVisible: Bool = false
    var rotationLocked: Bool = false
    var rotationDeg: Int = 0
    var autoRotate: Bool = true
    var alsEnable: Bool = false
    var chargeLimitOn: Bool = false
    var chargeLimitPct: Int = 80
}

private func readControlState() -> OPDControlStateSnapshot {
    if let data = FileManager.default.contents(atPath: kControlStateFile),
       let decoded = try? JSONDecoder().decode(OPDControlStateSnapshot.self, from: data) {
        return decoded
    }
    var fallback = OPDControlStateSnapshot()
    if let s = try? String(contentsOfFile: kLegacyModeFile, encoding: .utf8) {
        let trimmed = s.trimmingCharacters(in: .whitespacesAndNewlines)
        if !trimmed.isEmpty {
            fallback.touchMode = trimmed
        }
    } else if let ud = UserDefaults(suiteName: "org.unixnu.OPDTouchControl"),
              ud.bool(forKey: "IsTrackpadMode") {
        fallback.touchMode = "trackpad"
    }
    return fallback
}

private func writeControlStateAndPost(
    mutate: (inout OPDControlStateSnapshot) -> Void,
    action: String,
    value: String
) {
    var st = readControlState()
    mutate(&st)
    if let data = try? JSONEncoder().encode(st) {
        try? data.write(to: URL(fileURLWithPath: kControlStateFile), options: .atomic)
    }
    if action == "touch_mode" {
        try? value.write(toFile: kLegacyModeFile, atomically: true, encoding: .utf8)
    }
    // Use `object` string because sandboxed extensions reliably deliver object across DNC.
    DistributedNotificationCenter.default().postNotificationName(
        kNotifControlAction,
        object: "\(action)=\(value)",
        userInfo: nil,
        deliverImmediately: true
    )
}

// MARK: - 1. Touch Mode (Direct Touch <-> Virtual Trackpad)

@available(macOS 26.0, *)
struct ToggleOPDTrackpadIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换触控模式"
    static var description = IntentDescription("在 OPPO Pad Mini 上切换原生直触模式与虚拟触控板模式。")

    @Parameter(title: "虚拟触控板")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let mode = value ? "trackpad" : "touch"
        writeControlStateAndPost(mutate: { $0.touchMode = mode }, action: "touch_mode", value: mode)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDTouchModeProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().touchMode == "trackpad" }
}

@available(macOS 26.0, *)
struct OPDTouchModeControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.ModeToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDTouchModeProvider()) { isTrackpad in
            ControlWidgetToggle("触控模式", isOn: isTrackpad, action: ToggleOPDTrackpadIntent()) { isOn in
                Label(
                    isOn ? "触控板" : "直触",
                    systemImage: isOn
                        ? "rectangle.and.hand.point.up.left.filled"
                        : "hand.point.up.left.fill"
                )
            }
        }
        .displayName("OPD 触控模式")
        .description("一键切换原生直触模式与虚拟触控板模式")
    }
}

// MARK: - 2. Virtual Keyboard

@available(macOS 26.0, *)
struct ToggleOPDKeyboardIntent: SetValueIntent {
    static var title: LocalizedStringResource = "呼出或收起虚拟键盘"
    static var description = IntentDescription("切换 OPPO Pad Mini 屏幕虚拟键盘的显示状态。")

    @Parameter(title: "虚拟键盘")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        writeControlStateAndPost(mutate: { $0.keyboardVisible = value }, action: "keyboard", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDKeyboardProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().keyboardVisible }
}

@available(macOS 26.0, *)
struct OPDKeyboardControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.KeyboardToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDKeyboardProvider()) { visible in
            ControlWidgetToggle("虚拟键盘", isOn: visible, action: ToggleOPDKeyboardIntent()) { isOn in
                Label(
                    isOn ? "收起键盘" : "虚拟键盘",
                    systemImage: isOn ? "keyboard.chevron.compact.down.fill" : "keyboard.fill"
                )
            }
        }
        .displayName("OPD 虚拟键盘")
        .description("快速呼出或收起屏幕液态玻璃虚拟键盘")
    }
}

// MARK: - 3. Rotation Lock

@available(macOS 26.0, *)
struct ToggleOPDRotationLockIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换方向锁定"
    static var description = IntentDescription("锁定或解锁 OPPO Pad Mini 当前屏幕旋转方向。")

    @Parameter(title: "方向锁定")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        writeControlStateAndPost(mutate: { $0.rotationLocked = value }, action: "rotation_lock", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDRotationLockState: Equatable {
    let locked: Bool
    let deg: Int
}

@available(macOS 26.0, *)
struct OPDRotationLockProvider: ControlValueProvider {
    var previewValue: OPDRotationLockState { OPDRotationLockState(locked: false, deg: 0) }
    func currentValue() async throws -> OPDRotationLockState {
        let st = readControlState()
        return OPDRotationLockState(locked: st.rotationLocked, deg: st.rotationDeg)
    }
}

@available(macOS 26.0, *)
struct OPDRotationLockControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.RotationLockToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDRotationLockProvider()) { state in
            ControlWidgetToggle("方向锁定", isOn: state.locked, action: ToggleOPDRotationLockIntent()) { isOn in
                Label(
                    isOn ? "已锁 \(state.deg)°" : "方向锁定",
                    systemImage: isOn ? "lock.rotation" : "lock.open.rotation"
                )
            }
        }
        .displayName("OPD 方向锁定")
        .description("锁定当前 0°/90°/180°/270° 屏幕方向")
    }
}

// MARK: - 4. Auto Rotate

@available(macOS 26.0, *)
struct ToggleOPDAutoRotateIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换自动旋转"
    static var description = IntentDescription("开启或关闭 IMU 四向重力自动旋屏。")

    @Parameter(title: "自动旋转")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        writeControlStateAndPost(mutate: { $0.autoRotate = value }, action: "auto_rotate", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDAutoRotateProvider: ControlValueProvider {
    var previewValue: Bool { true }
    func currentValue() async throws -> Bool { readControlState().autoRotate }
}

@available(macOS 26.0, *)
struct OPDAutoRotateControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.AutoRotateToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDAutoRotateProvider()) { enabled in
            ControlWidgetToggle("自动旋转", isOn: enabled, action: ToggleOPDAutoRotateIntent()) { isOn in
                Label(
                    isOn ? "自动旋转" : "手动旋转",
                    systemImage: "arrow.trianglehead.2.clockwise.rotate.90"
                )
            }
        }
        .displayName("OPD 自动旋转")
        .description("开启或关闭 IMU 传感器四向自动旋转")
    }
}

// MARK: - 5. Auto Brightness (ALS)

@available(macOS 26.0, *)
struct ToggleOPDAutoBrightnessIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换自动亮度"
    static var description = IntentDescription("开启或关闭屏下 tcs3720 环境光自动亮度调节。")

    @Parameter(title: "自动亮度")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        writeControlStateAndPost(mutate: { $0.alsEnable = value }, action: "als_enable", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDAutoBrightnessProvider: ControlValueProvider {
    var previewValue: Bool { false }
    func currentValue() async throws -> Bool { readControlState().alsEnable }
}

@available(macOS 26.0, *)
struct OPDAutoBrightnessControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.AutoBrightnessToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDAutoBrightnessProvider()) { enabled in
            ControlWidgetToggle("自动亮度", isOn: enabled, action: ToggleOPDAutoBrightnessIntent()) { isOn in
                Label(
                    isOn ? "自动亮度" : "手动亮度",
                    systemImage: isOn ? "sun.max.fill" : "sun.max"
                )
            }
        }
        .displayName("OPD 自动亮度")
        .description("控制屏下环境光传感器自动调光")
    }
}

// MARK: - 6. 80% Charge Limit

@available(macOS 26.0, *)
struct ToggleOPDChargeLimitIntent: SetValueIntent {
    static var title: LocalizedStringResource = "切换 80% 护电池"
    static var description = IntentDescription("开启或关闭 SOCCP 充电上限滞回保护。")

    @Parameter(title: "护电池限充")
    var value: Bool

    func perform() async throws -> some IntentResult {
        let v = value ? "1" : "0"
        writeControlStateAndPost(mutate: { $0.chargeLimitOn = value }, action: "charge_limit", value: v)
        return .result()
    }
}

@available(macOS 26.0, *)
struct OPDChargeLimitState: Equatable {
    let enabled: Bool
    let pct: Int
}

@available(macOS 26.0, *)
struct OPDChargeLimitProvider: ControlValueProvider {
    var previewValue: OPDChargeLimitState { OPDChargeLimitState(enabled: false, pct: 80) }
    func currentValue() async throws -> OPDChargeLimitState {
        let st = readControlState()
        return OPDChargeLimitState(enabled: st.chargeLimitOn, pct: st.chargeLimitPct)
    }
}

@available(macOS 26.0, *)
struct OPDChargeLimitControlWidget: ControlWidget {
    static let kind: String = "org.unixnu.OPDTouchControl.ChargeLimitToggle"

    var body: some ControlWidgetConfiguration {
        StaticControlConfiguration(kind: Self.kind, provider: OPDChargeLimitProvider()) { state in
            ControlWidgetToggle("护电池", isOn: state.enabled, action: ToggleOPDChargeLimitIntent()) { isOn in
                Label(
                    isOn ? "限充 \(state.pct)%" : "80% 护电池",
                    systemImage: isOn ? "battery.75percent" : "battery.100percent.bolt"
                )
            }
        }
        .displayName("OPD 80% 护电池")
        .description("开启或关闭电池充电上限滞回保护")
    }
}

// MARK: - Widget Bundle

@available(macOS 26.0, *)
@main
struct OPDTouchControlWidgetBundle: WidgetBundle {
    var body: some Widget {
        OPDTouchModeControlWidget()
        OPDKeyboardControlWidget()
        OPDRotationLockControlWidget()
        OPDAutoRotateControlWidget()
        OPDAutoBrightnessControlWidget()
        OPDChargeLimitControlWidget()
    }
}
