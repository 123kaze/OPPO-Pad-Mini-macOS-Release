// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDPinPadView — Fullscreen 1:1 Dark Clear Liquid Glass PIN, Pattern & Native Password
// Unlock UI for OPPO Pad Mini (OPD2515, 8.8" 1680x2520 @ 120 Hz OLED).
//
// Visual spec aligned with OPDLiquidGlassUI.swift (Boot #117):
//   - NSAppearance(named: .darkAqua) + .glassEffect(.clear.tint(.black.opacity(0.18)).interactive())
//   - Zero Emoji, 100% native macOS SF Symbols
//   - Adaptive physical key diameter >= 13.5 mm across 2.0x / 2.5x / 2.625x HiDPI scales
//   - Zero-latency Touch Down digit input + auto-verify on pinLength
//   - One-handed bias (center / left / right), 120 Hz spring shake, live cooldown timer
//   - Built-in Native Password + Touch QWERTY fallback (zero external keyboard required)

import AppKit
import Combine
import ImageIO
import SwiftUI

enum OPDUnlockMode: String {
    case pin
    case pattern
    case nativePassword
}

enum OPDHandedness: String, CaseIterable {
    case left
    case center
    case right

    var symbolName: String {
        switch self {
        case .left:   return "arrow.left.to.line"
        case .center: return "align.horizontal.center.fill"
        case .right:  return "arrow.right.to.line"
        }
    }
}

struct OPDUnlockStatusModel {
    var username: String = "macos"
    var pinEnabled: Bool = true
    var pinLength: Int = 4
    var patternEnabled: Bool = false
    var defaultMode: String = "pin"
    var handedness: String = "center"
    var hidePattern: Bool = false
    var failCount: Int = 0
    var cooldownRemaining: Int = 0
    var triesUntilNextLock: Int = 5
    var forceNativePassword: Bool = false
    var vaultCorrupt: Bool = false

    static func parse(json: String) -> OPDUnlockStatusModel {
        var m = OPDUnlockStatusModel()
        guard let data = json.data(using: .utf8),
              let dict = try? JSONSerialization.jsonObject(with: data) as? [String: Any] else {
            m.forceNativePassword = true
            m.vaultCorrupt = true
            return m
        }
        if let u = dict["username"] as? String, !u.isEmpty { m.username = u }
        if let v = dict["pinEnabled"] as? Bool { m.pinEnabled = v }
        if let v = dict["pinLength"] as? Int, v >= 4 && v <= 8 { m.pinLength = v }
        if let v = dict["patternEnabled"] as? Bool { m.patternEnabled = v }
        if let v = dict["defaultMode"] as? String { m.defaultMode = v }
        if let v = dict["handedness"] as? String { m.handedness = v }
        if let v = dict["hidePattern"] as? Bool { m.hidePattern = v }
        if let v = dict["failCount"] as? Int { m.failCount = v }
        if let v = dict["cooldownRemaining"] as? Int { m.cooldownRemaining = v }
        if let v = dict["triesUntilNextLock"] as? Int { m.triesUntilNextLock = v }
        if let v = dict["forceNativePassword"] as? Bool { m.forceNativePassword = v }
        if let v = dict["vaultCorrupt"] as? Bool { m.vaultCorrupt = v }
        return m
    }
}

// MARK: - Native Wallpaper Backdrop Loader (fast downscaled thumbnail, <=30 ms)

private func loadLockscreenBackdrop() -> NSImage? {
    let candidates = [
        "/System/Library/Desktop Pictures/.wallpapers/Sonoma Horizon/Sonoma Horizon.heic",
        "/System/Library/Desktop Pictures/Sonoma.heic",
        "/System/Library/Desktop Pictures/Mac Blue.heic",
        "/System/Library/Desktop Pictures/Radial Sky Blue.heic",
    ]
    for path in candidates {
        let url = URL(fileURLWithPath: path)
        guard let src = CGImageSourceCreateWithURL(url as CFURL, nil) else { continue }
        let opts: [CFString: Any] = [
            kCGImageSourceCreateThumbnailFromImageAlways: true,
            kCGImageSourceCreateThumbnailWithTransform: true,
            kCGImageSourceThumbnailMaxPixelSize: 1680,
        ]
        if let cg = CGImageSourceCreateThumbnailAtIndex(src, 0, opts as CFDictionary) {
            return NSImage(cgImage: cg, size: NSSize(width: cg.width, height: cg.height))
        }
    }
    return nil
}

