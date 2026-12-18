// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent Dynamic Morphing Top Bar & Expanded Candidate Grid for OPD2515 Virtual Keyboard.
//
// Strictly decoupled from OPDMultiTouchKeyView's static Retina keyplane bitmap cache:
// candidate updates redraw ONLY this 44 pt strip (0 keyplane rebuilds!).
//
// Modes:
//   1. Composing Mode (Chinese IME / Rime active):
//        [ preedit pill (tap to commit raw) ] | [ horizontally scrollable candidates, min >= 44pt ] | [ chevron.down ]
//   2. Context-Pruned Idle/Typing Mode:
//        3-6 high-frequency items tailored to Normal / URL / Email / Search / Terminal / Password.

import AppKit
import QuartzCore

@MainActor
protocol OPDTopBarDelegate: AnyObject {
    func topBarDidTriggerAction(_ action: OPDTopBarAction, anchorRectInScreen: NSRect)
    func topBarDidSelectCandidate(index: Int, generation: UInt64)
    func topBarDidTapPreeditRaw()
    func topBarDidToggleCandidateGrid()
    func topBarDidRequestMoreCandidates()
}

@MainActor
private final class OPDTopBarDirectTouchGR: NSGestureRecognizer {
    var onDown: ((NSPoint) -> Void)?
    var onMove: ((NSPoint) -> Void)?
    var onUp: ((NSPoint, Bool) -> Void)?

    override init(target: Any?, action: Selector?) {
        super.init(target: target, action: action)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func touchesBegan(with event: NSEvent) {
        guard let v = view, let t = event.touches(matching: .began, in: v).first else { return }
        onDown?(t.location(in: v))
        if state == .possible { state = .began }
    }

    override func touchesMoved(with event: NSEvent) {
        guard let v = view, let t = event.touches(matching: .moved, in: v).first else { return }
        onMove?(t.location(in: v))
        if state == .began || state == .changed { state = .changed }
    }

    override func touchesEnded(with event: NSEvent) {
        guard let v = view, let t = event.touches(matching: .ended, in: v).first else {
            onUp?(.zero, true)
            state = .ended
            return
        }
        onUp?(t.location(in: v), false)
        state = .ended
    }

    override func touchesCancelled(with event: NSEvent) {
        onUp?(.zero, true)
        state = .cancelled
    }
}

@MainActor
final class OPDTopBarView: NSView {
    weak var delegate: OPDTopBarDelegate?

    var isDarkAppearance: Bool = true { didSet { if oldValue != isDarkAppearance { needsDisplay = true } } }
    var isFloating: Bool = false { didSet { if oldValue != isFloating { rebuildItems() } } }
    var isChineseActive: Bool = false { didSet { if oldValue != isChineseActive { rebuildItems() } } }
    var contextKind: OPDInputContextKind = .normal { didSet { if oldValue != contextKind { rebuildItems() } } }
    var isGridExpanded: Bool = false { didSet { if oldValue != isGridExpanded { needsDisplay = true } } }
    var highlightUndo: Bool = false { didSet { if oldValue != highlightUndo { rebuildItems() } } }
    var quickTypeCandidates: [String] = [] { didSet { if oldValue != quickTypeCandidates { rebuildItems() } } }

    var candidateState: OPDCandidateSnapshot = .empty {
        didSet {
            guard oldValue != candidateState else { return }
            let changedList = oldValue.candidates != candidateState.candidates || oldValue.isComposing != candidateState.isComposing
            if changedList {
                lastCandidateRefreshTime = CACurrentMediaTime()
            }
            if !candidateState.isComposing || candidateState.page == 0 {
                scrollOffsetX = 0
            }
            layoutComposingStrip()
            needsDisplay = true
        }
    }

    private struct LaidOutItem {
        let item: OPDTopBarItem
        let frame: NSRect
    }
    private struct LaidOutCandidate {
        let index: Int
        let text: String
        let frame: NSRect // in unscrolled content coords inside candidateClipRect
    }

