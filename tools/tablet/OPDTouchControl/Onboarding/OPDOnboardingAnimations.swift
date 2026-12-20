// SPDX-License-Identifier: BSD-2-Clause-Patent
// 144Hz Liquid Glass vector shapes, directional page transitions, tactile button physics,
// and ambient aurora backdrop for OPDxxx Suite Onboarding.
// STRICT VISUAL RULE: Zero Emoji — 100% native macOS SF Symbols & custom vector Shapes.

import SwiftUI

// MARK: - Brand Palette (Aligned with Lavender-Indigo Liquid Glass OPD Suite Icons)

@available(macOS 26.0, *)
enum OPDOnboardingTheme {
    static let lavender = Color(red: 0.77, green: 0.67, blue: 0.96)
    static let indigo = Color(red: 0.36, green: 0.39, blue: 0.94)
    static let cobalt = Color(red: 0.24, green: 0.28, blue: 0.74)
    static let sky = Color(red: 0.22, green: 0.56, blue: 1.0)
    static let green = Color(red: 0.19, green: 0.82, blue: 0.35)

    static let brandGradient = LinearGradient(
        colors: [Color(red: 0.56, green: 0.51, blue: 0.97), indigo],
        startPoint: .topLeading,
        endPoint: .bottomTrailing
    )

    static func helloGradient(for scheme: ColorScheme) -> LinearGradient {
        if scheme == .dark {
            return LinearGradient(
                colors: [Color(red: 0.89, green: 0.83, blue: 1.0), .white, Color(red: 0.67, green: 0.72, blue: 1.0)],
                startPoint: .leading,
                endPoint: .trailing
            )
        } else {
            return LinearGradient(
                colors: [Color(red: 0.44, green: 0.38, blue: 0.91), cobalt, indigo],
                startPoint: .leading,
                endPoint: .trailing
            )
        }
    }

    static let pageSpring = Animation.spring(response: 0.46, dampingFraction: 0.86)
    static let snappySpring = Animation.spring(response: 0.34, dampingFraction: 0.78)
    static let bouncySpring = Animation.spring(response: 0.42, dampingFraction: 0.66)
}

// MARK: - Directional Depth Page Transition

@available(macOS 26.0, *)
extension AnyTransition {
    static func opdOnboardingSlide(direction: Int) -> AnyTransition {
        let enterX: CGFloat = direction >= 0 ? 44 : -44
        let exitX: CGFloat = direction >= 0 ? -34 : 34
        return .asymmetric(
            insertion: .offset(x: enterX)
                .combined(with: .scale(scale: 0.975))
                .combined(with: .opacity),
            removal: .offset(x: exitX)
                .combined(with: .scale(scale: 0.985))
                .combined(with: .opacity)
        )
    }
}

// MARK: - Tactile Spring Press Style (Touch-First Ergonomics)

@available(macOS 26.0, *)
struct OPDTouchSpringButtonStyle: ButtonStyle {
    var pressedScale: CGFloat = 0.95

    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .scaleEffect(configuration.isPressed ? pressedScale : 1.0)
            .opacity(configuration.isPressed ? 0.90 : 1.0)
            .animation(.spring(response: 0.22, dampingFraction: 0.72), value: configuration.isPressed)
    }
}

// MARK: - Staggered Content Reveal Modifier

@available(macOS 26.0, *)
struct OPDStaggeredModifier: ViewModifier {
    let index: Int
    @State private var appeared = false

    func body(content: Content) -> some View {
        content
            .opacity(appeared ? 1.0 : 0.0)
            .offset(y: appeared ? 0 : 12)
            .onAppear {
                withAnimation(.spring(response: 0.48, dampingFraction: 0.84).delay(Double(index) * 0.06)) {
                    appeared = true
                }
            }
    }
}

@available(macOS 26.0, *)
extension View {
    func opdStaggered(_ index: Int) -> some View {
        modifier(OPDStaggeredModifier(index: index))
    }
}

// MARK: - Ambient Step-Aware Liquid Glass Aurora Backdrop (GPU Composited, Zero Idle Timer)