// MARK: - 120 Hz Spring Shake Modifier

struct OPDShakeEffect: GeometryEffect {
    var animatableData: CGFloat

    func effectValue(size: CGSize) -> ProjectionTransform {
        let dx = sin(animatableData * .pi * 6.0) * 14.0 * (1.0 - min(animatableData, 1.0) * 0.25)
        return ProjectionTransform(CGAffineTransform(translationX: dx, y: 0))
    }
}

// MARK: - Zero-Latency Touch-Down Circular Liquid Glass Digit Key

struct OPDPinDigitKey: View {
    let digit: String
    let letters: String
    let diameter: CGFloat
    let disabled: Bool
    let onTouchDown: () -> Void

    @State private var isPressed = false

    var body: some View {
        VStack(spacing: 1) {
            Text(digit)
                .font(.system(size: diameter * 0.40, weight: .regular, design: .rounded))
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.45), radius: 2, y: 1)
            if !letters.isEmpty {
                Text(letters)
                    .font(.system(size: max(9, diameter * 0.125), weight: .semibold, design: .rounded))
                    .tracking(1.2)
                    .foregroundStyle(.white.opacity(0.68))
            }
        }
        .frame(width: diameter, height: diameter)
        .background(
            Circle().fill(isPressed ? Color.white.opacity(0.28) : Color.clear)
        )
        .contentShape(Circle())
        .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Circle())
        .overlay(
            Circle()
                .strokeBorder(
                    Color.white.opacity(isPressed ? 0.65 : 0.22),
                    lineWidth: isPressed ? 1.5 : 0.75
                )
        )
        .scaleEffect(isPressed ? 0.94 : 1.0)
        .animation(.easeOut(duration: 0.08), value: isPressed)
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { _ in
                    guard !disabled, !isPressed else { return }
                    isPressed = true
                    onTouchDown()
                }
                .onEnded { _ in
                    isPressed = false
                }
        )
    }
}

// MARK: - Compact Liquid Glass Touch QWERTY Keyboard for Pre-Login Native Password Fallback

struct OPDLockTouchKeyboard: View {
    @Binding var text: String
    let onSubmit: () -> Void

    @State private var shifted = false
    @State private var symbols = false
    @State private var moreSymbols = false

    private let rowsLower = [
        ["q","w","e","r","t","y","u","i","o","p"],
        ["a","s","d","f","g","h","j","k","l"],
        ["z","x","c","v","b","n","m"],
    ]
    private let rowsSymbols = [
        ["1","2","3","4","5","6","7","8","9","0"],
        ["-","/",":",";","(",")","$","&","@","\""],
        [".",",","?","!","'","_","#","%","*","+"],
    ]
    private let rowsMoreSymbols = [
        ["[","]","{","}","#","%","^","*","+","="],
        ["_","\\","|","~","<",">","`","€","£","¥"],
        [".",",","?","!","'","\"","@","$","&","/"],
    ]