    private var laidOutItems: [LaidOutItem] = []
    private var preeditRect: NSRect = .zero
    private var expandRect: NSRect = .zero
    private var candidateClipRect: NSRect = .zero
    private var laidOutCandidates: [LaidOutCandidate] = []
    private var candidateContentWidth: CGFloat = 0
    private var scrollOffsetX: CGFloat = 0

    func debugItemSnapshots() -> [(id: String, label: String, frame: NSRect)] {
        laidOutItems.map { ($0.item.id, $0.item.label, $0.frame) }
    }

    func debugCandidateSnapshots() -> [(index: Int, text: String, frame: NSRect)] {
        laidOutCandidates.map { c in
            let r = NSRect(x: candidateClipRect.minX + c.frame.minX - scrollOffsetX,
                           y: c.frame.minY,
                           width: c.frame.width,
                           height: c.frame.height)
            return (c.index, c.text, r)
        }
    }

    private var pressedID: String?
    private var pressedCandidateIdx: Int?
    private var pressedPreedit: Bool = false
    private var pressedExpand: Bool = false
    private var isDraggingCandidates: Bool = false
    private var dragStartPt: NSPoint = .zero
    private var dragLastX: CGFloat = 0
    private var lastDirectTouchTime: CFTimeInterval = 0
    private var lastCandidateRefreshTime: CFTimeInterval = 0

    override var isFlipped: Bool { true }
    override var isOpaque: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override var acceptsFirstResponder: Bool { false }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.backgroundColor = NSColor.clear.cgColor
        allowedTouchTypes = [.direct]

        let gr = OPDTopBarDirectTouchGR()
        gr.onDown = { [weak self] pt in
            self?.lastDirectTouchTime = CACurrentMediaTime()
            self?.handlePointerDown(at: pt)
        }
        gr.onMove = { [weak self] pt in
            self?.lastDirectTouchTime = CACurrentMediaTime()
            self?.handlePointerMove(to: pt)
        }
        gr.onUp = { [weak self] pt, cancelled in
            self?.lastDirectTouchTime = CACurrentMediaTime()
            self?.handlePointerUp(at: pt, cancelled: cancelled)
        }
        addGestureRecognizer(gr)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        rebuildItems()
        layoutComposingStrip()
    }

    func rebuildItems() {
        let specs = OPDKeyboardLayoutBuilder.topBarItems(
            context: contextKind,
            isChinese: isChineseActive,
            quickTypeCandidates: quickTypeCandidates,
            compact: isFloating,
            highlightUndo: highlightUndo
        )
        let padX: CGFloat = isFloating ? 7 : 10
        let gap: CGFloat = isFloating ? 4 : 6
        let h = max(24, bounds.height - 6)
        let y = (bounds.height - h) * 0.5
        let availW = max(0, bounds.width - padX * 2 - gap * CGFloat(max(0, specs.count - 1)))

        let fixedSum = specs.filter { !$0.isFlexible }.reduce(CGFloat(0)) { $0 + $1.minWidth }
        let flexCount = specs.filter { $0.isFlexible }.count
        let scale = (fixedSum > availW && fixedSum > 0) ? (availW / fixedSum) : 1.0
        let leftover = max(0, availW - fixedSum * scale)
        let flexW = flexCount > 0 ? (leftover / CGFloat(flexCount)) : 0

        laidOutItems.removeAll(keepingCapacity: true)
        var x = padX
        for sp in specs {
            let w = sp.isFlexible ? max(sp.minWidth, flexW) : (sp.minWidth * scale)
            if sp.action != .spacer {
                laidOutItems.append(LaidOutItem(item: sp, frame: NSRect(x: round(x), y: round(y), width: round(w), height: round(h))))
            }
            x += w + gap
        }
        needsDisplay = true
    }