@available(macOS 26.0, *)
struct OPDOnboardingAuroraBackdrop: View {
    let step: OPDOnboardingStep
    @Environment(\.colorScheme) private var scheme
    @State private var breathe = false

    private var orbOffsetA: CGSize {
        switch step {
        case .hello:    return CGSize(width: -150, height: -95)
        case .touch:    return CGSize(width: -110, height: -70)
        case .keyboard: return CGSize(width: -165, height: -40)
        case .display:  return CGSize(width: -90, height: -110)
        case .usb:      return CGSize(width: -120, height: -60)
        case .unlock:   return CGSize(width: -140, height: -80)
        case .pencil:   return CGSize(width: -80, height: -100)
        case .ready:    return CGSize(width: -130, height: -90)
        }
    }

    private var orbOffsetB: CGSize {
        switch step {
        case .hello:    return CGSize(width: 155, height: -75)
        case .touch:    return CGSize(width: 145, height: 60)
        case .keyboard: return CGSize(width: 120, height: -85)
        case .display:  return CGSize(width: 150, height: 45)
        case .usb:      return CGSize(width: 130, height: -55)
        case .unlock:   return CGSize(width: 135, height: 70)
        case .pencil:   return CGSize(width: 165, height: -30)
        case .ready:    return CGSize(width: 140, height: -60)
        }
    }

    var body: some View {
        ZStack {
            (scheme == .dark
                ? Color(red: 0.08, green: 0.09, blue: 0.16)
                : Color(red: 0.94, green: 0.95, blue: 0.99))

            Circle()
                .fill(OPDOnboardingTheme.lavender.opacity(scheme == .dark ? 0.34 : 0.45))
                .frame(width: 340, height: 340)
                .blur(radius: 76)
                .offset(
                    x: orbOffsetA.width + (breathe ? 14 : -14),
                    y: orbOffsetA.height + (breathe ? -10 : 10)
                )

            Circle()
                .fill(OPDOnboardingTheme.indigo.opacity(scheme == .dark ? 0.38 : 0.34))
                .frame(width: 360, height: 360)
                .blur(radius: 84)
                .offset(
                    x: orbOffsetB.width + (breathe ? -16 : 16),
                    y: orbOffsetB.height + (breathe ? 12 : -12)
                )

            Circle()
                .fill(OPDOnboardingTheme.sky.opacity(scheme == .dark ? 0.24 : 0.28))
                .frame(width: 300, height: 300)
                .blur(radius: 78)
                .offset(
                    x: breathe ? 22 : -22,
                    y: 155 + (breathe ? -8 : 8)
                )
        }
        .animation(.easeInOut(duration: 0.85), value: step)
        .onAppear {
            withAnimation(.easeInOut(duration: 5.5).repeatForever(autoreverses: true)) {
                breathe = true
            }
        }
        .allowsHitTesting(false)
    }
}

// MARK: - Iconic Single-Flow Cursive "hello" Vector Shape