    var body: some View {
        VStack(spacing: 8) {
            let activeRows = symbols ? (moreSymbols ? rowsMoreSymbols : rowsSymbols) : rowsLower
            ForEach(0..<activeRows.count, id: \.self) { r in
                HStack(spacing: 6) {
                    if r == 2 && !symbols {
                        keyButton(symbol: shifted ? "shift.fill" : "shift", width: 54, active: shifted) {
                            shifted.toggle()
                        }
                    } else if r == 2 && symbols {
                        keyButton(label: moreSymbols ? "123" : "#+=", width: 54, active: moreSymbols) {
                            moreSymbols.toggle()
                        }
                    }
                    ForEach(Array(activeRows[r].enumerated()), id: \.offset) { _, ch in
                        let display = (!symbols && shifted) ? ch.uppercased() : ch
                        keyButton(label: display, width: nil, active: false) {
                            text.append(display)
                            if shifted { shifted = false }
                        }
                    }
                    if r == 2 {
                        keyButton(symbol: "delete.left", width: 54, active: false) {
                            if !text.isEmpty { text.removeLast() }
                        }
                    }
                }
            }
            HStack(spacing: 8) {
                keyButton(label: symbols ? "ABC" : "123", width: 76, active: symbols) {
                    symbols.toggle()
                    if !symbols { moreSymbols = false }
                }
                keyButton(label: "空格", width: nil, active: false) {
                    text.append(" ")
                }
                keyButton(symbol: "return", width: 92, active: true) {
                    onSubmit()
                }
            }
        }
        .padding(12)
        .glassEffect(.clear.tint(.black.opacity(0.22)), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
    }

    @ViewBuilder
    private func keyButton(label: String? = nil,
                           symbol: String? = nil,
                           width: CGFloat?,
                           active: Bool,
                           action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Group {
                if let sym = symbol {
                    Image(systemName: sym)
                        .font(.system(size: 16, weight: .semibold))
                } else if let lbl = label {
                    Text(lbl)
                        .font(.system(size: 17, weight: .medium, design: .rounded))
                }
            }
            .foregroundStyle(.white)
            .frame(maxWidth: width == nil ? .infinity : width, minHeight: 44, maxHeight: 44)
            .background(
                RoundedRectangle(cornerRadius: 10, style: .continuous)
                    .fill(active ? Color.accentColor.opacity(0.55) : Color.white.opacity(0.14))
            )
            .contentShape(RoundedRectangle(cornerRadius: 10, style: .continuous))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }
}

// MARK: - Main Fullscreen Liquid Glass Unlock View

struct OPDUnlockRootView: View {
    let initialStatus: OPDUnlockStatusModel
    let onVerifyPin: (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onVerifyPattern: (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onVerifyNative: (String, String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void
    let onUpdatePrefs: (String, String, Bool) -> Void
    let onFetchStatus: (@escaping (String) -> Void) -> Void

    @State private var backdrop: NSImage? = loadLockscreenBackdrop()
    @State private var now: Date = Date()
    @State private var status: OPDUnlockStatusModel
    @State private var mode: OPDUnlockMode
    @State private var handedness: OPDHandedness
    @State private var hidePattern: Bool

    @State private var enteredPin: String = ""
    @State private var nativePassword: String = ""
    @State private var isVerifying: Bool = false
    @State private var isUnlocked: Bool = false
    @State private var isErrorState: Bool = false
    @State private var shakeTrigger: CGFloat = 0
    @State private var bannerMessage: String = ""
    @State private var cooldownSec: Int = 0
    @State private var forceNative: Bool = false

    private let clockTimer = Timer.publish(every: 1.0, on: .main, in: .common).autoconnect()

    init(initialStatus: OPDUnlockStatusModel,
         onVerifyPin: @escaping (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onVerifyPattern: @escaping (String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onVerifyNative: @escaping (String, String, @escaping (Bool, String?, UInt32, UInt32, UInt32, Bool) -> Void) -> Void,
         onUpdatePrefs: @escaping (String, String, Bool) -> Void,
         onFetchStatus: @escaping (@escaping (String) -> Void) -> Void) {
        self.initialStatus = initialStatus
        self.onVerifyPin = onVerifyPin
        self.onVerifyPattern = onVerifyPattern
        self.onVerifyNative = onVerifyNative
        self.onUpdatePrefs = onUpdatePrefs
        self.onFetchStatus = onFetchStatus

        _status = State(initialValue: initialStatus)
        _handedness = State(initialValue: OPDHandedness(rawValue: initialStatus.handedness) ?? .center)
        _hidePattern = State(initialValue: initialStatus.hidePattern)
        _cooldownSec = State(initialValue: initialStatus.cooldownRemaining)
        _forceNative = State(initialValue: initialStatus.forceNativePassword)

        let initMode: OPDUnlockMode
        var initBanner = ""
        if initialStatus.forceNativePassword || initialStatus.vaultCorrupt || (!initialStatus.pinEnabled && !initialStatus.patternEnabled) {
            initMode = .nativePassword
            if initialStatus.vaultCorrupt {
                initBanner = "保险库不可用，请使用系统密码登录"
            } else if initialStatus.forceNativePassword {
                initBanner = "错误次数过多，请使用系统密码登录以重置"
            }
        } else if initialStatus.defaultMode == "pattern" && initialStatus.patternEnabled {
            initMode = .pattern
        } else if initialStatus.pinEnabled {
            initMode = .pin
        } else {
            initMode = .pattern
        }
        _mode = State(initialValue: initMode)
        _bannerMessage = State(initialValue: initBanner)
    }

    // Effective HiDPI scale (1680 px native short edge / logical short edge pt):
    // macOS HiDPI 2.0x / 2.5x / 2.625x all report backingScaleFactor == 2.0, so compute from geo.size.
    private func effectiveScale(for size: CGSize) -> CGFloat {
        let shortSide = min(size.width, size.height)
        guard shortSide > 1.0 else { return 2.5 }
        return max(1.0, min(3.5, 1680.0 / shortSide))
    }

    // Physical button diameter >= 13.5 mm across 2.0x (92pt), 2.5x (76pt), 2.625x (74pt)
    private func keyDiameter(for size: CGSize) -> CGFloat {
        let isLandscape = size.width > size.height
        let physicalTarget = max(74.0, min(94.0, 188.0 / effectiveScale(for: size)))
        if isLandscape {
            return min(physicalTarget, max(72.0, (size.height - 230.0) / 4.8))
        }
        return min(physicalTarget, max(74.0, (size.width - 120.0) / 3.9))
    }

    private var dateFormatter: DateFormatter {
        let f = DateFormatter()
        f.locale = Locale(identifier: "zh_CN")
        f.dateFormat = "M月d日 EEEE"
        return f
    }

    private var timeFormatter: DateFormatter {
        let f = DateFormatter()
        f.dateFormat = "HH:mm"
        return f
    }

    private func triggerErrorShake(_ msg: String) {
        bannerMessage = msg
        isErrorState = true
        withAnimation(.linear(duration: 0.38)) {
            shakeTrigger += 1.0
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.55) {
            isErrorState = false
        }
    }

    private func handleDigit(_ d: String) {
        guard !isVerifying, !isUnlocked, cooldownSec <= 0, !forceNative else { return }
        guard enteredPin.count < status.pinLength else { return }
        enteredPin.append(d)
        if enteredPin.count == status.pinLength {
            submitPin(enteredPin)
        }
    }

    private func submitPin(_ pin: String) {
        isVerifying = true
        onVerifyPin(pin) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            isVerifying = false
            if ok {
                isUnlocked = true
                bannerMessage = ""
                return
            }
            enteredPin = ""
            handleAuthFailure(errCode: errCode, failCnt: Int(failCnt), cdRem: Int(cdRem),
                              triesLeft: Int(triesLeft), forceNat: forceNat)
        }
    }

    private func submitPattern(_ nodes: [Int]) {
        guard !isVerifying, !isUnlocked, cooldownSec <= 0, !forceNative else { return }
        if nodes.count < 4 {
            triggerErrorShake("至少连接 4 个点")
            return
        }
        let patStr = nodes.map(String.init).joined(separator: "-")
        isVerifying = true
        onVerifyPattern(patStr) { ok, errCode, failCnt, cdRem, triesLeft, forceNat in
            isVerifying = false
            if ok {
                isUnlocked = true
                bannerMessage = ""
                return
            }
            handleAuthFailure(errCode: errCode, failCnt: Int(failCnt), cdRem: Int(cdRem),
                              triesLeft: Int(triesLeft), forceNat: forceNat)
        }
    }

    private func submitNativePassword() {
        guard !isVerifying, !nativePassword.isEmpty else { return }
        isVerifying = true
        let pw = nativePassword
        onVerifyNative(status.username, pw) { ok, _, _, _, _, _ in
            isVerifying = false
            if ok {
                isUnlocked = true
                nativePassword = ""
                bannerMessage = ""
            } else {
                nativePassword = ""
                triggerErrorShake("系统密码错误，请重试")
            }
        }
    }

    private func handleAuthFailure(errCode: String?, failCnt: Int, cdRem: Int, triesLeft: Int, forceNat: Bool) {
        status.failCount = failCnt
        status.triesUntilNextLock = triesLeft
        if errCode == "system_password_changed" {
            forceNative = true
            mode = .nativePassword
            triggerErrorShake("系统密码已更新，请用系统密码登录并在 OPDTouchControl 重新同步")
            return
        }
        if errCode == "vault_corrupt" || errCode == "daemon_unreachable" {
            forceNative = true
            mode = .nativePassword
            triggerErrorShake("保险库异常，已自动切换至系统密码")
            return
        }
        if forceNat {
            forceNative = true
            mode = .nativePassword
            triggerErrorShake("错误次数过多，已强制切换至系统密码")
            return
        }
        if cdRem > 0 {
            cooldownSec = cdRem
            triggerErrorShake("已锁定，请 \(cdRem) 秒后重试")
            return
        }
        if triesLeft > 0 {
            triggerErrorShake("验证失败，还剩 \(triesLeft) 次机会")
        } else {
            triggerErrorShake("验证失败，请重试")
        }
    }

    var body: some View {
        GeometryReader { geo in
            let isLandscape = geo.size.width > geo.size.height
            let btnDia = keyDiameter(for: geo.size)
            let keyGap: CGFloat = isLandscape ? 16 : 20

            ZStack {
                // Backdrop wallpaper + dark scrim for 1:1 clear Liquid Glass contrast
                if let img = backdrop {
                    Image(nsImage: img)
                        .resizable()
                        .aspectRatio(contentMode: .fill)
                        .frame(width: geo.size.width, height: geo.size.height)
                        .clipped()
                        .blur(radius: 14)
                        .overlay(Color.black.opacity(0.34))
                } else {
                    LinearGradient(
                        colors: [Color(red: 0.06, green: 0.09, blue: 0.16), Color(red: 0.02, green: 0.03, blue: 0.07)],
                        startPoint: .topLeading,
                        endPoint: .bottomTrailing
                    )
                }

                // Foreground content
                if isLandscape {
                    landscapeLayout(geo: geo, btnDia: btnDia, keyGap: keyGap)
                } else {
                    portraitLayout(geo: geo, btnDia: btnDia, keyGap: keyGap)
                }
            }
            .frame(width: geo.size.width, height: geo.size.height)
        }
        .ignoresSafeArea()
        .onReceive(clockTimer) { t in
            now = t
            if cooldownSec > 0 {
                cooldownSec -= 1
                if cooldownSec > 0 {
                    bannerMessage = "已锁定，请 \(cooldownSec) 秒后重试"
                } else {
                    bannerMessage = ""
                }
            }
        }
    }

    @ViewBuilder
    private func portraitLayout(geo: GeometryProxy, btnDia: CGFloat, keyGap: CGFloat) -> some View {
        VStack(spacing: 0) {
            clockHeader(compact: false)
                .padding(.top, max(44, geo.size.height * 0.055))

            Spacer(minLength: 14)

            HStack(spacing: 0) {
                if handedness == .right { Spacer(minLength: 0) }
                if handedness == .center { Spacer(minLength: 0) }

                unlockCluster(geo: geo, btnDia: btnDia, keyGap: keyGap)

                if handedness == .center { Spacer(minLength: 0) }
                if handedness == .left { Spacer(minLength: 0) }
            }
            .padding(.horizontal, handedness == .center ? 24 : 30)

            Spacer(minLength: 18)

            bottomActionBar
                .padding(.bottom, max(28, geo.size.height * 0.035))
        }
    }

    @ViewBuilder
    private func landscapeLayout(geo: GeometryProxy, btnDia: CGFloat, keyGap: CGFloat) -> some View {
        VStack(spacing: 0) {
            Spacer(minLength: 16)
            HStack(alignment: .center, spacing: 28) {
                if handedness == .right {
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.42)
                    Spacer(minLength: 12)
                    unlockCluster(geo: geo, btnDia: btnDia, keyGap: keyGap)
                        .padding(.trailing, 32)
                } else if handedness == .left {
                    unlockCluster(geo: geo, btnDia: btnDia, keyGap: keyGap)
                        .padding(.leading, 32)
                    Spacer(minLength: 12)
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.42)
                } else {
                    clockHeader(compact: true)
                        .frame(maxWidth: geo.size.width * 0.36)
                    unlockCluster(geo: geo, btnDia: btnDia, keyGap: keyGap)
                }
            }
            .padding(.horizontal, 28)
            Spacer(minLength: 12)
            bottomActionBar
                .padding(.bottom, 22)
        }
    }

    @ViewBuilder
    private func clockHeader(compact: Bool) -> some View {
        VStack(spacing: compact ? 6 : 8) {
            Text(dateFormatter.string(from: now))
                .font(.system(size: compact ? 18 : 20, weight: .semibold, design: .rounded))
                .foregroundStyle(.white.opacity(0.92))
                .shadow(color: .black.opacity(0.4), radius: 4, y: 1)

            Text(timeFormatter.string(from: now))
                .font(.system(size: compact ? 68 : 82, weight: .bold, design: .rounded))
                .monospacedDigit()
                .foregroundStyle(.white)
                .shadow(color: .black.opacity(0.42), radius: 8, y: 2)

            HStack(spacing: 8) {
                Image(systemName: isUnlocked ? "lock.open.fill" : "lock.fill")
                    .font(.system(size: 13, weight: .semibold))
                Text(status.username)
                    .font(.system(size: 15, weight: .semibold, design: .rounded))
            }
            .foregroundStyle(.white.opacity(0.92))
            .padding(.horizontal, 14)
            .padding(.vertical, 6)
            .glassEffect(.clear.tint(.black.opacity(0.18)), in: Capsule())
        }
    }

    @ViewBuilder
    private func unlockCluster(geo: GeometryProxy, btnDia: CGFloat, keyGap: CGFloat) -> some View {
        VStack(spacing: 16) {
            // Status / Cooldown / Error Pill
            if !bannerMessage.isEmpty || cooldownSec > 0 {
                HStack(spacing: 7) {
                    Image(systemName: cooldownSec > 0 ? "clock.badge.exclamationmark" : "exclamationmark.triangle.fill")
                        .font(.system(size: 13, weight: .semibold))
                    Text(cooldownSec > 0 ? "已锁定，请 \(cooldownSec) 秒后重试" : bannerMessage)
                        .font(.system(size: 14, weight: .medium, design: .rounded))
                        .lineLimit(2)
                        .multilineTextAlignment(.center)
                }
                .foregroundStyle(.white)
                .padding(.horizontal, 16)
                .padding(.vertical, 8)
                .glassEffect(.clear.tint(Color.red.opacity(0.32)), in: Capsule())
                .transition(.opacity)
            }

            if isUnlocked {
                VStack(spacing: 14) {
                    Image(systemName: "lock.open.fill")
                        .font(.system(size: 36, weight: .semibold))
                        .foregroundStyle(.white)
                    ProgressView()
                        .controlSize(.regular)
                        .tint(.white)
                    Text("已解锁，正在进入桌面...")
                        .font(.system(size: 15, weight: .medium, design: .rounded))
                        .foregroundStyle(.white.opacity(0.92))
                }
                .padding(.horizontal, 28)
                .padding(.vertical, 24)
                .glassEffect(.clear.tint(.black.opacity(0.18)), in: RoundedRectangle(cornerRadius: 24, style: .continuous))
                .transition(.opacity.combined(with: .scale(scale: 0.96)))
            } else if mode == .pin {
                pinPadContent(btnDia: btnDia, keyGap: keyGap)
            } else if mode == .pattern {
                patternContent(geo: geo)
            } else {
                nativePasswordContent(geo: geo)
            }
        }
        .modifier(OPDShakeEffect(animatableData: shakeTrigger))
    }

    @ViewBuilder
    private func pinPadContent(btnDia: CGFloat, keyGap: CGFloat) -> some View {
        VStack(spacing: 20) {
            // PIN dots
            HStack(spacing: 18) {
                ForEach(0..<status.pinLength, id: \.self) { i in
                    let filled = i < enteredPin.count
                    Circle()
                        .fill(
                            filled
                                ? (isErrorState ? Color.red : Color.white)
                                : Color.clear
                        )
                        .frame(width: 15, height: 15)
                        .overlay(
                            Circle().strokeBorder(
                                isErrorState ? Color.red.opacity(0.95) : Color.white.opacity(0.85),
                                lineWidth: 1.8
                            )
                        )
                        .scaleEffect(filled ? 1.15 : 1.0)
                        .animation(.spring(response: 0.14, dampingFraction: 0.7), value: filled)
                }
            }
            .padding(.bottom, 4)

            let rows: [[(String, String)]] = [
                [("1", ""), ("2", "ABC"), ("3", "DEF")],
                [("4", "GHI"), ("5", "JKL"), ("6", "MNO")],
                [("7", "PQRS"), ("8", "TUV"), ("9", "WXYZ")],
            ]

            VStack(spacing: keyGap) {
                ForEach(0..<3, id: \.self) { r in
                    HStack(spacing: keyGap) {
                        ForEach(0..<3, id: \.self) { c in
                            let item = rows[r][c]
                            OPDPinDigitKey(
                                digit: item.0,
                                letters: item.1,
                                diameter: btnDia,
                                disabled: isVerifying || cooldownSec > 0 || forceNative
                            ) {
                                handleDigit(item.0)
                            }
                        }
                    }
                }
                // Bottom row: [Switch Pattern / Clear] [0] [Delete]
                HStack(spacing: keyGap) {
                    if status.patternEnabled {
                        iconCircleKey(symbol: "point.3.connected.trianglepath.dotted", diameter: btnDia) {
                            enteredPin = ""
                            mode = .pattern
                        }
                    } else {
                        Color.clear.frame(width: btnDia, height: btnDia)
                    }

                    OPDPinDigitKey(
                        digit: "0",
                        letters: "",
                        diameter: btnDia,
                        disabled: isVerifying || cooldownSec > 0 || forceNative
                    ) {
                        handleDigit("0")
                    }

                    iconCircleKey(symbol: "delete.left", diameter: btnDia) {
                        if !enteredPin.isEmpty { enteredPin.removeLast() }
                    }
                    .opacity(enteredPin.isEmpty ? 0.45 : 1.0)
                }
            }
        }
    }

    @ViewBuilder
    private func iconCircleKey(symbol: String, diameter: CGFloat, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Image(systemName: symbol)
                .font(.system(size: diameter * 0.28, weight: .semibold))
                .foregroundStyle(.white)
                .frame(width: diameter, height: diameter)
                .contentShape(Circle())
                .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Circle())
                .overlay(Circle().strokeBorder(Color.white.opacity(0.18), lineWidth: 0.75))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }

    @ViewBuilder
    private func patternContent(geo: GeometryProxy) -> some View {
        let isLandscape = geo.size.width > geo.size.height
        let physicalGrid = max(280.0, min(336.0, 670.0 / effectiveScale(for: geo.size)))
        let gridSz = isLandscape ? min(physicalGrid, geo.size.height - 230.0) : min(physicalGrid, geo.size.width - 76.0)

        VStack(spacing: 14) {
            Text(hidePattern ? "绘制手势（隐私模式）" : "绘制手势解锁")
                .font(.system(size: 16, weight: .medium, design: .rounded))
                .foregroundStyle(.white.opacity(0.88))

            OPDPatternGridView(
                gridSize: gridSz,
                hideTrail: hidePattern,
                isDisabled: isVerifying || cooldownSec > 0 || forceNative,
                isError: isErrorState
            ) { nodes in
                submitPattern(nodes)
            }
            .padding(14)
            .glassEffect(.clear.tint(.black.opacity(0.18)), in: RoundedRectangle(cornerRadius: 32, style: .continuous))
        }
    }

    @ViewBuilder
    private func nativePasswordContent(geo: GeometryProxy) -> some View {
        let cardW = min(geo.size.width - 48, 520.0)
        VStack(spacing: 14) {
            HStack(spacing: 10) {
                Image(systemName: "key.fill")
                    .font(.system(size: 16, weight: .semibold))
                    .foregroundStyle(.white.opacity(0.85))
                SecureField("输入 macOS 登录密码", text: $nativePassword)
                    .textFieldStyle(.plain)
                    .font(.system(size: 18, weight: .medium))
                    .foregroundStyle(.white)
                    .onSubmit { submitNativePassword() }
                Button(action: submitNativePassword) {
                    Image(systemName: "arrow.right.circle.fill")
                        .font(.system(size: 26, weight: .semibold))
                        .foregroundStyle(.white)
                }
                .buttonStyle(.plain)
                .focusEffectDisabled()
                .disabled(nativePassword.isEmpty || isVerifying)
            }
            .padding(.horizontal, 18)
            .padding(.vertical, 14)
            .frame(width: min(cardW, 380))
            .glassEffect(.clear.tint(.black.opacity(0.22)), in: Capsule())
            .overlay(Capsule().strokeBorder(Color.white.opacity(0.28), lineWidth: 1.0))

            OPDLockTouchKeyboard(text: $nativePassword) {
                submitNativePassword()
            }
            .frame(width: cardW)
        }
    }

    @ViewBuilder
    private var bottomActionBar: some View {
        HStack(spacing: 12) {
            // Mode switch pill (PIN <-> Pattern)
            if !forceNative && mode != .nativePassword {
                if mode == .pin && status.patternEnabled {
                    pillButton(symbol: "point.3.connected.trianglepath.dotted", title: "手势解锁") {
                        enteredPin = ""
                        mode = .pattern
                    }
                } else if mode == .pattern && status.pinEnabled {
                    pillButton(symbol: "circle.grid.3x3.fill", title: "PIN 解锁") {
                        mode = .pin
                    }
                }
            }

            // One-handed bias switcher (only for PIN / Pattern)
            if mode != .nativePassword {
                HStack(spacing: 2) {
                    ForEach(OPDHandedness.allCases, id: \.self) { h in
                        Button(action: {
                            withAnimation(.spring(response: 0.28, dampingFraction: 0.82)) {
                                handedness = h
                            }
                            onUpdatePrefs(mode == .pattern ? "pattern" : "pin", h.rawValue, hidePattern)
                        }) {
                            Image(systemName: h.symbolName)
                                .font(.system(size: 14, weight: .semibold))
                                .foregroundStyle(handedness == h ? .black : .white.opacity(0.88))
                                .frame(width: 36, height: 32)
                                .background(
                                    Capsule().fill(handedness == h ? Color.white.opacity(0.92) : Color.clear)
                                )
                                .contentShape(Capsule())
                        }
                        .buttonStyle(.plain)
                        .focusEffectDisabled()
                    }
                }
                .padding(4)
                .glassEffect(.clear.tint(.black.opacity(0.18)), in: Capsule())
            }

            // Always-available "使用系统密码" / return button
            if mode == .nativePassword {
                if !forceNative && (status.pinEnabled || status.patternEnabled) {
                    pillButton(symbol: status.pinEnabled ? "circle.grid.3x3.fill" : "point.3.connected.trianglepath.dotted",
                               title: status.pinEnabled ? "返回 PIN" : "返回手势") {
                        nativePassword = ""
                        mode = status.pinEnabled ? .pin : .pattern
                    }
                }
            } else {
                pillButton(symbol: "keyboard", title: "使用系统密码") {
                    enteredPin = ""
                    mode = .nativePassword
                }
            }
        }
    }

    @ViewBuilder
    private func pillButton(symbol: String, title: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 7) {
                Image(systemName: symbol)
                    .font(.system(size: 14, weight: .semibold))
                Text(title)
                    .font(.system(size: 14, weight: .medium, design: .rounded))
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 16)
            .padding(.vertical, 10)
            .contentShape(Capsule())
            .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Capsule())
            .overlay(Capsule().strokeBorder(Color.white.opacity(0.22), lineWidth: 0.75))
        }
        .buttonStyle(.plain)
        .focusEffectDisabled()
    }
}