    private func layoutComposingStrip() {
        guard candidateState.isComposing, bounds.width > 40 else {
            preeditRect = .zero
            expandRect = .zero
            candidateClipRect = .zero
            laidOutCandidates.removeAll(keepingCapacity: true)
            candidateContentWidth = 0
            return
        }
        let padX: CGFloat = isFloating ? 7 : 10
        let gap: CGFloat = 6
        let h = max(26, bounds.height - 6)
        let y = round((bounds.height - h) * 0.5)

        // Left: preedit anchor pill
        let preFont = NSFont.systemFont(ofSize: isFloating ? 12 : 13.5, weight: .medium)
        let preText = candidateState.preedit.isEmpty ? "…" : candidateState.preedit
        let preTextW = (preText as NSString).size(withAttributes: [.font: preFont]).width
        let maxPreW = min(bounds.width * 0.30, isFloating ? 96 : 168)
        let preW = round(min(max(preTextW + 18, 44), maxPreW))
        preeditRect = NSRect(x: padX, y: y, width: preW, height: h)

        // Right: expand chevron button (min 44 pt)
        let expW: CGFloat = 44
        expandRect = NSRect(x: bounds.width - padX - expW, y: y, width: expW, height: h)

        // Center: scrollable candidate strip
        let clipX = preeditRect.maxX + gap
        let clipW = max(44, expandRect.minX - gap - clipX)
        candidateClipRect = NSRect(x: clipX, y: y, width: clipW, height: h)

        let candFont = NSFont.systemFont(ofSize: isFloating ? 15 : 17.5, weight: .regular)
        let minChipW: CGFloat = 44.0 // HI spec: even single-char candidates have >= 44 pt tap width!
        laidOutCandidates.removeAll(keepingCapacity: true)
        var cx: CGFloat = 0
        for (idx, word) in candidateState.candidates.enumerated() {
            let tw = (word as NSString).size(withAttributes: [.font: candFont]).width
            let cw = round(max(minChipW, tw + 20))
            laidOutCandidates.append(LaidOutCandidate(index: idx, text: word, frame: NSRect(x: cx, y: 0, width: cw, height: h)))
            cx += cw + 4
        }
        candidateContentWidth = max(0, cx - 4)
        let maxScroll = max(0, candidateContentWidth - candidateClipRect.width)
        scrollOffsetX = min(max(scrollOffsetX, 0), maxScroll)
    }

    // MARK: - Pointer Handling (Direct Touch + Mouse Fallback)

    override func mouseDown(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        handlePointerDown(at: convert(event.locationInWindow, from: nil))
    }

    override func mouseDragged(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        handlePointerMove(to: convert(event.locationInWindow, from: nil))
    }

    override func mouseUp(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        handlePointerUp(at: convert(event.locationInWindow, from: nil), cancelled: false)
    }

    private func handlePointerDown(at pt: NSPoint) {
        dragStartPt = pt
        dragLastX = pt.x
        isDraggingCandidates = false
        pressedID = nil
        pressedCandidateIdx = nil
        pressedPreedit = false
        pressedExpand = false

        if candidateState.isComposing {
            if preeditRect.contains(pt) {
                pressedPreedit = true
            } else if expandRect.contains(pt) {
                pressedExpand = true
            } else if candidateClipRect.contains(pt) {
                let localX = pt.x - candidateClipRect.minX + scrollOffsetX
                if let hit = laidOutCandidates.first(where: { localX >= $0.frame.minX && localX <= $0.frame.maxX }) {
                    pressedCandidateIdx = hit.index
                }
            }
        } else {
            if let hit = laidOutItems.first(where: { $0.frame.contains(pt) }) {
                pressedID = hit.item.id
            }
        }
        needsDisplay = true
    }

