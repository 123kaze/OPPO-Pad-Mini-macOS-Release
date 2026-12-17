// SPDX-License-Identifier: BSD-2-Clause-Patent
import AppKit
import SwiftUI

struct OPDProbeGlassView: View {
    let onAllow: () -> Void
    @State private var tapped = false

    var body: some View {
        VStack(spacing: 16) {
            Image(systemName: "lock.open.fill")
                .font(.system(size: 30, weight: .semibold))
                .foregroundStyle(.white)

            Text("OPD U1.3 探针")
                .font(.system(size: 18, weight: .semibold))
                .foregroundStyle(.white)

            Button(action: {
                tapped = true
                onAllow()
            }) {
                VStack(spacing: 4) {
                    Image(systemName: "checkmark")
                        .font(.system(size: 26, weight: .bold))
                    Text(tapped ? "已放行" : "轻点放行")
                        .font(.system(size: 12, weight: .medium))
                }
                .foregroundStyle(.white)
                .frame(width: 84, height: 84)
                .contentShape(Circle())
                .glassEffect(.clear.tint(.black.opacity(0.18)).interactive(), in: Circle())
            }
            .buttonStyle(.plain)
        }
        .padding(24)
        .frame(width: 320, height: 220)
        .glassEffect(.clear.tint(.black.opacity(0.18)), in: RoundedRectangle(cornerRadius: 28, style: .continuous))
    }
}

@_cdecl("OPDCreateProbeSwiftUIView")
public func OPDCreateProbeSwiftUIView(_ onAllow: @escaping @convention(block) () -> Void) -> Unmanaged<NSView> {
    let hv = NSHostingView(rootView: OPDProbeGlassView(onAllow: onAllow))
    hv.appearance = NSAppearance(named: .darkAqua)
    hv.frame = NSRect(x: 0, y: 0, width: 320, height: 220)
    return Unmanaged.passRetained(hv)
}
