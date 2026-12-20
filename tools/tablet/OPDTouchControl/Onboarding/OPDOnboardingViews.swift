// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Setup Assistant-inspired Liquid Glass Onboarding Views for OPDxxx Suite.
// Philosophy: Show, don't tell — hello opening, tactile 144Hz micro-interactions, minimal copy.

import AppKit
import CoreGraphics
import SwiftUI

// MARK: - Root Container View

@available(macOS 26.0, *)
struct OPDOnboardingRootView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController
    @ObservedObject var telemetry: OPDTelemetryStore
    @ObservedObject var probe: OPDOnboardingProbeStore

    @Binding var navigator: OPDOnboardingNavigator
    let onFinish: (_ launchOPDMark: Bool) -> Void
    let onDismissEarly: () -> Void

    @Namespace private var dotNamespace
    @State private var transientHud: (title: String, sub: String, ring: Double?, symbol: String)? = nil
    @State private var hudDismissTask: Task<Void, Never>? = nil

    private var step: OPDOnboardingStep { navigator.currentStep }

    var body: some View {
        ZStack {
            OPDOnboardingAuroraBackdrop(step: step)
                .ignoresSafeArea(.all)

            VStack(spacing: 0) {
                // Top subtle bar (only shows subtle menu bar beacon on Ready step)
                topBar
                    .frame(height: 36)

                // Active screen content with directional depth transition
                ZStack {
                    stepView(for: step)
                        .id(step)
                        .transition(.opdOnboardingSlide(direction: navigator.lastDirection))
                }
                .frame(maxWidth: .infinity, maxHeight: .infinity)
                .padding(.horizontal, 28)

                // Calm Apple Setup Assistant bottom bar (hidden on Hello)
                if step != .hello {
                    bottomBar
                        .transition(.move(edge: .bottom).combined(with: .opacity))
                }
            }

            // Floating mini Fluid Cloud feedback HUD inside window
            if let hud = transientHud {
                VStack {
                    OPDMiniFluidCloudPill(
                        title: hud.title,
                        subtitle: hud.sub,
                        ringProgress: hud.ring,
                        symbol: hud.symbol
                    )
                    .padding(.top, 14)
                    Spacer()
                }
                .transition(.move(edge: .top).combined(with: .scale(scale: 0.9)).combined(with: .opacity))
                .zIndex(50)
                .allowsHitTesting(false)
            }
        }
        .animation(OPDOnboardingTheme.pageSpring, value: step)
        .onChange(of: step) { _, newStep in
            updateLiveWatchers(for: newStep)
        }
        .onAppear {
            updateLiveWatchers(for: step)
        }
        .onDisappear {
            probe.stopLiveWatch()
            hudDismissTask?.cancel()
        }
    }

    private func updateLiveWatchers(for activeStep: OPDOnboardingStep) {
        probe.setLiveWatch(
            permissions: activeStep == .keyboard,
            pencil: activeStep == .pencil
        )
        if activeStep == .unlock {
            store.unlockStore.refresh()
        }
        if activeStep != .keyboard && kbd.isVisible {
            kbd.hide(animated: true, manual: false)
        }
    }

    private func showTransientHud(title: String, sub: String, ring: Double? = nil, symbol: String = "checkmark") {
        hudDismissTask?.cancel()
        withAnimation(OPDOnboardingTheme.bouncySpring) {
            transientHud = (title, sub, ring, symbol)
        }
        hudDismissTask = Task {
            try? await Task.sleep(nanoseconds: 2_300_000_000)
            guard !Task.isCancelled else { return }
            await MainActor.run {
                withAnimation(.easeOut(duration: 0.25)) {
                    transientHud = nil
                }
            }
        }
    }

    @ViewBuilder
    private var topBar: some View {
        HStack {
            Spacer()
            if step == .ready {
                OPDMenuBarBeaconPill()
                    .padding(.trailing, 18)
                    .padding(.top, 8)
                    .transition(.scale(scale: 0.85).combined(with: .opacity))
            }
        }
    }

    @ViewBuilder
    private func stepView(for s: OPDOnboardingStep) -> some View {
        switch s {
        case .hello:
            OPDHelloStepView {
                withAnimation(OPDOnboardingTheme.pageSpring) {
                    _ = navigator.goNext()
                }
            }
        case .touch:
            OPDTouchStepView(store: store) { isTrackpad in
                showTransientHud(
                    title: isTrackpad ? "虚拟触控板" : "直触模式",
                    sub: "四指双击随时切换",
                    symbol: isTrackpad ? "rectangle.and.hand.point.up.left.filled" : "hand.point.up.left.fill"
                )
            }
        case .keyboard:
            OPDKeyboardStepView(store: store, kbd: kbd, probe: probe) { title, sub in
                showTransientHud(title: title, sub: sub, symbol: "keyboard")
            }
        case .display:
            OPDDisplayStepView(store: store, telemetry: telemetry) { title, sub in
                showTransientHud(title: title, sub: sub, symbol: "display")
            }
        case .usb:
            OPDUsbOtgStepView(telemetry: telemetry) { title, sub in
                showTransientHud(title: title, sub: sub, symbol: "cable.connector.horizontal")
            }
        case .unlock:
            OPDUnlockStepView(store: store) { title, sub in
                showTransientHud(title: title, sub: sub, symbol: "lock.shield.fill")
            }
        case .pencil:
            OPDPencilStepView(probe: probe) { pct in
                showTransientHud(
                    title: "OPPO Pencil 3",
                    sub: pct >= 0 ? "电量 \(pct)% · 磁吸已连接" : "磁吸已连接 · 侧键双击就绪",
                    ring: pct >= 0 ? Double(pct) / 100.0 : 0.94,
                    symbol: "applepencil"
                )
            }
        case .ready:
            OPDReadyStepView(
                probe: probe,
                onStartMacOS: { onFinish(false) },
                onLaunchOPDMark: { onFinish(true) }
            )
        }
    }

    private var bottomBar: some View {
        HStack(spacing: 12) {
            Button {
                withAnimation(OPDOnboardingTheme.pageSpring) {
                    _ = navigator.goBack()
                }
            } label: {
                HStack(spacing: 4) {
                    Image(systemName: "chevron.left")
                        .font(.system(size: 12, weight: .semibold))
                    Text("返回")
                        .font(.system(size: 13.5, weight: .medium))
                }
                .foregroundStyle(.secondary)
                .padding(.horizontal, 12)
                .frame(height: 38)
            }
            .buttonStyle(OPDTouchSpringButtonStyle())
            .opacity(navigator.canGoBack ? 1 : 0)
            .disabled(!navigator.canGoBack)

            Spacer()

            // Minimal Apple-style progress dots
            HStack(spacing: 7) {
                ForEach(navigator.steps) { s in
                    let isActive = (s == step)
                    Button {
                        withAnimation(OPDOnboardingTheme.pageSpring) {
                            _ = navigator.jump(to: s)
                        }
                    } label: {
                        Capsule()
                            .fill(isActive ? AnyShapeStyle(OPDOnboardingTheme.brandGradient) : AnyShapeStyle(Color.primary.opacity(0.20)))
                            .frame(width: isActive ? 22 : 7, height: 7)
                            .animation(OPDOnboardingTheme.snappySpring, value: step)
                    }
                    .buttonStyle(.plain)
                }
            }

            Spacer()

            HStack(spacing: 8) {
                if step.isOptionalConditional {
                    Button {
                        withAnimation(OPDOnboardingTheme.pageSpring) {
                            _ = navigator.goNext()
                        }
                    } label: {
                        Text(step == .pencil ? "没有笔，跳过" : "稍后设置")
                            .font(.system(size: 13, weight: .medium))
                            .foregroundStyle(.secondary)
                            .padding(.horizontal, 10)
                            .frame(height: 38)
                    }
                    .buttonStyle(OPDTouchSpringButtonStyle())
                }

                if step != .ready {
                    Button {
                        withAnimation(OPDOnboardingTheme.pageSpring) {
                            _ = navigator.goNext()
                        }
                    } label: {
                        Text("继续")
                            .font(.system(size: 13.5, weight: .semibold))
                            .foregroundStyle(.white)
                            .padding(.horizontal, 24)
                            .frame(height: 40)
                            .background(OPDOnboardingTheme.brandGradient, in: Capsule())
                            .shadow(color: OPDOnboardingTheme.indigo.opacity(0.38), radius: 10, y: 4)
                    }
                    .buttonStyle(OPDTouchSpringButtonStyle())
                } else {
                    // Invisible spacer balancing the left Back button when primary CTA is centered on Ready
                    Color.clear.frame(width: 72, height: 38)
                }
            }
        }
        .padding(.horizontal, 22)
        .padding(.vertical, 14)
    }
}