    private func handlePointerMove(to pt: NSPoint) {
        guard candidateState.isComposing, candidateClipRect.insetBy(dx: 0, dy: -8).contains(dragStartPt) else { return }
        let dx = pt.x - dragLastX
        dragLastX = pt.x
        if !isDraggingCandidates && abs(pt.x - dragStartPt.x) > 8.0 {
            isDraggingCandidates = true
            pressedCandidateIdx = nil
        }
        if isDraggingCandidates {
            let maxScroll = max(0, candidateContentWidth - candidateClipRect.width)
            scrollOffsetX = min(max(scrollOffsetX - dx, 0), maxScroll)
            if scrollOffsetX >= maxScroll - 24 && !candidateState.isLastPage {
                delegate?.topBarDidRequestMoreCandidates()
            }
            needsDisplay = true
        }
    }

    private func handlePointerUp(at pt: NSPoint, cancelled: Bool) {
        defer {
            pressedID = nil
            pressedCandidateIdx = nil
            pressedPreedit = false
            pressedExpand = false
            isDraggingCandidates = false
            needsDisplay = true
        }
        guard !cancelled else { return }

        if candidateState.isComposing {
            if pressedPreedit && preeditRect.contains(pt) {
                delegate?.topBarDidTapPreeditRaw()
                return
            }
            if pressedExpand && expandRect.contains(pt) {
                delegate?.topBarDidToggleCandidateGrid()
                return
            }
            if !isDraggingCandidates, let idx = pressedCandidateIdx, candidateClipRect.contains(pt) {
                // Brief 70 ms accidental-tap guard right after candidate list refreshed while finger wasn't down
                let sinceRefresh = CACurrentMediaTime() - lastCandidateRefreshTime
                guard sinceRefresh >= 0.070 || idx == 0 else { return }
                delegate?.topBarDidSelectCandidate(index: idx, generation: candidateState.generation)
            }
        } else if let pid = pressedID, let hit = laidOutItems.first(where: { $0.item.id == pid && $0.frame.insetBy(dx: -4, dy: -4).contains(pt) }) {
            let screenRect = window.map { $0.convertToScreen(convert(hit.frame, to: nil)) } ?? hit.frame
            delegate?.topBarDidTriggerAction(hit.item.action, anchorRectInScreen: screenRect)
        }
    }