struct OPDHelloCursiveShape: Shape {
    func path(in rect: CGRect) -> Path {
        // Native design coordinate space: 360 x 120
        let sx = rect.width / 360.0
        let sy = rect.height / 120.0
        func pt(_ x: CGFloat, _ y: CGFloat) -> CGPoint {
            CGPoint(x: rect.minX + x * sx, y: rect.minY + y * sy)
        }

        var p = Path()
        p.move(to: pt(24, 88))
        p.addCurve(to: pt(64, 20),  control1: pt(42, 74),  control2: pt(62, 34))
        p.addCurve(to: pt(51, 24),  control1: pt(65, 11),  control2: pt(56, 12))
        p.addCurve(to: pt(32, 94),  control1: pt(43, 44),  control2: pt(34, 78))
        p.addCurve(to: pt(63, 54),  control1: pt(35, 76),  control2: pt(49, 54))
        p.addCurve(to: pt(70, 82),  control1: pt(73, 54),  control2: pt(73, 68))
        p.addCurve(to: pt(88, 86),  control1: pt(68, 92),  control2: pt(76, 95))
        p.addCurve(to: pt(124, 56), control1: pt(103, 74), control2: pt(121, 66))
        p.addCurve(to: pt(104, 56), control1: pt(126, 48), control2: pt(114, 46))
        p.addCurve(to: pt(110, 91), control1: pt(93, 67),  control2: pt(94, 87))
        p.addCurve(to: pt(155, 56), control1: pt(124, 94), control2: pt(141, 78))
        p.addCurve(to: pt(175, 14), control1: pt(168, 36), control2: pt(177, 20))
        p.addCurve(to: pt(155, 38), control1: pt(172, 9),  control2: pt(162, 18))
        p.addCurve(to: pt(156, 91), control1: pt(146, 62), control2: pt(144, 86))
        p.addCurve(to: pt(206, 50), control1: pt(169, 96), control2: pt(189, 76))
        p.addCurve(to: pt(223, 14), control1: pt(218, 31), control2: pt(226, 19))
        p.addCurve(to: pt(202, 40), control1: pt(219, 9),  control2: pt(209, 20))
        p.addCurve(to: pt(206, 91), control1: pt(194, 64), control2: pt(193, 86))
        p.addCurve(to: pt(248, 64), control1: pt(219, 96), control2: pt(236, 80))
        p.addCurve(to: pt(286, 58), control1: pt(258, 51), control2: pt(276, 47))
        p.addCurve(to: pt(273, 92), control1: pt(296, 69), control2: pt(290, 89))
        p.addCurve(to: pt(250, 66), control1: pt(257, 95), control2: pt(246, 81))
        p.addCurve(to: pt(287, 58), control1: pt(254, 51), control2: pt(272, 48))
        p.addCurve(to: pt(330, 56), control1: pt(298, 65), control2: pt(313, 64))
        return p
    }
}

// MARK: - Animated Pattern Preview Stroke (for Screen 4 Unlock Tile)

struct OPDPatternPreviewPath: Shape {
    func path(in rect: CGRect) -> Path {
        let dx = rect.width / 3.0
        let dy = rect.height / 3.0
        func dot(_ col: Int, _ row: Int) -> CGPoint {
            CGPoint(x: rect.minX + dx * (CGFloat(col) + 0.5),
                    y: rect.minY + dy * (CGFloat(row) + 0.5))
        }
        var p = Path()
        p.move(to: dot(0, 0))
        p.addLine(to: dot(1, 0))
        p.addLine(to: dot(2, 1))
        p.addLine(to: dot(1, 2))
        return p
    }
}

// MARK: - Interactive Touch Ripple Model

struct OPDTouchRipple: Identifiable {
    let id = UUID()
    let point: CGPoint
}

@available(macOS 26.0, *)
struct OPDExpandingRippleView: View {
    let point: CGPoint
    let color: Color
    @State private var expanded = false

    var body: some View {
        ZStack {
            Circle()
                .stroke(color.opacity(expanded ? 0 : 0.75), lineWidth: expanded ? 1.0 : 3.0)
                .frame(width: expanded ? 110 : 18, height: expanded ? 110 : 18)
            Circle()
                .fill(color.opacity(expanded ? 0 : 0.28))
                .frame(width: expanded ? 64 : 14, height: expanded ? 64 : 14)
        }
        .position(point)
        .onAppear {
            withAnimation(.easeOut(duration: 0.65)) {
                expanded = true
            }
        }
        .allowsHitTesting(false)
    }
}

// MARK: - Expanding Celebratory Shockwave Ring

@available(macOS 26.0, *)
struct OPDShockwaveRing: View {
    let trigger: Int
    let color: Color
    @State private var animating = false

    var body: some View {
        Circle()
            .stroke(color.opacity(animating ? 0.0 : 0.65), lineWidth: animating ? 1.0 : 4.0)
            .scaleEffect(animating ? 2.6 : 0.45)
            .opacity(trigger > 0 ? 1 : 0)
            .onChange(of: trigger) { _, _ in
                animating = false
                withAnimation(.easeOut(duration: 0.72)) {
                    animating = true
                }
            }
            .allowsHitTesting(false)
    }
}

// MARK: - Mini Fluid Cloud Pill (Animated Drop-Down Preview for Pencil & Welcome)

@available(macOS 26.0, *)
struct OPDMiniFluidCloudPill: View {
    let title: String
    let subtitle: String
    let ringProgress: Double?
    let symbol: String