// MARK: - Screen 0: Animated Cursive "hello" / "你好"

@available(macOS 26.0, *)
private struct OPDHelloStepView: View {
    let onContinue: () -> Void

    @Environment(\.colorScheme) private var scheme
    @State private var strokeProgress: CGFloat = 0.0
    @State private var cnVisible = false
    @State private var buttonVisible = false
    @State private var pulseHalo = false

    var body: some View {
        VStack(spacing: 0) {
            Spacer(minLength: 10)

            ZStack {
                // Soft ambient glow behind the calligraphy stroke
                OPDHelloCursiveShape()
                    .trim(from: 0, to: strokeProgress)
                    .stroke(
                        OPDOnboardingTheme.indigo.opacity(scheme == .dark ? 0.45 : 0.22),
                        style: StrokeStyle(lineWidth: 14, lineCap: .round, lineJoin: .round)
                    )
                    .blur(radius: 12)

                // Crisp main cursive stroke
                OPDHelloCursiveShape()
                    .trim(from: 0, to: strokeProgress)
                    .stroke(
                        OPDOnboardingTheme.helloGradient(for: scheme),
                        style: StrokeStyle(lineWidth: 6.5, lineCap: .round, lineJoin: .round)
                    )
            }
            .frame(width: 320, height: 108)
            .contentShape(Rectangle())
            .onTapGesture {
                replayCalligraphy()
            }

            Text("你好")
                .font(.system(size: 28, weight: .light, design: .rounded))
                .tracking(cnVisible ? 7 : 2)
                .foregroundStyle(OPDOnboardingTheme.helloGradient(for: scheme))
                .opacity(cnVisible ? 0.90 : 0.0)
                .offset(y: cnVisible ? 0 : 8)
                .padding(.top, 6)
                .padding(.bottom, 34)

            ZStack {
                Circle()
                    .stroke(OPDOnboardingTheme.lavender.opacity(pulseHalo ? 0.0 : 0.55), lineWidth: 2)
                    .frame(width: pulseHalo ? 88 : 58, height: pulseHalo ? 88 : 58)

                Button(action: onContinue) {
                    ZStack {
                        Circle()
                            .fill(OPDOnboardingTheme.brandGradient)
                            .overlay(
                                Circle()
                                    .fill(LinearGradient(
                                        colors: [Color.white.opacity(0.36), Color.clear],
                                        startPoint: .topLeading,
                                        endPoint: .center
                                    ))
                            )
                            .overlay(
                                Circle()
                                    .stroke(LinearGradient(
                                        colors: [Color.white.opacity(0.62), Color.white.opacity(0.14)],
                                        startPoint: .topLeading,
                                        endPoint: .bottomTrailing
                                    ), lineWidth: 1.2)
                            )
                        Image(systemName: "arrow.right")
                            .font(.system(size: 22, weight: .semibold))
                            .foregroundStyle(.white)
                    }
                    .frame(width: 60, height: 60)
                    .shadow(color: OPDOnboardingTheme.indigo.opacity(0.50), radius: 18, y: 7)
                }
                .buttonStyle(OPDTouchSpringButtonStyle(pressedScale: 0.92))
            }
            .scaleEffect(buttonVisible ? 1.0 : 0.72)
            .opacity(buttonVisible ? 1.0 : 0.0)

            Spacer(minLength: 16)
        }
        .onAppear {
            startOpeningSequence()
        }
    }

    private func startOpeningSequence() {
        strokeProgress = 0.0
        cnVisible = false
        buttonVisible = false
        pulseHalo = false

        withAnimation(.timingCurve(0.36, 0.04, 0.24, 1.0, duration: 2.0)) {
            strokeProgress = 1.0
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.15) {
            withAnimation(.spring(response: 0.65, dampingFraction: 0.82)) {
                cnVisible = true
            }
        }
        DispatchQueue.main.asyncAfter(deadline: .now() + 1.55) {
            withAnimation(OPDOnboardingTheme.bouncySpring) {
                buttonVisible = true
            }
            withAnimation(.easeOut(duration: 2.0).repeatForever(autoreverses: false)) {
                pulseHalo = true
            }
        }
    }

    private func replayCalligraphy() {
        strokeProgress = 0.0
        withAnimation(.timingCurve(0.36, 0.04, 0.24, 1.0, duration: 1.9)) {
            strokeProgress = 1.0
        }
    }
}

// MARK: - Screen 1: Touch & Virtual Trackpad Interactive Arena

@available(macOS 26.0, *)
private struct OPDTouchStepView: View {
    @ObservedObject var store: TouchControlStore
    let onModeFeedback: (Bool) -> Void

    @Namespace private var modeNS
    @State private var ripples: [OPDTouchRipple] = []
    @State private var shockwaveCount = 0
    @State private var hasExperiencedSwitch = false
    @State private var cursorOrbit = false
    @State private var initialModeSeq: UInt32 = 0

    private var isTrackpad: Bool { store.mode == 4 }

    var body: some View {
        VStack(spacing: 18) {
            VStack(spacing: 6) {
                Text("直触，也是触控板")
                    .font(.system(size: 26, weight: .bold, design: .rounded))
                    .opdStaggered(0)
                Text("四指双击屏幕，感受两种操控")
                    .font(.system(size: 14))
                    .foregroundStyle(.secondary)
                    .opdStaggered(1)
            }

            // Live Interactive Stage
            ZStack {
                RoundedRectangle(cornerRadius: 24, style: .continuous)
                    .fill(isTrackpad
                          ? AnyShapeStyle(OPDOnboardingTheme.indigo.opacity(0.16))
                          : AnyShapeStyle(Color.primary.opacity(0.06)))
                    .overlay(
                        RoundedRectangle(cornerRadius: 24, style: .continuous)
                            .stroke(isTrackpad
                                    ? OPDOnboardingTheme.lavender.opacity(0.65)
                                    : Color.primary.opacity(0.14),
                                    lineWidth: isTrackpad ? 1.5 : 1.0)
                    )

                // Expanding shockwave on mode switch
                OPDShockwaveRing(
                    trigger: shockwaveCount,
                    color: isTrackpad ? OPDOnboardingTheme.lavender : OPDOnboardingTheme.sky
                )
                .frame(width: 120, height: 120)

                // Interactive tap ripples
                ForEach(ripples) { r in
                    OPDExpandingRippleView(point: r.point, color: OPDOnboardingTheme.lavender)
                }

                // Floating trackpad cursor demo when in trackpad mode
                if isTrackpad {
                    Image(systemName: "cursorarrow.motionlines")
                        .font(.system(size: 28, weight: .medium))
                        .foregroundStyle(OPDOnboardingTheme.lavender)
                        .offset(
                            x: cursorOrbit ? 72 : -72,
                            y: cursorOrbit ? -26 : 24
                        )
                        .transition(.scale(scale: 0.6).combined(with: .opacity))
                        .allowsHitTesting(false)
                }

                // Center Layered Liquid Glass Touch / Trackpad Medallion
                VStack(spacing: 12) {
                    OPDTouchModeMedallion(isTrackpad: isTrackpad)

                    Text(isTrackpad ? "虚拟触控板 · 11 项手势" : "直触模式 · 像 iPad 点按")
                        .font(.system(size: 16, weight: .semibold))
                        .contentTransition(.numericText())

                    Text("轻点画布或四指双击试一试")
                        .font(.system(size: 12))
                        .foregroundStyle(.secondary)
                }

                // Celebration checkmark badge when user switches
                if hasExperiencedSwitch {
                    VStack {
                        HStack {
                            Spacer()
                            Label("已切换", systemImage: "checkmark.circle.fill")
                                .font(.system(size: 12, weight: .semibold))
                                .foregroundStyle(OPDOnboardingTheme.green)
                                .padding(.horizontal, 11)
                                .padding(.vertical, 5)
                                .background(OPDOnboardingTheme.green.opacity(0.16), in: Capsule())
                                .padding(14)
                        }
                        Spacer()
                    }
                    .transition(.scale(scale: 0.7).combined(with: .opacity))
                }
            }
            .frame(maxWidth: 520, minHeight: 210, maxHeight: 224)
            .clipShape(RoundedRectangle(cornerRadius: 24, style: .continuous))
            .contentShape(Rectangle())
            .gesture(
                SpatialTapGesture()
                    .onEnded { val in
                        spawnRipple(at: val.location)
                    }
            )
            .opdStaggered(2)

            // Smooth sliding matchedGeometryEffect mode switcher
            HStack(spacing: 6) {
                modePill(title: "直触", symbol: "hand.point.up.left", active: !isTrackpad) {
                    store.selectMode(1)
                    triggerSwitchCelebration(trackpad: false)
                }
                modePill(title: "虚拟触控板", symbol: "rectangle.and.hand.point.up.left", active: isTrackpad) {
                    store.selectMode(4)
                    triggerSwitchCelebration(trackpad: true)
                }
            }
            .padding(4)
            .background(Color.primary.opacity(0.08), in: Capsule())
            .opdStaggered(3)
        }
        .onAppear {
            initialModeSeq = store.modeSeq
            withAnimation(.easeInOut(duration: 2.6).repeatForever(autoreverses: true)) {
                cursorOrbit = true
            }
        }
        .onChange(of: store.modeSeq) { _, newSeq in
            guard newSeq != initialModeSeq else { return }
            triggerSwitchCelebration(trackpad: store.mode == 4)
        }
    }