    // MARK: - Drawing

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isFloating)

        // Subtle divider line separating top bar from main keyplane
        let divColor = isDarkAppearance ? NSColor.white.withAlphaComponent(0.12) : NSColor.black.withAlphaComponent(0.08)
        divColor.setFill()
        NSRect(x: 10, y: bounds.height - 1.0, width: max(0, bounds.width - 20), height: 0.75).fill()

        if candidateState.isComposing {
            drawComposingStrip(pal: pal, in: ctx)
        } else {
            drawContextItems(pal: pal)
        }
    }

    private func drawComposingStrip(pal: OPDKeyboardPalette, in ctx: CGContext) {
        // 1. Preedit pill
        let preBg = pressedPreedit ? pal.accentKeyBg : pal.functionKeyBg
        let preFg = pressedPreedit ? pal.accentFg : pal.primaryFg
        let prePath = NSBezierPath(roundedRect: preeditRect, xRadius: 9, yRadius: 9)
        nsColor(preBg).setFill()
        prePath.fill()
        let preFont = NSFont.systemFont(ofSize: isFloating ? 12 : 13.5, weight: .semibold)
        drawCenteredText(candidateState.preedit, in: preeditRect.insetBy(dx: 6, dy: 0), font: preFont, color: nsColor(preFg), truncate: true)

        // 2. Scrollable candidates
        ctx.saveGState()
        ctx.clip(to: candidateClipRect)
        let candFont = NSFont.systemFont(ofSize: isFloating ? 15.5 : 17.5, weight: .regular)
        let boldFont = NSFont.systemFont(ofSize: isFloating ? 15.5 : 17.5, weight: .semibold)
        for c in laidOutCandidates {
            let drawRect = NSRect(
                x: candidateClipRect.minX + c.frame.minX - scrollOffsetX,
                y: candidateClipRect.minY,
                width: c.frame.width,
                height: c.frame.height
            )
            if drawRect.maxX < candidateClipRect.minX || drawRect.minX > candidateClipRect.maxX { continue }
            let isSel = (c.index == pressedCandidateIdx)
            let isTop = (c.index == candidateState.highlightedIndex)
            if isSel {
                nsColor(pal.accentKeyBg).setFill()
                NSBezierPath(roundedRect: drawRect, xRadius: 9, yRadius: 9).fill()
            } else if isTop {
                nsColor(pal.standardKeyBg).withAlphaComponent(isDarkAppearance ? 0.65 : 0.90).setFill()
                NSBezierPath(roundedRect: drawRect, xRadius: 9, yRadius: 9).fill()
            }
            let fg = isSel ? nsColor(pal.accentFg) : nsColor(pal.primaryFg)
            drawCenteredText(c.text, in: drawRect, font: isTop ? boldFont : candFont, color: fg)
        }
        ctx.restoreGState()

        // 3. Expand chevron button
        let expBg = (pressedExpand || isGridExpanded) ? pal.accentKeyBg : pal.functionKeyBg
        let expFg = (pressedExpand || isGridExpanded) ? pal.accentFg : pal.primaryFg
        nsColor(expBg).setFill()
        NSBezierPath(roundedRect: expandRect, xRadius: 9, yRadius: 9).fill()
        let sym = isGridExpanded ? "chevron.up" : "chevron.down"
        drawSymbol(sym, size: 13.5, in: expandRect, color: nsColor(expFg))
    }

    private func drawContextItems(pal: OPDKeyboardPalette) {
        let font = NSFont.systemFont(ofSize: isFloating ? 12 : 13, weight: .medium)
        for lo in laidOutItems {
            let isPressed = (lo.item.id == pressedID)
            let isEmph = lo.item.isEmphasized
            let bg: OPDRGBA
            let fg: OPDRGBA
            if isPressed || isEmph {
                bg = isPressed ? pal.accentKeyPressedBg : pal.accentKeyBg
                fg = pal.accentFg
            } else if case .quickType = lo.item.action {
                bg = pal.standardKeyBg
                fg = pal.primaryFg
            } else {
                bg = pal.shortcutKeyBg
                fg = pal.primaryFg
            }
            nsColor(bg).setFill()
            NSBezierPath(roundedRect: lo.frame, xRadius: 9, yRadius: 9).fill()

            let color = nsColor(fg)
            if let sym = lo.item.symbol, !lo.item.label.isEmpty, lo.frame.width >= 56 {
                let cfg = NSImage.SymbolConfiguration(pointSize: isFloating ? 11 : 12, weight: .semibold)
                if let img = NSImage(systemSymbolName: sym, accessibilityDescription: lo.item.label)?.withSymbolConfiguration(cfg) {
                    let tsz = (lo.item.label as NSString).size(withAttributes: [.font: font])
                    let totalW = img.size.width + 4 + tsz.width
                    let x0 = round(lo.frame.midX - totalW * 0.5)
                    let tinted = tint(img, color: color)
                    tinted.draw(in: NSRect(x: x0, y: round(lo.frame.midY - img.size.height * 0.5), width: img.size.width, height: img.size.height))
                    (lo.item.label as NSString).draw(at: NSPoint(x: x0 + img.size.width + 4, y: round(lo.frame.midY - tsz.height * 0.5)), withAttributes: [.font: font, .foregroundColor: color])
                    continue
                }
            }
            if let sym = lo.item.symbol {
                drawSymbol(sym, size: isFloating ? 12.5 : 13.5, in: lo.frame, color: color)
            } else {
                drawCenteredText(lo.item.label, in: lo.frame, font: font, color: color, truncate: true)
            }
        }
    }

    private func drawCenteredText(_ text: String, in rect: NSRect, font: NSFont, color: NSColor, truncate: Bool = false) {
        let p = NSMutableParagraphStyle()
        p.alignment = .center
        p.lineBreakMode = truncate ? .byTruncatingMiddle : .byClipping
        let attrs: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: color, .paragraphStyle: p]
        let sz = (text as NSString).size(withAttributes: attrs)
        let dr = NSRect(x: rect.minX, y: round(rect.midY - sz.height * 0.5), width: rect.width, height: ceil(sz.height))
        (text as NSString).draw(in: dr, withAttributes: attrs)
    }

    private func drawSymbol(_ name: String, size: CGFloat, in rect: NSRect, color: NSColor) {
        let cfg = NSImage.SymbolConfiguration(pointSize: size, weight: .semibold)
        guard let img = NSImage(systemSymbolName: name, accessibilityDescription: name)?.withSymbolConfiguration(cfg) else { return }
        let t = tint(img, color: color)
        t.draw(in: NSRect(x: round(rect.midX - t.size.width * 0.5), y: round(rect.midY - t.size.height * 0.5), width: t.size.width, height: t.size.height))
    }

    private func tint(_ img: NSImage, color: NSColor) -> NSImage {
        NSImage(size: img.size, flipped: false) { r in
            img.draw(in: r)
            color.set()
            r.fill(using: .sourceAtop)
            return true
        }
    }

    private func nsColor(_ c: OPDRGBA) -> NSColor {
        NSColor(srgbRed: c.r, green: c.g, blue: c.b, alpha: c.a)
    }
}