    var body: some View {
        HStack(spacing: 10) {
            ZStack {
                if let progress = ringProgress {
                    Circle()
                        .stroke(Color.white.opacity(0.2), lineWidth: 2.6)
                        .frame(width: 28, height: 28)
                    Circle()
                        .trim(from: 0, to: min(max(progress, 0), 1))
                        .stroke(OPDOnboardingTheme.green, style: StrokeStyle(lineWidth: 2.6, lineCap: .round))
                        .rotationEffect(.degrees(-90))
                        .frame(width: 28, height: 28)
                    Text("\(Int(progress * 100))")
                        .font(.system(size: 9.5, weight: .bold, design: .rounded))
                        .foregroundStyle(OPDOnboardingTheme.green)
                } else {
                    Circle()
                        .fill(Color.white.opacity(0.16))
                        .frame(width: 28, height: 28)
                    Image(systemName: symbol)
                        .font(.system(size: 13, weight: .semibold))
                        .foregroundStyle(.white)
                }
            }

            VStack(alignment: .leading, spacing: 1) {
                Text(title)
                    .font(.system(size: 12.5, weight: .semibold))
                    .foregroundStyle(.white)
                Text(subtitle)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(.white.opacity(0.76))
            }
        }
        .padding(.leading, 9)
        .padding(.trailing, 15)
        .padding(.vertical, 7)
        .background(Color.black.opacity(0.74), in: Capsule())
        .overlay(Capsule().stroke(Color.white.opacity(0.24), lineWidth: 0.8))
        .shadow(color: .black.opacity(0.32), radius: 14, y: 6)
    }
}

// MARK: - Layered Liquid Glass Touch / Trackpad Medallion (Screen 1)

@available(macOS 26.0, *)
struct OPDTouchModeMedallion: View {
    let isTrackpad: Bool
    @State private var pulse = false

    var body: some View {
        ZStack {
            // Soft outer aura
            Circle()
                .fill((isTrackpad ? OPDOnboardingTheme.indigo : OPDOnboardingTheme.lavender).opacity(0.38))
                .frame(width: 82, height: 82)
                .blur(radius: 18)

            // Layered frosted glass squircle
            RoundedRectangle(cornerRadius: 22, style: .continuous)
                .fill(LinearGradient(
                    colors: isTrackpad
                        ? [Color(red: 0.56, green: 0.51, blue: 0.98), Color(red: 0.28, green: 0.33, blue: 0.86)]
                        : [Color(red: 0.72, green: 0.62, blue: 0.98), Color(red: 0.36, green: 0.40, blue: 0.94)],
                    startPoint: .topLeading,
                    endPoint: .bottomTrailing
                ))
                .overlay(
                    RoundedRectangle(cornerRadius: 22, style: .continuous)
                        .fill(LinearGradient(
                            colors: [Color.white.opacity(0.38), Color.clear, Color.black.opacity(0.14)],
                            startPoint: .topLeading,
                            endPoint: .bottomTrailing
                        ))
                )
                .overlay(
                    RoundedRectangle(cornerRadius: 22, style: .continuous)
                        .stroke(LinearGradient(
                            colors: [Color.white.opacity(0.68), Color.white.opacity(0.14)],
                            startPoint: .topLeading,
                            endPoint: .bottomTrailing
                        ), lineWidth: 1.2)
                )
                .frame(width: 74, height: 74)
                .shadow(color: OPDOnboardingTheme.indigo.opacity(0.45), radius: 16, y: 7)

            if isTrackpad {
                // Miniature frosted trackpad surface + 3-finger dots + crisp pointer
                VStack(spacing: 4) {
                    ZStack(alignment: .bottomTrailing) {
                        RoundedRectangle(cornerRadius: 9, style: .continuous)
                            .fill(Color.white.opacity(0.18))
                            .overlay(
                                RoundedRectangle(cornerRadius: 9, style: .continuous)
                                    .stroke(Color.white.opacity(0.48), lineWidth: 0.9)
                            )
                            .frame(width: 44, height: 32)
                            .overlay(
                                HStack(spacing: 5) {
                                    ForEach(0..<3, id: \.self) { _ in
                                        Circle()
                                            .fill(Color.white.opacity(0.92))
                                            .frame(width: 5.5, height: 5.5)
                                    }
                                }
                                .offset(y: pulse ? -2.5 : 2.5)
                            )

                        Image(systemName: "cursorarrow.click.2")
                            .font(.system(size: 16, weight: .semibold))
                            .foregroundStyle(.white)
                            .shadow(color: .black.opacity(0.35), radius: 3, y: 1)
                            .offset(x: 6, y: 6)
                    }
                }
                .transition(.scale(scale: 0.78).combined(with: .opacity))
            } else {
                // Concentric direct-touch halo + luminous tap emblem
                ZStack {
                    Circle()
                        .stroke(Color.white.opacity(pulse ? 0.14 : 0.45), lineWidth: 1.4)
                        .frame(width: pulse ? 50 : 34, height: pulse ? 50 : 34)
                    Circle()
                        .fill(Color.white.opacity(0.22))
                        .frame(width: 28, height: 28)
                    Image(systemName: "hand.tap.fill")
                        .font(.system(size: 28, weight: .medium))
                        .foregroundStyle(.white)
                        .shadow(color: .black.opacity(0.22), radius: 4, y: 2)
                }
                .transition(.scale(scale: 0.78).combined(with: .opacity))
            }
        }
        .animation(OPDOnboardingTheme.snappySpring, value: isTrackpad)
        .onAppear {
            withAnimation(.easeInOut(duration: 1.8).repeatForever(autoreverses: true)) {
                pulse = true
            }
        }
    }
}