    private func modePill(title: String, symbol: String, active: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            Label(title, systemImage: symbol)
                .font(.system(size: 13, weight: .semibold))
                .foregroundStyle(active ? .white : .primary)
                .padding(.horizontal, 18)
                .frame(height: 38)
                .background {
                    if active {
                        Capsule()
                            .fill(OPDOnboardingTheme.brandGradient)
                            .matchedGeometryEffect(id: "modeCapsule", in: modeNS)
                            .shadow(color: OPDOnboardingTheme.indigo.opacity(0.35), radius: 8, y: 3)
                    }
                }
        }
        .buttonStyle(OPDTouchSpringButtonStyle())
    }

    private func spawnRipple(at pt: CGPoint) {
        let r = OPDTouchRipple(point: pt)
        ripples.append(r)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.75) {
            ripples.removeAll(where: { $0.id == r.id })
        }
    }

    private func triggerSwitchCelebration(trackpad: Bool) {
        withAnimation(OPDOnboardingTheme.bouncySpring) {
            hasExperiencedSwitch = true
            shockwaveCount += 1
        }
        onModeFeedback(trackpad)
    }
}

// MARK: - Screen 2: Virtual Keyboard & OPD Pinyin Live Sandbox

@available(macOS 26.0, *)
private struct OPDKeyboardStepView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController
    @ObservedObject var probe: OPDOnboardingProbeStore
    let onFeedback: (String, String) -> Void

    @Namespace private var kbdNS
    @State private var sampleText: String = ""
    @FocusState private var fieldFocused: Bool

    private var imeIcon: NSImage? {
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        return OPDOnboardingProbeStore.loadSuiteIcon(
            bundledName: "OPDInputMethod",
            appPaths: [
                "/Library/Input Methods/OPDInputMethod.app",
                "\(home)/Library/Input Methods/OPDInputMethod.app",
            ]
        )
    }

    var body: some View {
        VStack(spacing: 18) {
            VStack(spacing: 6) {
                Text("掌上轻松输入")
                    .font(.system(size: 26, weight: .bold, design: .rounded))
                    .opdStaggered(0)
                Text(store.hasExternalHardwareKeyboard
                     ? "已检测到实体键盘，拔出后自动唤出软键盘"
                     : "轻点下方，试试液态玻璃键盘与 OPD 拼音")
                    .font(.system(size: 14))
                    .foregroundStyle(.secondary)
                    .opdStaggered(1)
            }

            // Minimal Apple Notes-style live writing box
            HStack(spacing: 12) {
                if let icon = imeIcon {
                    Image(nsImage: icon)
                        .resizable()
                        .interpolation(.high)
                        .aspectRatio(contentMode: .fit)
                        .frame(width: 40, height: 40)
                        .shadow(color: OPDOnboardingTheme.indigo.opacity(0.32), radius: 8, y: 3)
                } else {
                    Image(systemName: "keyboard")
                        .font(.system(size: 20, weight: .semibold))
                        .foregroundStyle(OPDOnboardingTheme.indigo)
                        .frame(width: 38, height: 38)
                }

                TextField("写一句「你好」…", text: $sampleText)
                    .textFieldStyle(.plain)
                    .font(.system(size: 16, weight: .medium))
                    .focused($fieldFocused)
                    .onTapGesture {
                        fieldFocused = true
                        if !kbd.isVisible {
                            kbd.show(animated: true)
                        }
                    }

                Button {
                    kbd.toggle()
                } label: {
                    Image(systemName: kbd.isVisible ? "keyboard.chevron.compact.down" : "keyboard")
                        .font(.system(size: 15, weight: .semibold))
                        .foregroundStyle(kbd.isVisible ? .white : .primary)
                        .frame(width: 36, height: 36)
                        .background(
                            kbd.isVisible
                                ? AnyShapeStyle(OPDOnboardingTheme.brandGradient)
                                : AnyShapeStyle(Color.primary.opacity(0.10)),
                            in: Circle()
                        )
                }
                .buttonStyle(OPDTouchSpringButtonStyle())
            }
            .padding(.horizontal, 16)
            .padding(.vertical, 12)
            .frame(maxWidth: 500)
            .background(Color.primary.opacity(0.07), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
            .overlay(
                RoundedRectangle(cornerRadius: 18, style: .continuous)
                    .stroke(fieldFocused ? OPDOnboardingTheme.lavender.opacity(0.75) : Color.primary.opacity(0.14),
                            lineWidth: fieldFocused ? 1.5 : 1)
            )
            .animation(OPDOnboardingTheme.snappySpring, value: fieldFocused)
            .opdStaggered(2)

            // Animated visual silhouette switcher: Docked vs Floating
            HStack(spacing: 12) {
                kbdSilhouetteCard(mode: .docked, title: "停靠底栏", isFloating: false)
                kbdSilhouetteCard(mode: .floating, title: "悬浮迷你", isFloating: true)
            }
            .frame(maxWidth: 500)
            .opdStaggered(3)

            // Just-in-time minimal action pills ONLY when something is missing (invisible when ready!)
            let needAX = !probe.env.accessibilityTrusted
            let needIME = probe.env.inputMethodInstalled && !probe.env.inputMethodEnabled
            if needAX || needIME {
                HStack(spacing: 10) {
                    if needAX {
                        Button {
                            probe.requestAccessibilityPermission()
                        } label: {
                            Label("开启自动弹出权限", systemImage: "hand.tap")
                                .font(.system(size: 12.5, weight: .semibold))
                                .padding(.horizontal, 14)
                                .frame(height: 36)
                                .background(Color.orange.opacity(0.18), in: Capsule())
                                .foregroundStyle(.orange)
                        }
                        .buttonStyle(OPDTouchSpringButtonStyle())
                        .transition(.scale(scale: 0.85).combined(with: .opacity))
                    }
                    if needIME {
                        Button {
                            if probe.enableOPDPinyin() {
                                onFeedback("OPD 拼音已启用", "轻点键盘地球键随时切换")
                            }
                        } label: {
                            Label("一键启用 OPD 拼音", systemImage: "character.textbox")
                                .font(.system(size: 12.5, weight: .semibold))
                                .padding(.horizontal, 14)
                                .frame(height: 36)
                                .background(OPDOnboardingTheme.indigo.opacity(0.20), in: Capsule())
                                .foregroundStyle(OPDOnboardingTheme.lavender)
                        }
                        .buttonStyle(OPDTouchSpringButtonStyle())
                        .transition(.scale(scale: 0.85).combined(with: .opacity))
                    }
                }
                .animation(OPDOnboardingTheme.snappySpring, value: needAX)
                .animation(OPDOnboardingTheme.snappySpring, value: needIME)
            }
        }
    }

    private func kbdSilhouetteCard(mode: OPDKeyboardPresentationMode, title: String, isFloating: Bool) -> some View {
        let selected = (kbd.presentationMode == mode)
        return Button {
            withAnimation(OPDOnboardingTheme.snappySpring) {
                kbd.presentationMode = mode
            }
            if !kbd.isVisible {
                kbd.show(animated: true)
            }
            onFeedback(isFloating ? "悬浮迷你键盘" : "底栏停靠键盘", "可随时拖拽或切换形态")
        } label: {
            VStack(spacing: 10) {
                // Miniature Liquid Glass tablet preview with real keycap rows
                ZStack(alignment: isFloating ? .bottomTrailing : .bottom) {
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .fill(LinearGradient(
                            colors: [
                                Color.primary.opacity(0.09),
                                OPDOnboardingTheme.indigo.opacity(selected ? 0.14 : 0.05),
                            ],
                            startPoint: .topLeading,
                            endPoint: .bottomTrailing
                        ))
                        .overlay(
                            RoundedRectangle(cornerRadius: 12, style: .continuous)
                                .stroke(Color.white.opacity(0.10), lineWidth: 0.7)
                        )
                        .frame(height: 72)

                    OPDMiniKeyboardPreview(isFloating: isFloating, highlighted: selected)
                        .padding(isFloating ? 7 : 5)
                }

                Text(title)
                    .font(.system(size: 13.5, weight: .semibold))
            }
            .padding(12)
            .frame(maxWidth: .infinity)
            .background(Color.primary.opacity(selected ? 0.11 : 0.05), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
            .overlay {
                if selected {
                    RoundedRectangle(cornerRadius: 18, style: .continuous)
                        .stroke(OPDOnboardingTheme.lavender, lineWidth: 2)
                        .matchedGeometryEffect(id: "kbdCardBorder", in: kbdNS)
                } else {
                    RoundedRectangle(cornerRadius: 18, style: .continuous)
                        .stroke(Color.primary.opacity(0.12), lineWidth: 1)
                }
            }
        }
        .buttonStyle(OPDTouchSpringButtonStyle())
    }
}

// MARK: - Screen 3: Choose Your View (Apple "Choose Your Look" Style)

@available(macOS 26.0, *)
private struct OPDDisplayStepView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var telemetry: OPDTelemetryStore
    let onFeedback: (String, String) -> Void

    @Namespace private var scaleNS
    @State private var selectedFactor: Double = 2.5
    @State private var batteryArcProgress: Double = 0.0

    private let options: [(factor: Double, label: String, sampleSize: CGFloat)] = [
        (2.0,   "更多空间", 9.0),
        (2.5,   "推荐",     11.5),
        (2.625, "更大字体", 13.5),
    ]

    var body: some View {
        VStack(spacing: 20) {
            VStack(spacing: 6) {
                Text("选择你的视野")
                    .font(.system(size: 26, weight: .bold, design: .rounded))
                    .opdStaggered(0)
                Text("轻点预览，立即生效")
                    .font(.system(size: 14))
                    .foregroundStyle(.secondary)
                    .opdStaggered(1)
            }

            // 3 Miniature Desktop Look Cards
            HStack(spacing: 12) {
                ForEach(options, id: \.factor) { opt in
                    let isSelected = abs(selectedFactor - opt.factor) < 0.05
                    Button {
                        withAnimation(OPDOnboardingTheme.snappySpring) {
                            selectedFactor = opt.factor
                        }
                        applyHiDpiScale(opt.factor)
                        onFeedback(opt.label, String(format: "%.3g× HiDPI 已生效", opt.factor))
                    } label: {
                        VStack(spacing: 10) {
                            ZStack {
                                RoundedRectangle(cornerRadius: 12, style: .continuous)
                                    .fill(LinearGradient(
                                        colors: [
                                            Color(red: 0.24, green: 0.22, blue: 0.56),
                                            OPDOnboardingTheme.indigo,
                                            Color(red: 0.54, green: 0.45, blue: 0.88),
                                        ],
                                        startPoint: .topLeading,
                                        endPoint: .bottomTrailing
                                    ))

                                VStack(spacing: 0) {
                                    // Miniature macOS translucent menu bar
                                    HStack(spacing: 3) {
                                        Circle().fill(Color.white.opacity(0.75)).frame(width: 3, height: 3)
                                        Capsule().fill(Color.white.opacity(0.45)).frame(width: 16, height: 2.5)
                                        Spacer()
                                        Capsule().fill(Color.white.opacity(0.45)).frame(width: 10, height: 2.5)
                                    }
                                    .padding(.horizontal, 6)
                                    .frame(height: 11)
                                    .background(Color.black.opacity(0.20))

                                    Spacer(minLength: 4)

                                    // Floating frosted miniature window
                                    VStack(alignment: .leading, spacing: 2.5) {
                                        HStack(spacing: 3) {
                                            Circle().fill(Color(red: 1.0, green: 0.37, blue: 0.34)).frame(width: 4.5, height: 4.5)
                                            Circle().fill(Color(red: 1.0, green: 0.74, blue: 0.18)).frame(width: 4.5, height: 4.5)
                                            Circle().fill(Color(red: 0.16, green: 0.78, blue: 0.25)).frame(width: 4.5, height: 4.5)
                                        }
                                        Text("OPPO Pad")
                                            .font(.system(size: opt.sampleSize, weight: .bold))
                                            .foregroundStyle(Color(white: 0.10))
                                        Text("macOS 27.3")
                                            .font(.system(size: max(opt.sampleSize - 2.2, 7.5)))
                                            .foregroundStyle(Color(white: 0.42))
                                    }
                                    .padding(.horizontal, 8)
                                    .padding(.vertical, 6)
                                    .frame(maxWidth: .infinity, alignment: .leading)
                                    .background(Color.white.opacity(0.92), in: RoundedRectangle(cornerRadius: 7, style: .continuous))
                                    .shadow(color: .black.opacity(0.22), radius: 5, y: 2)
                                    .padding(.horizontal, 10)
                                    .scaleEffect(isSelected ? 1.03 : 0.97)

                                    Spacer(minLength: 4)

                                    // Miniature frosted Dock pill
                                    HStack(spacing: 3) {
                                        ForEach(0..<4, id: \.self) { _ in
                                            RoundedRectangle(cornerRadius: 2, style: .continuous)
                                                .fill(Color.white.opacity(0.75))
                                                .frame(width: 6, height: 6)
                                        }
                                    }
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 2.5)
                                    .background(Color.white.opacity(0.24), in: Capsule())
                                    .padding(.bottom, 4)
                                }
                            }
                            .frame(height: 96)
                            .clipShape(RoundedRectangle(cornerRadius: 12, style: .continuous))
                            .overlay(
                                RoundedRectangle(cornerRadius: 12, style: .continuous)
                                    .stroke(Color.white.opacity(0.18), lineWidth: 0.7)
                            )

                            VStack(spacing: 2) {
                                Text(opt.label)
                                    .font(.system(size: 13.5, weight: .semibold))
                                Text(String(format: "%.3g×", opt.factor))
                                    .font(.system(size: 11, design: .rounded))
                                    .foregroundStyle(.secondary)
                            }
                        }
                        .padding(10)
                        .background(Color.primary.opacity(isSelected ? 0.10 : 0.05), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
                        .overlay {
                            if isSelected {
                                RoundedRectangle(cornerRadius: 18, style: .continuous)
                                    .stroke(OPDOnboardingTheme.lavender, lineWidth: 2)
                                    .matchedGeometryEffect(id: "scaleBorder", in: scaleNS)
                            } else {
                                RoundedRectangle(cornerRadius: 18, style: .continuous)
                                    .stroke(Color.primary.opacity(0.12), lineWidth: 1)
                            }
                        }
                    }
                    .buttonStyle(OPDTouchSpringButtonStyle())
                }
            }
            .frame(maxWidth: 540)
            .opdStaggered(2)

            // 2 Compact Animated Ergonomic Pills (Auto-Rotate + 80% Charge Limit)
            HStack(spacing: 12) {
                Button {
                    let next = !store.autoRotateEnable
                    withAnimation(OPDOnboardingTheme.snappySpring) {
                        store.bridge.setAutoRotateEnableValue(next)
                    }
                    onFeedback(next ? "自动旋屏已开启" : "自动旋屏已关闭", "支持四向重力旋转与动态音量键")
                } label: {
                    HStack(spacing: 8) {
                        Image(systemName: "ipad.landscape")
                            .font(.system(size: 14, weight: .semibold))
                            .rotationEffect(.degrees(Double(store.displayRotationDeg)))
                            .foregroundStyle(store.autoRotateEnable ? OPDOnboardingTheme.green : .secondary)
                            .animation(OPDOnboardingTheme.snappySpring, value: store.displayRotationDeg)
                        Text("自动旋屏")
                            .font(.system(size: 13, weight: .semibold))
                    }
                    .padding(.horizontal, 16)
                    .frame(height: 40)
                    .background(
                        store.autoRotateEnable ? OPDOnboardingTheme.indigo.opacity(0.22) : Color.primary.opacity(0.07),
                        in: Capsule()
                    )
                    .overlay(
                        Capsule().stroke(
                            store.autoRotateEnable ? OPDOnboardingTheme.lavender.opacity(0.65) : Color.primary.opacity(0.14),
                            lineWidth: 1
                        )
                    )
                }
                .buttonStyle(OPDTouchSpringButtonStyle())

                Button {
                    let next = !telemetry.chargeLimitOn
                    withAnimation(OPDOnboardingTheme.snappySpring) {
                        telemetry.setChargeLimit(enabled: next, pct: 80)
                        batteryArcProgress = next ? 0.80 : 0.0
                    }
                    onFeedback(next ? "80% 护电池已开启" : "已关闭充电上限", "减少长插电高压老化")
                } label: {
                    HStack(spacing: 8) {
                        ZStack {
                            Circle()
                                .stroke(Color.primary.opacity(0.18), lineWidth: 2.2)
                                .frame(width: 18, height: 18)
                            Circle()
                                .trim(from: 0, to: batteryArcProgress)
                                .stroke(OPDOnboardingTheme.green, style: StrokeStyle(lineWidth: 2.2, lineCap: .round))
                                .rotationEffect(.degrees(-90))
                                .frame(width: 18, height: 18)
                        }
                        Text("80% 护电池")
                            .font(.system(size: 13, weight: .semibold))
                    }
                    .padding(.horizontal, 16)
                    .frame(height: 40)
                    .background(
                        telemetry.chargeLimitOn ? OPDOnboardingTheme.indigo.opacity(0.22) : Color.primary.opacity(0.07),
                        in: Capsule()
                    )
                    .overlay(
                        Capsule().stroke(
                            telemetry.chargeLimitOn ? OPDOnboardingTheme.lavender.opacity(0.65) : Color.primary.opacity(0.14),
                            lineWidth: 1
                        )
                    )
                }
                .buttonStyle(OPDTouchSpringButtonStyle())
            }
            .opdStaggered(3)
        }
        .onAppear {
            telemetry.refreshSwitchesFromKernel()
            selectedFactor = detectCurrentScaleFactor()
            withAnimation(.easeOut(duration: 0.8).delay(0.15)) {
                batteryArcProgress = telemetry.chargeLimitOn ? 0.80 : 0.0
            }
        }
    }

    private func detectCurrentScaleFactor() -> Double {
        guard let cur = CGDisplayCopyDisplayMode(CGMainDisplayID()) else { return 2.5 }
        let shortEdge = Double(min(cur.width, cur.height))
        guard shortEdge > 0 else { return 2.5 }
        let eff = 1680.0 / shortEdge
        if abs(eff - 2.0) < 0.2 { return 2.0 }
        if abs(eff - 2.625) < 0.08 { return 2.625 }
        return 2.5
    }

    private func applyHiDpiScale(_ factor: Double) {
        let d = CGMainDisplayID()
        guard let cur = CGDisplayCopyDisplayMode(d) else { return }
        let landscape = cur.width > cur.height
        let (tw, th): (Int, Int)
        if abs(factor - 2.0) < 0.01 {
            (tw, th) = landscape ? (1260, 840) : (840, 1260)
        } else if abs(factor - 2.5) < 0.01 {
            (tw, th) = landscape ? (1008, 672) : (672, 1008)
        } else {
            (tw, th) = landscape ? (960, 640) : (640, 960)
        }
        let opts = [kCGDisplayShowDuplicateLowResolutionModes: kCFBooleanTrue as Any] as CFDictionary
        guard let modes = CGDisplayCopyAllDisplayModes(d, opts) as? [CGDisplayMode],
              let best = modes.first(where: { $0.width == tw && $0.height == th && $0.pixelWidth == tw * 2 }) else {
            return
        }
        var cfg: CGDisplayConfigRef?
        CGBeginDisplayConfiguration(&cfg)
        CGConfigureDisplayWithDisplayMode(cfg, d, best, nil)
        CGCompleteDisplayConfiguration(cfg, .permanently)
    }
}