// MARK: - Expanded Multi-Line Candidate Grid Overlay (replaces keyplane when chevron tapped)

@MainActor
final class OPDCandidateGridView: NSView {
    weak var delegate: OPDTopBarDelegate?
    var isDarkAppearance: Bool = true { didSet { needsDisplay = true } }
    var isFloating: Bool = false { didSet { rebuildGrid() } }
    var candidateState: OPDCandidateSnapshot = .empty {
        didSet {
            if oldValue.page != candidateState.page && candidateState.page == 0 {
                scrollOffsetY = 0
            }
            rebuildGrid()
        }
    }

    private struct GridCell {
        let index: Int
        let text: String
        let frame: NSRect
    }
    private var cells: [GridCell] = []
    private var contentHeight: CGFloat = 0
    private var scrollOffsetY: CGFloat = 0
    private var pressedIdx: Int?
    private var isDragging: Bool = false
    private var dragStartPt: NSPoint = .zero
    private var dragLastY: CGFloat = 0
    private var lastDirectTouchTime: CFTimeInterval = 0

    override var isFlipped: Bool { true }
    override var isOpaque: Bool { false }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override var acceptsFirstResponder: Bool { false }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.backgroundColor = NSColor.clear.cgColor
        allowedTouchTypes = [.direct]