// MARK: - Miniature Liquid Glass Keyboard Preview (Screen 2)

@available(macOS 26.0, *)
struct OPDMiniKeyboardPreview: View {
    let isFloating: Bool
    let highlighted: Bool

    var body: some View {
        let keyFill = highlighted ? Color.white.opacity(0.34) : Color.primary.opacity(0.18)
        let shellFill = highlighted
            ? AnyShapeStyle(OPDOnboardingTheme.brandGradient.opacity(0.88))
            : AnyShapeStyle(Color.primary.opacity(0.16))

        VStack(spacing: 3) {
            // Top candidate bar
            HStack(spacing: 3) {
                Capsule().fill(Color.white.opacity(highlighted ? 0.55 : 0.28)).frame(width: isFloating ? 16 : 26, height: 3)
                Capsule().fill(Color.white.opacity(highlighted ? 0.35 : 0.18)).frame(width: isFloating ? 12 : 20, height: 3)
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 4)

            // Keycap rows
            ForEach(0..<2, id: \.self) { _ in
                HStack(spacing: 2.5) {
                    ForEach(0..<(isFloating ? 6 : 9), id: \.self) { _ in
                        RoundedRectangle(cornerRadius: 2, style: .continuous)
                            .fill(keyFill)
                            .frame(height: 5.5)
                    }
                }
            }

            // Bottom row with spacebar
            HStack(spacing: 2.5) {
                RoundedRectangle(cornerRadius: 2, style: .continuous)
                    .fill(keyFill)
                    .frame(width: isFloating ? 12 : 18, height: 5.5)
                RoundedRectangle(cornerRadius: 2.5, style: .continuous)
                    .fill(Color.white.opacity(highlighted ? 0.58 : 0.28))
                    .frame(height: 5.5)
                RoundedRectangle(cornerRadius: 2, style: .continuous)
                    .fill(keyFill)
                    .frame(width: isFloating ? 12 : 18, height: 5.5)
            }
        }
        .padding(.horizontal, 5)
        .padding(.vertical, 4.5)
        .frame(width: isFloating ? 76 : nil)
        .background(shellFill, in: RoundedRectangle(cornerRadius: isFloating ? 8 : 6, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: isFloating ? 8 : 6, style: .continuous)
                .stroke(Color.white.opacity(highlighted ? 0.45 : 0.16), lineWidth: 0.7)
        )
        .shadow(color: highlighted ? OPDOnboardingTheme.indigo.opacity(0.32) : .clear, radius: 6, y: 2)
    }
}