// MARK: - Screen 3.5: USB-C OTG & Peripherals

@available(macOS 26.0, *)
private struct OPDUsbOtgStepView: View {
    @ObservedObject var telemetry: OPDTelemetryStore
    let onFeedback: (String, String) -> Void

    @Namespace private var usbModeNS
    @State private var pulseActive = false

    private var autoModeSelected: Bool { telemetry.usbAutoEnableOnLogin }

    var body: some View {
        VStack(spacing: 18) {
            VStack(spacing: 6) {
                Text("USB-C 外设与 OTG")
                    .font(.system(size: 26, weight: .bold, design: .rounded))
                    .opdStaggered(0)
                Text("支持外接键盘、鼠标、U 盘与扩展坞，连接电脑时自动保持串口与网卡")
                    .font(.system(size: 13.5))
                    .foregroundStyle(.secondary)
                    .multilineTextAlignment(.center)
                    .opdStaggered(1)
            }

            // 2 Tactile Liquid Glass Strategy Cards (On-Demand Stock ColorOS vs Auto-On Desktop)
            HStack(spacing: 16) {
                strategyCard(
                    selected: !autoModeSelected,
                    badge: "推荐 · 原厂策略",
                    symbol: "cable.connector",
                    accent: OPDOnboardingTheme.lavender,
                    title: "按需一键开启",
                    subtitle: "平时默认关闭省电，需要接键鼠或扩展坞时在顶部控制中心一键开启；插着使用不限时，拔线闲置 10 分钟自动关闭。",
                    footer: "顶部菜单栏随时切换 · 冷启零写入"
                ) {
                    withAnimation(OPDOnboardingTheme.snappySpring) {
                        telemetry.usbAutoEnableOnLogin = false
                        telemetry.setUsbIdleAutoOff(true)
                        telemetry.setUsbOtgEnabled(false)
                    }
                    onFeedback("按需开启（原厂策略）", "随时可在顶部控制中心一键开启 OTG")
                }

                strategyCard(
                    selected: autoModeSelected,
                    badge: "桌面外设党",
                    symbol: "keyboard.badge.ellipsis",
                    accent: OPDOnboardingTheme.green,
                    title: "登录后自动就绪",
                    subtitle: "每次进入桌面自动开启 USB-C OTG（USB 2.0 稳定模式 + 5V 反向供电），随插随用；连电脑仍自动让路给调试与网卡。",
                    footer: "键鼠 / 扩展坞即插即用 · 不断电"
                ) {
                    withAnimation(OPDOnboardingTheme.snappySpring) {
                        telemetry.usbAutoEnableOnLogin = true
                        telemetry.setUsbIdleAutoOff(false)
                        telemetry.setUsbOtgEnabled(true)
                    }
                    onFeedback("已设为登录自动启用", "USB 2.0 外设模式已开启，即插即用")
                }
            }
            .frame(maxWidth: 580)
            .opdStaggered(2)

            // Compact Live Status & Quick Controls Row
            HStack(spacing: 12) {
                Button {
                    let next = !telemetry.usbStatus.isEnabled
                    withAnimation(OPDOnboardingTheme.snappySpring) {
                        telemetry.setUsbOtgEnabled(next)
                    }
                    onFeedback(
                        next ? "USB-C OTG 已开启" : "USB-C OTG 已关闭",
                        next ? "拔掉电脑线即可直连键盘、鼠标或扩展坞" : "冷启零写入 · 随时可再次开启"
                    )
                } label: {
                    HStack(spacing: 8) {
                        Circle()
                            .fill(telemetry.usbStatus.hostActive
                                  ? OPDOnboardingTheme.green
                                  : (telemetry.usbStatus.isEnabled ? Color.cyan : Color.secondary.opacity(0.45)))
                            .frame(width: 8, height: 8)
                            .scaleEffect(pulseActive && telemetry.usbStatus.isEnabled ? 1.25 : 1.0)
                        Text(telemetry.usbStatus.isEnabled ? "当前：\(telemetry.usbStatus.shortStatusText)" : "点此立即开启 OTG")
                            .font(.system(size: 12.5, weight: .semibold))
                            .lineLimit(1)
                    }
                    .padding(.horizontal, 16)
                    .frame(height: 38)
                    .background(
                        telemetry.usbStatus.isEnabled ? OPDOnboardingTheme.indigo.opacity(0.24) : Color.primary.opacity(0.07),
                        in: Capsule()
                    )
                    .overlay(
                        Capsule().stroke(
                            telemetry.usbStatus.isEnabled ? OPDOnboardingTheme.lavender.opacity(0.65) : Color.primary.opacity(0.14),
                            lineWidth: 1
                        )
                    )
                }
                .buttonStyle(OPDTouchSpringButtonStyle())
                .disabled(!telemetry.usbStatus.available)

                Button {
                    let next = !telemetry.usbIdleAutoOff
                    withAnimation(OPDOnboardingTheme.snappySpring) {
                        telemetry.setUsbIdleAutoOff(next)
                    }
                    onFeedback(
                        next ? "10 分钟无外设自动关闭" : "已关闭空闲自动倒计时",
                        next ? "插着外设正常使用时绝不断电" : "保持常开直至手动关闭"
                    )
                } label: {
                    HStack(spacing: 7) {
                        Image(systemName: telemetry.usbIdleAutoOff ? "timer" : "infinity")
                            .font(.system(size: 13, weight: .semibold))
                            .foregroundStyle(telemetry.usbIdleAutoOff ? OPDOnboardingTheme.green : .secondary)
                        Text(telemetry.usbIdleAutoOff ? "闲置 10 分自动关" : "常开不自动关")
                            .font(.system(size: 12.5, weight: .semibold))
                    }
                    .padding(.horizontal, 14)
                    .frame(height: 38)
                    .background(
                        telemetry.usbIdleAutoOff ? OPDOnboardingTheme.indigo.opacity(0.18) : Color.primary.opacity(0.07),
                        in: Capsule()
                    )
                    .overlay(
                        Capsule().stroke(
                            telemetry.usbIdleAutoOff ? OPDOnboardingTheme.lavender.opacity(0.55) : Color.primary.opacity(0.14),
                            lineWidth: 1
                        )
                    )
                }
                .buttonStyle(OPDTouchSpringButtonStyle())
                .disabled(!telemetry.usbStatus.available)
            }
            .opdStaggered(3)
        }
        .onAppear {
            telemetry.refreshUsbStatusFromKernel()
            withAnimation(.easeInOut(duration: 1.4).repeatForever(autoreverses: true)) {
                pulseActive = true
            }
        }
    }