        let gr = OPDTopBarDirectTouchGR()
        gr.onDown = { [weak self] pt in
            self?.lastDirectTouchTime = CACurrentMediaTime()
            self?.handleDown(pt)
        }
        gr.onMove = { [weak self] pt in
            self?.lastDirectTouchTime = CACurrentMediaTime()
            self?.handleMove(pt)
        }
        gr.onUp = { [weak self] pt, c in
            self?.lastDirectTouchTime = CACurrentMediaTime()
            self?.handleUp(pt, cancelled: c)
        }
        addGestureRecognizer(gr)
    }

    required init?(coder: NSCoder) { fatalError("init(coder:) not used") }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        rebuildGrid()
    }

    private func rebuildGrid() {
        cells.removeAll(keepingCapacity: true)
        guard bounds.width > 40 else { return }
        let pad: CGFloat = 10
        let gap: CGFloat = 6
        let rowH: CGFloat = isFloating ? 40 : 46
        let cols = max(4, Int(floor((bounds.width - pad * 2 + gap) / (isFloating ? 62 : 76))))
        let cellW = floor((bounds.width - pad * 2 - gap * CGFloat(cols - 1)) / CGFloat(cols))

        var x = pad
        var y = pad
        var col = 0
        for (idx, word) in candidateState.candidates.enumerated() {
            let span = word.count >= 4 ? min(cols, 2) : 1
            if col + span > cols {
                col = 0
                x = pad
                y += rowH + gap
            }
            let w = cellW * CGFloat(span) + gap * CGFloat(span - 1)
            cells.append(GridCell(index: idx, text: word, frame: NSRect(x: x, y: y, width: w, height: rowH)))
            col += span
            x += w + gap
        }
        contentHeight = cells.isEmpty ? 0 : (y + rowH + pad)
        scrollOffsetY = min(max(scrollOffsetY, 0), max(0, contentHeight - bounds.height))
        needsDisplay = true
    }

    override func mouseDown(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        handleDown(convert(event.locationInWindow, from: nil))
    }

    override func mouseDragged(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        handleMove(convert(event.locationInWindow, from: nil))
    }

    override func mouseUp(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.12 { return }
        handleUp(convert(event.locationInWindow, from: nil), cancelled: false)
    }

    private func handleDown(_ pt: NSPoint) {
        dragStartPt = pt
        dragLastY = pt.y
        isDragging = false
        let cp = NSPoint(x: pt.x, y: pt.y + scrollOffsetY)
        pressedIdx = cells.first(where: { $0.frame.contains(cp) })?.index
        needsDisplay = true
    }

    private func handleMove(_ pt: NSPoint) {
        let dy = pt.y - dragLastY
        dragLastY = pt.y
        if !isDragging && abs(pt.y - dragStartPt.y) > 8.0 {
            isDragging = true
            pressedIdx = nil
        }
        if isDragging {
            let maxS = max(0, contentHeight - bounds.height)
            scrollOffsetY = min(max(scrollOffsetY - dy, 0), maxS)
            if scrollOffsetY >= maxS - 20 && !candidateState.isLastPage {
                delegate?.topBarDidRequestMoreCandidates()
            }
            needsDisplay = true
        }
    }

    private func handleUp(_ pt: NSPoint, cancelled: Bool) {
        defer {
            pressedIdx = nil
            isDragging = false
            needsDisplay = true
        }
        guard !cancelled, !isDragging, let idx = pressedIdx else { return }
        let cp = NSPoint(x: pt.x, y: pt.y + scrollOffsetY)
        if cells.first(where: { $0.index == idx && $0.frame.contains(cp) }) != nil {
            delegate?.topBarDidSelectCandidate(index: idx, generation: candidateState.generation)
        }
    }

    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        let pal = OPDKeyboardPalette.resolve(isDark: isDarkAppearance, isFloating: isFloating)
        ctx.saveGState()
        ctx.clip(to: bounds)
        let font = NSFont.systemFont(ofSize: isFloating ? 16 : 18.5, weight: .regular)
        let p = NSMutableParagraphStyle()
        p.alignment = .center
        p.lineBreakMode = .byTruncatingTail
        for c in cells {
            let r = c.frame.offsetBy(dx: 0, dy: -scrollOffsetY)
            if r.maxY < 0 || r.minY > bounds.height { continue }
            let isSel = (c.index == pressedIdx)
            let bg = isSel ? pal.accentKeyBg : pal.standardKeyBg
            let fg = isSel ? pal.accentFg : pal.primaryFg
            NSColor(srgbRed: bg.r, green: bg.g, blue: bg.b, alpha: bg.a).setFill()
            NSBezierPath(roundedRect: r, xRadius: 9, yRadius: 9).fill()
            let attrs: [NSAttributedString.Key: Any] = [
                .font: font,
                .foregroundColor: NSColor(srgbRed: fg.r, green: fg.g, blue: fg.b, alpha: fg.a),
                .paragraphStyle: p,
            ]
            let sz = (c.text as NSString).size(withAttributes: attrs)
            let dr = NSRect(x: r.minX + 4, y: round(r.midY - sz.height * 0.5), width: r.width - 8, height: ceil(sz.height))
            (c.text as NSString).draw(in: dr, withAttributes: attrs)
        }
        ctx.restoreGState()
    }
}
