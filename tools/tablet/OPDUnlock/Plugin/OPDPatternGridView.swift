// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDPatternGridView — 3x3 Liquid Glass Pattern Lock View for OPPO Pad Mini (OPD2515).
// Matches OPDUnlockCore.h exact 8 collinear midpoint auto-insertions, 120 Hz Canvas trail,
// >= 60 pt hit circles, privacy (hide trail) option, and instant lift-to-verify.

import SwiftUI

struct OPDPatternGridView: View {
    let gridSize: CGFloat
    let hideTrail: Bool
    let isDisabled: Bool
    let isError: Bool
    let onComplete: ([Int]) -> Void

    @State private var selectedNodes: [Int] = []
    @State private var currentPoint: CGPoint? = nil
    @State private var isDragging: Bool = false

    private var cellSpacing: CGFloat { gridSize / 3.0 }
    private var hitRadius: CGFloat { max(30.0, cellSpacing * 0.36) }
    private var nodeDiameter: CGFloat { max(56.0, cellSpacing * 0.56) }

    private func center(for node: Int) -> CGPoint {
        let row = node / 3
        let col = node % 3
        return CGPoint(
            x: cellSpacing * (CGFloat(col) + 0.5),
            y: cellSpacing * (CGFloat(row) + 0.5)
        )
    }

    // Exact match to opd_unlock::patternMidpoint() in OPDUnlockCore.h
    private func midpoint(between a: Int, and b: Int) -> Int? {
        if a == b || a < 0 || a > 8 || b < 0 || b > 8 { return nil }
        let ar = a / 3, ac = a % 3
        let br = b / 3, bc = b % 3
        let dr = ar - br, dc = ac - bc
        if (dr == 0 && abs(dc) == 2) || (dc == 0 && abs(dr) == 2) || (abs(dr) == 2 && abs(dc) == 2) {
            return ((ar + br) / 2) * 3 + ((ac + bc) / 2)
        }
        return nil
    }

    private func hitTest(_ pt: CGPoint) -> Int? {
        for i in 0..<9 {
            let c = center(for: i)
            let dx = pt.x - c.x
            let dy = pt.y - c.y
            if dx * dx + dy * dy <= hitRadius * hitRadius {
                return i
            }
        }
        return nil
    }

    private func appendNode(_ node: Int) {
        if selectedNodes.contains(node) { return }
        if let prev = selectedNodes.last,
           let mid = midpoint(between: prev, and: node),
           !selectedNodes.contains(mid) {
            selectedNodes.append(mid)
        }
        selectedNodes.append(node)
    }

    var body: some View {
        ZStack {
            // 120 Hz smooth trail line
            Canvas { ctx, _ in
                guard !hideTrail, !selectedNodes.isEmpty else { return }
                var path = Path()
                path.move(to: center(for: selectedNodes[0]))
                for idx in selectedNodes.dropFirst() {
                    path.addLine(to: center(for: idx))
                }
                if isDragging, let pt = currentPoint {
                    path.addLine(to: pt)
                }
                let strokeColor: Color = isError
                    ? Color.red.opacity(0.85)
                    : Color.white.opacity(0.88)
                ctx.stroke(
                    path,
                    with: .color(strokeColor),
                    style: StrokeStyle(lineWidth: 5.0, lineCap: .round, lineJoin: .round)
                )
            }
            .allowsHitTesting(false)

            // 9 Liquid Glass nodes
            ForEach(0..<9, id: \.self) { idx in
                let active = !hideTrail && selectedNodes.contains(idx)
                let pos = center(for: idx)
                ZStack {
                    Circle()
                        .fill(
                            active
                                ? (isError ? Color.red.opacity(0.32) : Color.white.opacity(0.24))
                                : Color.clear
                        )
                        .frame(width: nodeDiameter, height: nodeDiameter)
                        .glassEffect(.clear.tint(.black.opacity(0.18)), in: Circle())
                        .overlay(
                            Circle()
                                .strokeBorder(
                                    active
                                        ? (isError ? Color.red.opacity(0.95) : Color.white.opacity(0.92))
                                        : Color.white.opacity(0.22),
                                    lineWidth: active ? 2.5 : 1.0
                                )
                        )

                    Circle()
                        .fill(
                            active
                                ? (isError ? Color.red : Color.white)
                                : Color.white.opacity(0.72)
                        )
                        .frame(width: active ? 16 : 11, height: active ? 16 : 11)
                        .shadow(color: .black.opacity(0.45), radius: 2, y: 1)
                }
                .scaleEffect(active ? 1.08 : 1.0)
                .animation(.spring(response: 0.14, dampingFraction: 0.72), value: active)
                .position(pos)
                .allowsHitTesting(false)
            }
        }
        .frame(width: gridSize, height: gridSize)
        .contentShape(Rectangle())
        .gesture(
            DragGesture(minimumDistance: 0, coordinateSpace: .local)
                .onChanged { val in
                    guard !isDisabled else { return }
                    isDragging = true
                    currentPoint = val.location
                    if let hit = hitTest(val.location) {
                        appendNode(hit)
                    }
                }
                .onEnded { _ in
                    guard !isDisabled else {
                        isDragging = false
                        currentPoint = nil
                        selectedNodes.removeAll()
                        return
                    }
                    isDragging = false
                    currentPoint = nil
                    let captured = selectedNodes
                    selectedNodes.removeAll()
                    if !captured.isEmpty {
                        onComplete(captured)
                    }
                }
        )
    }
}