    private func strategyCard(
        selected: Bool,
        badge: String,
        symbol: String,
        accent: Color,
        title: String,
        subtitle: String,
        footer: String,
        action: @escaping () -> Void
    ) -> some View {
        Button(action: action) {
            VStack(alignment: .leading, spacing: 10) {
                HStack {
                    ZStack {
                        RoundedRectangle(cornerRadius: 12, style: .continuous)
                            .fill(selected ? accent.opacity(0.24) : Color.primary.opacity(0.08))
                            .frame(width: 40, height: 40)
                        Image(systemName: symbol)
                            .font(.system(size: 18, weight: .semibold))
                            .foregroundStyle(selected ? accent : .secondary)
                    }
                    Spacer()
                    Text(badge)
                        .font(.system(size: 10.5, weight: .semibold))
                        .foregroundStyle(selected ? accent : .secondary)
                        .padding(.horizontal, 9)
                        .padding(.vertical, 3.5)
                        .background(
                            (selected ? accent.opacity(0.18) : Color.primary.opacity(0.07)),
                            in: Capsule()
                        )
                }

                Text(title)
                    .font(.system(size: 15.5, weight: .bold, design: .rounded))
                    .foregroundStyle(.primary)

                Text(subtitle)
                    .font(.system(size: 11.8))
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                    .lineSpacing(2)

                Spacer(minLength: 8)

                HStack(spacing: 5) {
                    Image(systemName: selected ? "checkmark.circle.fill" : "circle")
                        .font(.system(size: 11, weight: .semibold))
                        .foregroundStyle(selected ? accent : .secondary.opacity(0.6))
                    Text(footer)
                        .font(.system(size: 10.8, weight: .medium))
                        .foregroundStyle(selected ? Color.primary.opacity(0.88) : Color.secondary)
                }
            }
            .padding(16)
            .frame(maxWidth: .infinity, minHeight: 196, maxHeight: 196, alignment: .topLeading)
            .background(Color.primary.opacity(selected ? 0.10 : 0.05), in: RoundedRectangle(cornerRadius: 20, style: .continuous))
            .overlay {
                if selected {
                    RoundedRectangle(cornerRadius: 20, style: .continuous)
                        .stroke(OPDOnboardingTheme.lavender, lineWidth: 2)
                        .matchedGeometryEffect(id: "usbStrategyBorder", in: usbModeNS)
                } else {
                    RoundedRectangle(cornerRadius: 20, style: .continuous)
                        .stroke(Color.primary.opacity(0.12), lineWidth: 1)
                }
            }
        }
        .buttonStyle(OPDTouchSpringButtonStyle())
    }
}