// MARK: - C Entrypoint for OPDUnlockMechanism.mm

@_cdecl("OPDCreateUnlockRootView")
public func OPDCreateUnlockRootView(
    _ initialStatusJson: NSString,
    _ onVerifyPin: @escaping @convention(block) (NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onVerifyPattern: @escaping @convention(block) (NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onVerifyNative: @escaping @convention(block) (NSString, NSString, @escaping @convention(block) (ObjCBool, NSString?, UInt32, UInt32, UInt32, ObjCBool) -> Void) -> Void,
    _ onUpdatePrefs: @escaping @convention(block) (NSString, NSString, ObjCBool) -> Void,
    _ onFetchStatus: @escaping @convention(block) (@escaping @convention(block) (NSString) -> Void) -> Void
) -> Unmanaged<NSView> {
    let model = OPDUnlockStatusModel.parse(json: initialStatusJson as String)
    let root = OPDUnlockRootView(
        initialStatus: model,
        onVerifyPin: { pin, cb in
            onVerifyPin(pin as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onVerifyPattern: { pat, cb in
            onVerifyPattern(pat as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onVerifyNative: { user, pw, cb in
            onVerifyNative(user as NSString, pw as NSString) { ok, err, fc, cd, tl, fn in
                cb(ok.boolValue, err as String?, fc, cd, tl, fn.boolValue)
            }
        },
        onUpdatePrefs: { dm, hand, hp in
            onUpdatePrefs(dm as NSString, hand as NSString, ObjCBool(hp))
        },
        onFetchStatus: { cb in
            onFetchStatus { json in
                cb(json as String)
            }
        }
    )
    let hv = NSHostingView(rootView: root)
    hv.appearance = NSAppearance(named: .darkAqua)
    return Unmanaged.passRetained(hv)
}