// MARK: - Screen 4: Touch Unlock (OPDUnlock)

@available(macOS 26.0, *)
private struct OPDUnlockStepView: View {
    @ObservedObject var store: TouchControlStore
    let onFeedback: (String, String) -> Void

    @State private var showEnrollSheet = false
    @State private var unlockExpanded = true
    @State private var patternTrace: CGFloat = 0.0
    @State private var activePinDot: Int = 0

    var body: some View {
        VStack(spacing: 20) {
            VStack(spacing: 6) {
                Text("触控解锁")
                    .font(.system(size: 26, weight: .bold, design: .rounded))
                    .opdStaggered(0)
                Text("锁屏时无需键盘，指尖轻点即可解锁")
                    .font(.system(size: 14))
                    .foregroundStyle(.secondary)
                    .opdStaggered(1)
            }

            HStack(spacing: 16) {
                // PIN Visual Tile — Miniature Liquid Glass Numeric Keypad
                Button {
                    store.unlockStore.updatePrefs(defaultMode: "pin")
                    showEnrollSheet = true
                } label: {
                    VStack(spacing: 14) {
                        LazyVGrid(columns: Array(repeating: GridItem(.fixed(24), spacing: 8), count: 3), spacing: 8) {
                            ForEach(0..<9, id: \.self) { idx in
                                let lit = (idx == activePinDot)
                                ZStack {
                                    Circle()
                                        .fill(lit
                                              ? AnyShapeStyle(OPDOnboardingTheme.brandGradient)
                                              : AnyShapeStyle(Color.white.opacity(0.11)))
                                        .overlay(
                                            Circle().stroke(
                                                lit ? Color.white.opacity(0.65) : Color.white.opacity(0.22),
                                                lineWidth: 0.9
                                            )
                                        )
                                        .shadow(color: lit ? OPDOnboardingTheme.lavender.opacity(0.55) : .clear, radius: 6)
                                    Text("\(idx + 1)")
                                        .font(.system(size: 10.5, weight: .semibold, design: .rounded))
                                        .foregroundStyle(lit ? .white : .primary.opacity(0.75))
                                }
                                .frame(width: 24, height: 24)
                                .scaleEffect(lit ? 1.14 : 1.0)
                                .animation(.spring(response: 0.28, dampingFraction: 0.72), value: activePinDot)
                            }
                        }
                        .frame(height: 88)

                        VStack(spacing: 3) {
                            Text("数字 PIN")
                                .font(.system(size: 15, weight: .semibold))
                            Text(store.unlockStore.authdbEnabled && store.unlockStore.pinEnabled ? "已开启" : "4 位或 6 位大按键")
                                .font(.system(size: 11.5))
                                .foregroundStyle(store.unlockStore.authdbEnabled && store.unlockStore.pinEnabled ? OPDOnboardingTheme.green : .secondary)
                        }
                    }
                    .padding(20)
                    .frame(maxWidth: .infinity)
                    .background(Color.primary.opacity(0.07), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                    .overlay(
                        RoundedRectangle(cornerRadius: 22, style: .continuous)
                            .stroke(store.unlockStore.defaultMode == "pin" && store.unlockStore.authdbEnabled
                                    ? OPDOnboardingTheme.green.opacity(0.7)
                                    : Color.primary.opacity(0.14),
                                    lineWidth: 1.5)
                    )
                }
                .buttonStyle(OPDTouchSpringButtonStyle())

                // 3x3 Pattern Visual Tile — Luminous Frosted Nodes + Glowing Trace
                Button {
                    store.unlockStore.updatePrefs(defaultMode: "pattern")
                    showEnrollSheet = true
                } label: {
                    VStack(spacing: 14) {
                        ZStack {
                            OPDPatternPreviewPath()
                                .trim(from: 0, to: patternTrace)
                                .stroke(
                                    OPDOnboardingTheme.lavender.opacity(0.50),
                                    style: StrokeStyle(lineWidth: 7.5, lineCap: .round, lineJoin: .round)
                                )
                                .blur(radius: 4)
                            OPDPatternPreviewPath()
                                .trim(from: 0, to: patternTrace)
                                .stroke(
                                    OPDOnboardingTheme.brandGradient,
                                    style: StrokeStyle(lineWidth: 3.2, lineCap: .round, lineJoin: .round)
                                )
                            LazyVGrid(columns: Array(repeating: GridItem(.fixed(24), spacing: 8), count: 3), spacing: 8) {
                                ForEach(0..<9, id: \.self) { idx in
                                    let onPath = (idx == 0 || idx == 1 || idx == 5 || idx == 7)
                                    ZStack {
                                        if onPath {
                                            Circle()
                                                .fill(OPDOnboardingTheme.lavender.opacity(0.24))
                                                .frame(width: 22, height: 22)
                                                .overlay(Circle().stroke(OPDOnboardingTheme.lavender.opacity(0.65), lineWidth: 0.9))
                                        }
                                        Circle()
                                            .fill(onPath ? Color.white : Color.primary.opacity(0.24))
                                            .frame(width: onPath ? 8 : 7, height: onPath ? 8 : 7)
                                    }
                                    .frame(width: 24, height: 24)
                                }
                            }
                        }
                        .frame(width: 88, height: 88)

                        VStack(spacing: 3) {
                            Text("九宫格手势")
                                .font(.system(size: 15, weight: .semibold))
                            Text(store.unlockStore.authdbEnabled && store.unlockStore.patternEnabled ? "已开启" : "一滑即解")
                                .font(.system(size: 11.5))
                                .foregroundStyle(store.unlockStore.authdbEnabled && store.unlockStore.patternEnabled ? OPDOnboardingTheme.green : .secondary)
                        }
                    }
                    .padding(20)
                    .frame(maxWidth: .infinity)
                    .background(Color.primary.opacity(0.07), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
                    .overlay(
                        RoundedRectangle(cornerRadius: 22, style: .continuous)
                            .stroke(store.unlockStore.defaultMode == "pattern" && store.unlockStore.authdbEnabled
                                    ? OPDOnboardingTheme.green.opacity(0.7)
                                    : Color.primary.opacity(0.14),
                                    lineWidth: 1.5)
                    )
                }
                .buttonStyle(OPDTouchSpringButtonStyle())
            }
            .frame(maxWidth: 480)
            .opdStaggered(2)
        }
        .onAppear {
            startPreviewAnimations()
        }
        .sheet(isPresented: $showEnrollSheet, onDismiss: {
            store.unlockStore.refresh()
            if store.unlockStore.authdbEnabled {
                onFeedback("触控解锁已开启", "锁屏后指尖即可解锁钥匙串")
            }
        }) {
            VStack(spacing: 12) {
                HStack {
                    Text("配置触控解锁")
                        .font(.headline)
                    Spacer()
                    Button("完成") { showEnrollSheet = false }
                        .keyboardShortcut(.cancelAction)
                }
                OPDUnlockControlCard(
                    unlockStore: store.unlockStore,
                    expanded: $unlockExpanded,
                    onDismissPanel: { showEnrollSheet = false }
                )
                .background(Color.black.opacity(0.72), in: RoundedRectangle(cornerRadius: 20, style: .continuous))
                .environment(\.colorScheme, .dark)
            }
            .padding(18)
            .frame(width: 440)
        }
    }

    private func startPreviewAnimations() {
        withAnimation(.easeInOut(duration: 1.8).repeatForever(autoreverses: true)) {
            patternTrace = 1.0
        }
        Task {
            let seq = [0, 4, 8, 2, 5]
            var i = 0
            while !Task.isCancelled {
                try? await Task.sleep(nanoseconds: 520_000_000)
                await MainActor.run {
                    activePinDot = seq[i % seq.count]
                    i += 1
                }
            }
        }
    }
}

// MARK: - Screen 5: OPPO Pencil 3 Magnetic Attach Experience

@available(macOS 26.0, *)
private struct OPDPencilStepView: View {
    @ObservedObject var probe: OPDOnboardingProbeStore
    let onPencilConnected: (Int) -> Void

    @State private var floatUp = false
    @State private var wavePulse = false
    @State private var previewSnapped = false

    private var penIcon: NSImage? {
        OPDOnboardingProbeStore.loadSuiteIcon(
            bundledName: "OPDPenBridge",
            appPaths: ["/Applications/OPDPenBridge.app"]
        )
    }

    private var isConnected: Bool {
        probe.pencilConnected || previewSnapped
    }

    var body: some View {
        VStack(spacing: 20) {
            VStack(spacing: 6) {
                Text("OPPO Pencil 3")
                    .font(.system(size: 26, weight: .bold, design: .rounded))
                    .opdStaggered(0)
                Text("轻贴平板侧边，即刻磁吸配对")
                    .font(.system(size: 14))
                    .foregroundStyle(.secondary)
                    .opdStaggered(1)
            }

            Button {
                if !probe.pencilBridgeRunning {
                    probe.launchPenBridgeIfNeeded()
                }
                withAnimation(OPDOnboardingTheme.bouncySpring) {
                    previewSnapped = true
                }
                onPencilConnected(probe.pencilBatteryPct)
            } label: {
                VStack(spacing: 16) {
                    ZStack {
                        // Concentric magnetic field waves
                        ForEach(0..<2, id: \.self) { idx in
                            Circle()
                                .stroke(
                                    (isConnected ? OPDOnboardingTheme.green : OPDOnboardingTheme.lavender)
                                        .opacity(wavePulse ? 0.0 : 0.48),
                                    lineWidth: 2
                                )
                                .frame(width: wavePulse ? 160 : 80, height: wavePulse ? 160 : 80)
                                .animation(
                                    .easeOut(duration: 2.2)
                                        .repeatForever(autoreverses: false)
                                        .delay(Double(idx) * 0.9),
                                    value: wavePulse
                                )
                        }

                        // Soft ambient icon halo
                        Circle()
                            .fill((isConnected ? OPDOnboardingTheme.green : OPDOnboardingTheme.indigo).opacity(0.28))
                            .frame(width: 82, height: 82)
                            .blur(radius: 18)

                        if let icon = penIcon {
                            Image(nsImage: icon)
                                .resizable()
                                .interpolation(.high)
                                .aspectRatio(contentMode: .fit)
                                .frame(width: 92, height: 92)
                                .shadow(color: OPDOnboardingTheme.indigo.opacity(0.46), radius: 18, y: 8)
                                .offset(y: isConnected ? -4 : (floatUp ? -6 : 4))
                        } else {
                            Image(systemName: "applepencil.gen2")
                                .font(.system(size: 42, weight: .medium))
                                .foregroundStyle(OPDOnboardingTheme.lavender)
                                .offset(y: isConnected ? -4 : (floatUp ? -6 : 4))
                        }
                    }
                    .frame(height: 124)

                    VStack(spacing: 4) {
                        Text(isConnected ? "OPPO Pencil 3 已就绪" : "等待磁吸靠近…")
                            .font(.system(size: 16, weight: .semibold))
                        Text(isConnected
                             ? (probe.pencilBatteryPct >= 0 ? "电量 \(probe.pencilBatteryPct)% · 双击笔身切换工具" : "顶部灵动岛将实时显示电量与充电环")
                             : "轻点可预览灵动岛配对效果")
                            .font(.system(size: 12))
                            .foregroundStyle(.secondary)
                    }
                }
                .padding(.vertical, 22)
                .padding(.horizontal, 28)
                .frame(maxWidth: 440)
                .background(Color.primary.opacity(0.06), in: RoundedRectangle(cornerRadius: 24, style: .continuous))
                .overlay(
                    RoundedRectangle(cornerRadius: 24, style: .continuous)
                        .stroke(isConnected ? OPDOnboardingTheme.green.opacity(0.65) : Color.primary.opacity(0.14),
                                lineWidth: 1.5)
                )
            }
            .buttonStyle(OPDTouchSpringButtonStyle())
            .opdStaggered(2)
        }
        .onAppear {
            probe.launchPenBridgeIfNeeded()
            withAnimation(.easeInOut(duration: 2.4).repeatForever(autoreverses: true)) {
                floatUp = true
            }
            wavePulse = true
        }
        .onChange(of: probe.pencilConnected) { _, connected in
            if connected {
                onPencilConnected(probe.pencilBatteryPct)
            }
        }
    }
}

// MARK: - Screen 6: Ready & Suite Constellation Finale

@available(macOS 26.0, *)
private struct OPDReadyStepView: View {
    @ObservedObject var probe: OPDOnboardingProbeStore
    let onStartMacOS: () -> Void
    let onLaunchOPDMark: () -> Void

    @State private var iconsPopped = false
    @State private var gentleFloat = false

    private struct SuiteTile: Identifiable {
        let id: String
        let title: String
        let symbol: String
        let image: NSImage?
    }

    private var tiles: [SuiteTile] {
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        return [
            SuiteTile(
                id: "touch",
                title: "控制中心",
                symbol: "slider.horizontal.3",
                image: OPDOnboardingProbeStore.loadSuiteIcon(
                    bundledName: "OPDTouchControl",
                    appPaths: ["/Applications/OPDTouchControl.app"],
                    fallbackBundleMain: true
                )
            ),
            SuiteTile(
                id: "ime",
                title: "OPD 拼音",
                symbol: "character.textbox",
                image: OPDOnboardingProbeStore.loadSuiteIcon(
                    bundledName: "OPDInputMethod",
                    appPaths: [
                        "/Library/Input Methods/OPDInputMethod.app",
                        "\(home)/Library/Input Methods/OPDInputMethod.app",
                    ]
                )
            ),
            SuiteTile(
                id: "pen",
                title: "主动笔",
                symbol: "pencil.tip",
                image: OPDOnboardingProbeStore.loadSuiteIcon(
                    bundledName: "OPDPenBridge",
                    appPaths: ["/Applications/OPDPenBridge.app"]
                )
            ),
            SuiteTile(
                id: "mark",
                title: "OPDMark",
                symbol: "gauge.with.dots.needle.67percent",
                image: OPDOnboardingProbeStore.loadSuiteIcon(
                    bundledName: "OPDMark",
                    appPaths: ["/Applications/OPDMark.app"]
                )
            ),
        ]
    }

    private var markIcon: NSImage? {
        OPDOnboardingProbeStore.loadSuiteIcon(
            bundledName: "OPDMark",
            appPaths: ["/Applications/OPDMark.app"]
        )
    }

    var body: some View {
        VStack(spacing: 22) {
            // 4-Icon Real Studio Liquid Glass Constellation with staggered spring pop-in
            HStack(spacing: 22) {
                ForEach(Array(tiles.enumerated()), id: \.element.id) { idx, tile in
                    VStack(spacing: 9) {
                        ZStack {
                            Circle()
                                .fill((tile.id == "mark" ? Color.orange : OPDOnboardingTheme.indigo).opacity(0.24))
                                .frame(width: 58, height: 58)
                                .blur(radius: 16)
                                .offset(y: 6)

                            if let img = tile.image {
                                Image(nsImage: img)
                                    .resizable()
                                    .interpolation(.high)
                                    .aspectRatio(contentMode: .fit)
                                    .frame(width: 74, height: 74)
                                    .shadow(color: .black.opacity(0.30), radius: 12, y: 6)
                            } else {
                                ZStack {
                                    RoundedRectangle(cornerRadius: 16, style: .continuous)
                                        .fill(OPDOnboardingTheme.brandGradient.opacity(0.88))
                                        .frame(width: 62, height: 62)
                                    Image(systemName: tile.symbol)
                                        .font(.system(size: 26, weight: .semibold))
                                        .foregroundStyle(.white)
                                }
                                .shadow(color: OPDOnboardingTheme.indigo.opacity(0.34), radius: 12, y: 6)
                            }
                        }
                        .offset(y: gentleFloat ? (idx.isMultiple(of: 2) ? -3.5 : 3.5) : (idx.isMultiple(of: 2) ? 3.5 : -3.5))

                        Text(tile.title)
                            .font(.system(size: 12, weight: .medium))
                            .foregroundStyle(.secondary)
                    }
                    .scaleEffect(iconsPopped ? 1.0 : 0.62)
                    .opacity(iconsPopped ? 1.0 : 0.0)
                    .animation(
                        OPDOnboardingTheme.bouncySpring.delay(Double(idx) * 0.07),
                        value: iconsPopped
                    )
                }
            }

            VStack(spacing: 6) {
                Text("一切就绪")
                    .font(.system(size: 28, weight: .bold, design: .rounded))
                    .opdStaggered(1)
                Text("随时可在顶部菜单栏找到 OPPO Pad 控制中心")
                    .font(.system(size: 14))
                    .foregroundStyle(.secondary)
                    .opdStaggered(2)
            }

            HStack(spacing: 12) {
                if probe.env.opdMarkInstalled {
                    Button(action: onLaunchOPDMark) {
                        HStack(spacing: 8) {
                            if let mImg = markIcon {
                                Image(nsImage: mImg)
                                    .resizable()
                                    .interpolation(.high)
                                    .aspectRatio(contentMode: .fit)
                                    .frame(width: 24, height: 24)
                            } else {
                                Image(systemName: "gauge.with.dots.needle.67percent")
                            }
                            Text("测测性能")
                        }
                        .font(.system(size: 14, weight: .semibold))
                        .padding(.horizontal, 20)
                        .frame(height: 44)
                        .background(Color.primary.opacity(0.10), in: Capsule())
                        .overlay(Capsule().stroke(Color.primary.opacity(0.18), lineWidth: 1))
                    }
                    .buttonStyle(OPDTouchSpringButtonStyle())
                }

                Button(action: onStartMacOS) {
                    Text("开始使用")
                        .font(.system(size: 14.5, weight: .semibold))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 30)
                        .frame(height: 44)
                        .background(OPDOnboardingTheme.brandGradient, in: Capsule())
                        .shadow(color: OPDOnboardingTheme.indigo.opacity(0.42), radius: 14, y: 5)
                }
                .buttonStyle(OPDTouchSpringButtonStyle())
            }
            .opdStaggered(3)

            // Quiet unobtrusive notice ONLY if external firmware is genuinely missing
            if probe.hasCompletedInitialProbe && probe.env.hasMissingFirmware {
                Label("提示：放入外置固件后即可解锁硬件视频解码与自动旋屏", systemImage: "info.circle")
                    .font(.system(size: 11.5))
                    .foregroundStyle(.secondary)
                    .padding(.top, 4)
            }
        }
        .onAppear {
            iconsPopped = true
            withAnimation(.easeInOut(duration: 3.0).repeatForever(autoreverses: true)) {
                gentleFloat = true
            }
        }
    }
}

// MARK: - Subtle Animated Menu Bar Spatial Beacon

@available(macOS 26.0, *)
private struct OPDMenuBarBeaconPill: View {
    @State private var bounce = false

    var body: some View {
        HStack(spacing: 5) {
            Text("控制中心在这里")
                .font(.system(size: 11, weight: .semibold))
            Image(systemName: "arrow.up.right")
                .font(.system(size: 10.5, weight: .bold))
                .offset(x: bounce ? 2 : -1, y: bounce ? -2 : 1)
        }
        .foregroundStyle(OPDOnboardingTheme.lavender)
        .padding(.horizontal, 10)
        .padding(.vertical, 5)
        .background(OPDOnboardingTheme.indigo.opacity(0.22), in: Capsule())
        .overlay(Capsule().stroke(OPDOnboardingTheme.lavender.opacity(0.5), lineWidth: 0.8))
        .onAppear {
            withAnimation(.easeInOut(duration: 1.1).repeatForever(autoreverses: true)) {
                bounce = true
            }
        }
    }
}
