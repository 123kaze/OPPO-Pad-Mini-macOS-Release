// SPDX-License-Identifier: BSD-2-Clause-Patent
// Custom Multi-Touch NSView for 1:1 iPadOS 26/27 Virtual Keyboard.
//
// Highlights:
//   - Direct multi-touch (NSTouch allowedTouchTypes = [.direct]) + mouse fallback
//     with proper AnyHashable NSTouch.identity keying
//   - Zero-delay Touch Down 6KRO emission via OPDTouchBridge (Feature Report ID 7)
//   - 120 Hz cached SF Symbols, ~68 ms minimum visual press hold, high-contrast
//     Light/Dark keycap press styling, and elevated iPadOS Key Callout preview
//   - Authentic iPadOS Key Flicks (swipe down >= 20 pt for top-right secondary glyph,
//     with live blue callout preview)
//   - 3-state modifiers (One-Shot tap / Double-tap Lock / Physical 6KRO hold)
//   - 2D Cursor Trackpad Mode via:
//       (1) Long-press Spacebar (~300 ms, never inserts unwanted space)
//       (2) Long-press ANY character key (~280 ms) + horizontal slide (auto-erases
//           the single initial character via Backspace, then supports full 2D
//           Left/Right/Up/Down cursor movement with velocity curve & anti-wobble)
//   - Serialized quick-tap HID queue (zero dropped arrows / zero Backspace races)
//   - 100% native SF Symbols vector templates — ZERO Emoji characters

import AppKit
import QuartzCore

enum OPDModifierStickyState: Int {
    case off = 0
    case oneShot = 1
    case locked = 2
}

struct OPDKeyCell {
    let spec: OPDKeySpec
    let frame: NSRect
}

@MainActor
protocol OPDKeyboardViewDelegate: AnyObject {
    func keyboardViewDidRequestDismiss()
    func keyboardViewDidRequestModeMenu(anchorRectInScreen: NSRect)
    func keyboardViewDidRequestGlobeTap()
    func keyboardViewDidRequestGlobePicker(anchorRectInScreen: NSRect)
    func keyboardViewDidRequestEmoji()
    func keyboardViewDidRequestDictation()
    func keyboardViewDidRequestComboDeck(anchorRectInScreen: NSRect)
    func keyboardViewDidRequestPinchMorph(shrink: Bool)
    func keyboardViewDidSelectQuickType(candidate: String)
    func keyboardViewDidUpdateTypedContext(_ text: String)
    func keyboardViewDidTypeUnicodeText(_ text: String)
    func keyboardViewDidShowVariants(_ variants: [OPDKeyVariant], selectedIndex: Int, anchorRectInScreen: NSRect)
    func keyboardViewDidHideVariants()
    func keyboardViewDidShowCallout(text: String, isFlick: Bool, anchorRectInScreen: NSRect)
    func keyboardViewDidHideCallout()
    func keyboardViewDidDragFloating(deltaScreen: NSPoint, ended: Bool)
}

// Custom Direct-Touch NSGestureRecognizer (macOS 27 routes touchscreen
// NSEventTypeDirectTouch events through NSGestureRecognizer with
// allowedTouchTypes = [.direct] at t = 0 ms, bypassing the 600 ms/lift-up
// synthetic mouseDown delay and enabling genuine 5-finger simultaneous 6KRO!).
@MainActor
private final class OPDDirectTouchGestureRecognizer: NSGestureRecognizer {
    weak var keyView: OPDMultiTouchKeyView?

    init(keyView: OPDMultiTouchKeyView) {
        self.keyView = keyView
        super.init(target: nil, action: nil)
        allowedTouchTypes = [.direct]
        delaysPrimaryMouseButtonEvents = false
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not used")
    }

    override func touchesBegan(with event: NSEvent) {
        keyView?.handleDirectTouchEvent(event, phase: .began)
        if state == .possible {
            state = .began
        } else if state == .began || state == .changed {
            state = .changed
        }
    }

    override func touchesMoved(with event: NSEvent) {
        keyView?.handleDirectTouchEvent(event, phase: .moved)
        if state == .began || state == .changed {
            state = .changed
        }
    }

    override func touchesEnded(with event: NSEvent) {
        keyView?.handleDirectTouchEvent(event, phase: .ended)
        if keyView?.hasActiveDirectContacts == false {
            state = .ended
        }
    }

    override func touchesCancelled(with event: NSEvent) {
        keyView?.handleDirectTouchEvent(event, phase: .cancelled)
        if keyView?.hasActiveDirectContacts == false {
            state = .cancelled
        }
    }
}

@MainActor
final class OPDMultiTouchKeyView: NSView {
    weak var delegate: OPDKeyboardViewDelegate?
    weak var bridge: OPDTouchBridge?

    // Stage 1 (P0): UIKBKeyplaneView-style pre-rendered static keyplane bitmap cache.
    // Rebuilt ONLY on layout/theme/shift/layer/source changes -> keypress draw is 1 blit + 1-2 active keys (<0.15 ms)!
    private var cachedKeyplaneImage: CGImage?
    private var cachedKeyplaneSig: String = ""
    private var cachedKeyplaneOriginFlipped: Bool = true

    private func invalidateKeyplaneCache() {
        cachedKeyplaneImage = nil
        cachedKeyplaneSig = ""
    }

    private func currentKeyplaneCacheSignature(shiftEngaged: Bool) -> String {
        let scale = window?.backingScaleFactor ?? 2.0
        var modSig = 0
        for (bit, st) in stickyMods { modSig ^= (Int(bit) &* 17 &+ st.rawValue) }
        return "\(Int(bounds.width))x\(Int(bounds.height))@\(Int(scale * 10))|\(isDarkAppearance ? 1 : 0)|\(currentLayer.rawValue)|\(shortcutPage.rawValue)|\(shiftEngaged ? 1 : 0)|\(isCapsLockOn ? 1 : 0)|\(isChineseActive ? 1 : 0)|\(isCompactFloating ? 1 : 0)|\(isSplitLayout ? 1 : 0)|\(inputContextKind.rawValue)|\(currentSourceName)|\(quickTypeCandidates.joined(separator: ","))|\(cells.count)|\(modSig)"
    }

    private func ensureStaticKeyplaneCache(shiftEngaged: Bool) -> CGImage? {
        guard bounds.width > 4, bounds.height > 4 else { return nil }
        let sig = currentKeyplaneCacheSignature(shiftEngaged: shiftEngaged)
        if sig == cachedKeyplaneSig, let img = cachedKeyplaneImage {
            return img
        }
        let scale = max(1.0, window?.backingScaleFactor ?? 2.0)
        let pxW = max(1, Int(round(bounds.width * scale)))
        let pxH = max(1, Int(round(bounds.height * scale)))
        guard let cs = CGColorSpace(name: CGColorSpace.sRGB),
              let ctx = CGContext(
                data: nil,
                width: pxW,
                height: pxH,
                bitsPerComponent: 8,
                bytesPerRow: 0,
                space: cs,
                bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
              ) else { return nil }

        // Match flipped NSView coordinate space (points, top-left origin) AND declare flipped: true
        // so AppKit NSString.draw & NSImage.draw render 100% upright glyphs & SF Symbols!
        ctx.scaleBy(x: scale, y: scale)
        ctx.translateBy(x: 0, y: bounds.height)
        ctx.scaleBy(x: 1.0, y: -1.0)
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        NSGraphicsContext.saveGraphicsState()
        NSGraphicsContext.current = NSGraphicsContext(cgContext: ctx, flipped: true)

        for cell in cells {
            drawKeyCell(cell, isPressed: false, isFlicking: false, shiftEngaged: shiftEngaged, in: ctx)
        }
        if isCompactFloating && !grabberRect.isEmpty {
            let gw: CGFloat = 46
            let gh: CGFloat = 4.5
            let gr = NSRect(x: (bounds.width - gw) * 0.5, y: grabberRect.midY - gh * 0.5, width: gw, height: gh)
            let path = NSBezierPath(roundedRect: gr, xRadius: gh * 0.5, yRadius: gh * 0.5)
            (isDarkAppearance ? NSColor.white.withAlphaComponent(0.38) : NSColor.black.withAlphaComponent(0.24)).setFill()
            path.fill()
        }
        NSGraphicsContext.restoreGraphicsState()

        let img = ctx.makeImage()
        cachedKeyplaneImage = img
        cachedKeyplaneSig = sig
        return img
    }

    var isDarkAppearance: Bool = true {
        didSet {
            if oldValue != isDarkAppearance {
                symbolCache.removeAll(keepingCapacity: true)
                invalidateKeyplaneCache()
                needsDisplay = true
            }
        }
    }
    var isCompactFloating: Bool = false { didSet { if oldValue != isCompactFloating { rebuildLayout() } } }
    var isSplitLayout: Bool = false { didSet { if oldValue != isSplitLayout { rebuildLayout() } } }
    var inputContextKind: OPDInputContextKind = .normal { didSet { if oldValue != inputContextKind { rebuildLayout() } } }
    var quickTypeCandidates: [String] = [] {
        didSet {
            if oldValue != quickTypeCandidates {
                invalidateKeyplaneCache()
                if shortcutPage == .quickType { rebuildLayout() }
            }
        }
    }
    var quickPathEnabled: Bool = true
    var enableDynamicHitBias: Bool = true
    var enableDoubleSpacePeriod: Bool = true
    var enableAutoCapitalize: Bool = true
    var keySoundEnabled: Bool = true { didSet { soundEngine.enabled = keySoundEnabled } }
    var currentLayer: OPDKeyboardLayer = .letters { didSet { if oldValue != currentLayer { rebuildLayout() } } }
    var shortcutPage: OPDShortcutBarPage = .quickType { didSet { if oldValue != shortcutPage { rebuildLayout() } } }
    var isChineseActive: Bool = false { didSet { if oldValue != isChineseActive { rebuildLayout() } } }
    var currentSourceName: String = "ABC" { didSet { if oldValue != currentSourceName { needsDisplay = true } } }
    var isCapsLockOn: Bool = false { didSet { if oldValue != isCapsLockOn { needsDisplay = true } } }
    var customShortcuts: [OPDCustomShortcut] = OPDCustomShortcut.defaultSlots {
        didSet { if oldValue != customShortcuts { rebuildLayout() } }
    }
    var debugTouchLogging: Bool = false

    // Proper value-equality key for NSTouch.identity (AppKit compares via isEqual/hash, NOT pointer address!)
    private struct TouchContactID: Hashable, @unchecked Sendable {
        let key: AnyHashable

        init(touch: NSTouch) {
            if let obj = touch.identity as? NSObject {
                self.key = AnyHashable(obj)
            } else {
                self.key = AnyHashable(ObjectIdentifier(touch.identity as AnyObject))
            }
        }

        init(mouseToken: NSObject) {
            self.key = AnyHashable(mouseToken)
        }
    }

    // Computed key hit-test geometry
    private var cells: [OPDKeyCell] = []
    private var grabberRect: NSRect = .zero

    // Sticky modifier state (bit -> state)
    private var stickyMods: [UInt8: OPDModifierStickyState] = [
        OPDHidMod.shift: .off,
        OPDHidMod.ctrl:  .off,
        OPDHidMod.opt:   .off,
        OPDHidMod.cmd:   .off,
    ]
    private var lastModifierTapTime: [UInt8: CFTimeInterval] = [:]

    // Active finger tracking (supports up to 5 simultaneous NSTouch contacts + mouse fallback)
    private struct ActiveContact {
        let keyID: String
        let spec: OPDKeySpec
        let cellFrame: NSRect
        let startPoint: NSPoint
        var currentPoint: NSPoint
        let downTime: CFTimeInterval
        var hidUsage: UInt8
        var hidExtraMods: UInt8
        var emittedPrimaryChar: Bool
        var usedModifierAsChord: Bool
        var didFlick: Bool
        var isPreviewingFlick: Bool
        var isCursorDrag: Bool
        var cursorAnchor: NSPoint
        var cursorLastMoveTime: CFTimeInterval
        var cursorAccumX: CGFloat
        var cursorAccumY: CGFloat
        var cursorEmitReadyAt: CFTimeInterval
        var isShowingVariants: Bool
        var variantIndex: Int
        var longPressWork: DispatchWorkItem?
        var charAutoReleaseWork: DispatchWorkItem?
        var repeatTimer: Timer?
    }

    private var contacts: [TouchContactID: ActiveContact] = [:]
    private let mouseContactToken = NSObject()
    private var lastDirectTouchTime: CFTimeInterval = 0
    private var lastDirectGRTime: CFTimeInterval = 0
    private var isDraggingGrabber: Bool = false
    private var grabberLastScreenPt: NSPoint = .zero

    // 2D Cursor Trackpad visual HUD state (Stage 2: supports 2nd-finger Shift text selection!)
    private var cursorTrackpadActive: Bool = false
    private var cursorSelectingText: Bool = false
    private var cursorSelectFingerID: TouchContactID?
    private var cursorTriggerLabel: String = ""
    private var cursorLastDir: UInt8 = 0
    private var cursorStepsEmitted: Int = 0

    // Stage 2/3: iPadOS typing intelligence, QuickPath ink trail, audio feedback, pinch morph
    private let soundEngine = OPDKeySoundEngine()
    private var typedContextBuffer: String = ""
    private var lastSpaceReleaseTime: CFTimeInterval = 0
    private var lastTypedWasWordChar: Bool = false
    private var engineKeyRects: [OPDEngineKeyRect] = []
    private var quickPathPoints: [CGPoint] = []
    private var quickPathContactID: TouchContactID?
    private var quickPathVisitedKeys: Set<String> = []
    private var quickPathActive: Bool = false
    private var lastPinchActionTime: CFTimeInterval = 0

    // Crisp 3-frame (24 ms @ 120 Hz) minimum visual press hold so ultra-fast taps remain
    // visible without gluing rapid same-key taps into a frozen pressed state.
    private static let minVisualHoldSec: CFTimeInterval = 0.024
    private var visualHoldUntil: [String: CFTimeInterval] = [:]
    private var visualHoldFrames: [String: NSRect] = [:]
    private var visualHoldCleanupWork: DispatchWorkItem?

    // Elevated Key Callout tracking
    private var activeCalloutKeyID: String?
    private var calloutHideWork: DispatchWorkItem?

    // Serialized quick-tap HID queue (prevents overlapping asyncAfter clears from dropping rapid arrows/flicks)
    private struct QueuedTap {
        let mods: UInt8
        let usage: UInt8
        let isCursorStep: Bool
    }
    private var quickTapQueue: [QueuedTap] = []
    private var quickTapDraining: Bool = false

    // Kernel 3000 ms stuck-key watchdog renewal heartbeat (ONLY runs while a finger is held down)
    private var watchdogHeartbeatTimer: Timer?

    // Real SF Symbol tinted bitmap cache (rebuilt only on appearance/size miss -> < 0.5 ms draw!)
    private var symbolCache: [String: NSImage] = [:]

    override var isFlipped: Bool { true }
    override func acceptsFirstMouse(for event: NSEvent?) -> Bool { true }
    override var acceptsFirstResponder: Bool { false }

    override init(frame frameRect: NSRect) {
        super.init(frame: frameRect)
        wantsLayer = true
        layer?.backgroundColor = NSColor.clear.cgColor
        allowedTouchTypes = [.direct]
        wantsRestingTouches = false
        addGestureRecognizer(OPDDirectTouchGestureRecognizer(keyView: self))
        let pinch = NSMagnificationGestureRecognizer(target: self, action: #selector(handlePinchGesture(_:)))
        addGestureRecognizer(pinch)
    }

    @objc private func handlePinchGesture(_ gr: NSMagnificationGestureRecognizer) {
        let now = CACurrentMediaTime()
        guard now - lastPinchActionTime > 0.45 else { return }
        if gr.magnification <= -0.18 {
            lastPinchActionTime = now
            delegate?.keyboardViewDidRequestPinchMorph(shrink: true)
        } else if gr.magnification >= 0.18 {
            lastPinchActionTime = now
            delegate?.keyboardViewDidRequestPinchMorph(shrink: false)
        }
    }

    func replaceTrailingPartialWord(charsToDelete: Int, with replacement: String) {
        for _ in 0..<max(0, charsToDelete) {
            enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace)
        }
        delegate?.keyboardViewDidTypeUnicodeText(replacement + " ")
        if charsToDelete > 0 && typedContextBuffer.count >= charsToDelete {
            typedContextBuffer.removeLast(charsToDelete)
        }
        typedContextBuffer.append(replacement + " ")
        if typedContextBuffer.count > 64 { typedContextBuffer = String(typedContextBuffer.suffix(64)) }
        delegate?.keyboardViewDidUpdateTypedContext(typedContextBuffer)
    }

    func setExternalTypedContext(_ ctx: String) {
        typedContextBuffer = String(ctx.suffix(64))
    }

    var hasActiveDirectContacts: Bool {
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        return contacts.keys.contains { $0 != mouseID } || isDraggingGrabber
    }

    private func invalidateKeyRect(_ rect: NSRect) {
        setNeedsDisplay(rect.insetBy(dx: -3.0, dy: -3.0))
    }

    private func invalidateKeyID(_ keyID: String) {
        if let f = visualHoldFrames[keyID] {
            invalidateKeyRect(f)
            return
        }
        if let c = cells.first(where: { $0.spec.id == keyID }) {
            invalidateKeyRect(c.frame)
        } else {
            needsDisplay = true
        }
    }

    func handleDirectTouchEvent(_ event: NSEvent, phase: NSTouch.Phase) {
        let now = CACurrentMediaTime()
        lastDirectTouchTime = now
        lastDirectGRTime = now

        // Reconcile against live touching contacts so rapid GT9966 slot (0..4) reuse can never
        // leave a stale contact blocking the next rapid tap's press feedback.
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if phase == .began {
            let liveTouching = Set(event.touches(matching: .touching, in: self).map { TouchContactID(touch: $0) })
            let staleIDs = contacts.keys.filter { $0 != mouseID && !liveTouching.contains($0) }
            for sid in staleIDs {
                handleContactUp(id: sid, cancelled: false)
            }
        }

        let matches = event.touches(matching: phase, in: self)
        for t in matches {
            let pt = t.location(in: self)
            switch phase {
            case .began:
                if isCompactFloating && grabberRect.contains(pt) {
                    isDraggingGrabber = true
                    grabberLastScreenPt = screenPoint(forLocal: pt)
                    continue
                }
                let tid = TouchContactID(touch: t)
                if contacts[tid] != nil {
                    // Same hardware slot re-tapped before previous release drained: close old contact first
                    handleContactUp(id: tid, cancelled: false)
                }
                handleContactDown(id: tid, at: pt, source: "directGR")
            case .moved:
                if isDraggingGrabber {
                    let sp = screenPoint(forLocal: pt)
                    let delta = NSPoint(x: sp.x - grabberLastScreenPt.x, y: sp.y - grabberLastScreenPt.y)
                    grabberLastScreenPt = sp
                    delegate?.keyboardViewDidDragFloating(deltaScreen: delta, ended: false)
                    continue
                }
                let tid = TouchContactID(touch: t)
                handleContactMove(id: tid, to: pt)
            case .ended:
                if isDraggingGrabber {
                    isDraggingGrabber = false
                    delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true)
                    continue
                }
                let tid = TouchContactID(touch: t)
                handleContactUp(id: tid, cancelled: false)
            case .cancelled:
                if isDraggingGrabber {
                    isDraggingGrabber = false
                    delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true)
                    continue
                }
                let tid = TouchContactID(touch: t)
                handleContactUp(id: tid, cancelled: true)
            default:
                break
            }
        }
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) not used")
    }

    override func setFrameSize(_ newSize: NSSize) {
        super.setFrameSize(newSize)
        rebuildLayout()
    }

    func warmSymbolCache() {
        let dark = isDarkAppearance
        let fg: NSColor = dark ? NSColor.white.withAlphaComponent(0.96) : NSColor(calibratedWhite: 0.08, alpha: 0.95)
        let commonSymbols = [
            "command", "terminal", "fn", "escape", "arrow.uturn.backward", "arrow.uturn.forward",
            "scissors", "doc.on.doc", "doc.on.clipboard", "magnifyingglass", "sparkle.magnifyingglass",
            "square.on.square", "xmark", "arrow.right.to.line", "delete.left", "delete.left.fill",
            "capslock", "capslock.fill", "return", "shift", "shift.fill", "globe",
            "control", "option", "arrow.left", "arrow.up", "arrow.down", "arrow.right",
            "keyboard.chevron.compact.down", "hand.draw",
        ]
        for s in commonSymbols {
            _ = cachedTintedSymbol(name: s, pointSize: 15, weight: .medium, color: fg)
            _ = cachedTintedSymbol(name: s, pointSize: 12.5, weight: .semibold, color: fg)
        }
    }

    func resetAllInputState(sendClear: Bool) {
        for (_, c) in contacts {
            c.longPressWork?.cancel()
            c.charAutoReleaseWork?.cancel()
            c.repeatTimer?.invalidate()
        }
        contacts.removeAll()
        visualHoldUntil.removeAll()
        visualHoldFrames.removeAll()
        visualHoldCleanupWork?.cancel()
        visualHoldCleanupWork = nil
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = nil
        quickTapQueue.removeAll()
        quickTapDraining = false
        stopHeartbeat()
        cursorTrackpadActive = false
        cursorSelectingText = false
        cursorSelectFingerID = nil
        cursorTriggerLabel = ""
        cursorLastDir = 0
        cursorStepsEmitted = 0
        quickPathActive = false
        quickPathPoints.removeAll(keepingCapacity: true)
        quickPathVisitedKeys.removeAll(keepingCapacity: true)
        quickPathContactID = nil
        isDraggingGrabber = false
        delegate?.keyboardViewDidHideCallout()
        delegate?.keyboardViewDidHideVariants()
        for k in stickyMods.keys { stickyMods[k] = .off }
        if sendClear {
            bridge?.clearAllKeys()
        }
        needsDisplay = true
    }

    func rebuildLayout() {
        cells.removeAll()
        let b = bounds
        guard b.width > 40, b.height > 40 else { return }

        let padX: CGFloat = isCompactFloating ? 7 : 9
        let padTop: CGFloat = isCompactFloating ? 6 : 8
        let grabberH: CGFloat = isCompactFloating ? 16 : 0
        let padBottom: CGFloat = isCompactFloating ? 3 : 8
        let rowGap: CGFloat = isCompactFloating ? 5 : 7
        let keyGap: CGFloat = isCompactFloating ? 4 : 6

        let scKeys = OPDKeyboardLayoutBuilder.shortcutBarKeys(
            page: shortcutPage,
            customSlots: customShortcuts,
            compact: isCompactFloating,
            quickTypeCandidates: quickTypeCandidates,
            isSplit: isSplitLayout
        )
        let rows = OPDKeyboardLayoutBuilder.mainRows(
            layer: currentLayer,
            isChinese: isChineseActive,
            compact: isCompactFloating,
            isSplit: isSplitLayout,
            contextKind: inputContextKind
        )

        let scH: CGFloat = isCompactFloating ? 28 : 34
        let usableH = max(b.height - padTop - padBottom - grabberH - scH - rowGap, 80)
        let rowCount = CGFloat(rows.count)
        let rowH = floor((usableH - rowGap * (rowCount - 1)) / rowCount)

        // Row 0: Shortcut Bar
        layoutRow(scKeys, y: padTop, height: scH, padX: padX, gap: isCompactFloating ? 3.5 : 4.5, width: b.width)

        // Rows 1..4: Main Keyboard Rows
        var y = padTop + scH + rowGap
        for row in rows {
            layoutRow(row, y: y, height: rowH, padX: padX, gap: keyGap, width: b.width)
            y += rowH + rowGap
        }

        if isCompactFloating {
            grabberRect = NSRect(x: 0, y: b.height - grabberH - 2, width: b.width, height: grabberH + 2)
        } else {
            grabberRect = .zero
        }
        // Build pure-Swift engine key rects for iPadOS dynamic hit-testing & QuickPath decoding
        engineKeyRects = cells.compactMap { cell -> OPDEngineKeyRect? in
            if case .spacer = cell.spec.role { return nil }
            switch cell.spec.role {
            case .character(_, _, let lbl, _, let flickLbl, _, _, _):
                let isL = lbl.count == 1 && lbl.first?.isLetter == true
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: lbl.lowercased(), flickChar: flickLbl, isLetter: isL, hitFrame: cell.frame)
            case .space:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: " ", isSpace: true, hitFrame: cell.frame)
            case .backspace:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: "backspace", isBackspace: true, hitFrame: cell.frame)
            case .enter:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: "\n", isReturn: true, hitFrame: cell.frame)
            case .modifier(let bit, _, _) where bit == OPDHidMod.shift:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: "shift", isShift: true, hitFrame: cell.frame)
            default:
                return OPDEngineKeyRect(id: cell.spec.id, primaryChar: cell.spec.id, hitFrame: cell.frame)
            }
        }
        invalidateKeyplaneCache()
        needsDisplay = true
    }

    private func layoutRow(_ specs: [OPDKeySpec], y: CGFloat, height: CGFloat, padX: CGFloat, gap: CGFloat, width: CGFloat) {
        guard !specs.isEmpty else { return }
        let totalWeight = specs.reduce(CGFloat(0)) { $0 + $1.weight }
        let availW = width - padX * 2 - gap * CGFloat(specs.count - 1)
        var x = padX
        for (idx, sp) in specs.enumerated() {
            let w: CGFloat
            if idx == specs.count - 1 {
                w = max(width - padX - x, 14)
            } else {
                w = round(availW * (sp.weight / totalWeight))
            }
            cells.append(OPDKeyCell(spec: sp, frame: NSRect(x: x, y: y, width: w, height: height)))
            x += w + gap
        }
    }

    private func cellAt(_ pt: NSPoint) -> OPDKeyCell? {
        // Stage 2 (P1): Use iPadOS 27.0 +2.5 pt centroid Y-bias + dynamic next-letter bigram expansion
        // on the main key rows while respecting shortcut bar and skipping split spacers cleanly!
        if enableDynamicHitBias && currentLayer == .letters && !engineKeyRects.isEmpty {
            var cfg = OPDEngineConfig()
            cfg.enableDynamicHitBias = true
            // Only apply centroid Y-bias below the top shortcut bar
            if pt.y >= (isCompactFloating ? 34.0 : 44.0) {
                if let hit = OPDDynamicHitTester.hitTest(point: pt, keys: engineKeyRects, recentContext: typedContextBuffer, config: cfg),
                   let matched = cells.first(where: { $0.spec.id == hit.id }) {
                    return matched
                }
            }
        }
        if let exact = cells.first(where: { $0.spec.role != .spacer && $0.frame.contains(pt) }) {
            return exact
        }
        // Forgiving nearest-key hit tolerance (6.5 pt gap forgiveness like iPadOS)
        var best: OPDKeyCell?
        var bestDist: CGFloat = 6.5
        for c in cells where c.spec.role != .spacer {
            let dx = max(c.frame.minX - pt.x, 0, pt.x - c.frame.maxX)
            let dy = max(c.frame.minY - pt.y, 0, pt.y - c.frame.maxY)
            let d = hypot(dx, dy)
            if d < bestDist {
                bestDist = d
                best = c
            }
        }
        return best
    }

    // -------------------------------------------------------------------------
    // Direct Multi-Touch (NSTouch) Events — Supports 5-Finger Simultaneous Typing
    // -------------------------------------------------------------------------
    override func touchesBegan(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectGRTime) < 0.025 { return }
        lastDirectTouchTime = CACurrentMediaTime()
        let began = event.touches(matching: .began, in: self)
        for t in began {
            let pt = t.location(in: self)
            if isCompactFloating && grabberRect.contains(pt) {
                isDraggingGrabber = true
                grabberLastScreenPt = screenPoint(forLocal: pt)
                continue
            }
            let tid = TouchContactID(touch: t)
            if contacts[tid] == nil {
                handleContactDown(id: tid, at: pt, source: "nstouch")
            }
        }
    }

    override func touchesMoved(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectGRTime) < 0.025 { return }
        lastDirectTouchTime = CACurrentMediaTime()
        let moved = event.touches(matching: .moved, in: self)
        for t in moved {
            let pt = t.location(in: self)
            if isDraggingGrabber {
                let sp = screenPoint(forLocal: pt)
                let delta = NSPoint(x: sp.x - grabberLastScreenPt.x, y: sp.y - grabberLastScreenPt.y)
                grabberLastScreenPt = sp
                delegate?.keyboardViewDidDragFloating(deltaScreen: delta, ended: false)
                continue
            }
            let tid = TouchContactID(touch: t)
            handleContactMove(id: tid, to: pt)
        }
    }

    override func touchesEnded(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectGRTime) < 0.025 { return }
        lastDirectTouchTime = CACurrentMediaTime()
        let ended = event.touches(matching: .ended, in: self)
        for t in ended {
            if isDraggingGrabber {
                isDraggingGrabber = false
                delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true)
                continue
            }
            let tid = TouchContactID(touch: t)
            handleContactUp(id: tid, cancelled: false)
        }
    }

    override func touchesCancelled(with event: NSEvent) {
        if (CACurrentMediaTime() - lastDirectGRTime) < 0.025 { return }
        lastDirectTouchTime = CACurrentMediaTime()
        let cancelled = event.touches(matching: .cancelled, in: self)
        for t in cancelled {
            if isDraggingGrabber {
                isDraggingGrabber = false
                delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true)
                continue
            }
            let tid = TouchContactID(touch: t)
            handleContactUp(id: tid, cancelled: true)
        }
    }

    // -------------------------------------------------------------------------
    // Mouse Fallback (Trackpad clicks, automated testing, single-finger click)
    // Deduplicated whenever direct NSTouch is actively driving the same gesture!
    // -------------------------------------------------------------------------
    override func mouseDown(with event: NSEvent) {
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if !contacts.isEmpty && contacts[mouseID] == nil { return }
        if (CACurrentMediaTime() - lastDirectTouchTime) < 0.08 { return }
        let pt = convert(event.locationInWindow, from: nil)
        if isCompactFloating && grabberRect.contains(pt) {
            isDraggingGrabber = true
            grabberLastScreenPt = NSEvent.mouseLocation
            return
        }
        handleContactDown(id: mouseID, at: pt, source: "mouse")
    }

    override func mouseDragged(with event: NSEvent) {
        if isDraggingGrabber {
            let sp = NSEvent.mouseLocation
            let delta = NSPoint(x: sp.x - grabberLastScreenPt.x, y: sp.y - grabberLastScreenPt.y)
            grabberLastScreenPt = sp
            delegate?.keyboardViewDidDragFloating(deltaScreen: delta, ended: false)
            return
        }
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if contacts[mouseID] == nil { return }
        let pt = convert(event.locationInWindow, from: nil)
        handleContactMove(id: mouseID, to: pt)
    }

    override func mouseUp(with event: NSEvent) {
        if isDraggingGrabber {
            isDraggingGrabber = false
            delegate?.keyboardViewDidDragFloating(deltaScreen: .zero, ended: true)
            return
        }
        let mouseID = TouchContactID(mouseToken: mouseContactToken)
        if contacts[mouseID] == nil { return }
        handleContactUp(id: mouseID, cancelled: false)
    }

    // -------------------------------------------------------------------------
    // Core Zero-Delay 6KRO State Machine, Key Feedback & 2D Cursor Trackpad
    // -------------------------------------------------------------------------
    private func handleContactDown(id: TouchContactID, at pt: NSPoint, source: String) {
        // Stage 2 (P1): 2nd finger touch during active 2D Cursor Trackpad engages Shift Text Selection!
        if cursorTrackpadActive {
            cursorSelectingText = true
            cursorSelectFingerID = id
            soundEngine.play(.modifier)
            needsDisplay = true
            return
        }

        guard let cell = cellAt(pt) else { return }
        if case .spacer = cell.spec.role { return }
        let now = CACurrentMediaTime()

        // Stage 2 (P1): Zero-latency tactile iPadOS key-click sound on touch-down
        switch cell.spec.role {
        case .character, .space, .literalText, .quickTypeCandidate:
            soundEngine.play(.letter)
        case .backspace, .forwardDelete:
            soundEngine.play(.delete)
        default:
            soundEngine.play(.modifier)
        }

        if debugTouchLogging {
            opdKbdPerfLog(String(format: "[kbd-touch] down src=%@ key=%@ pt=(%.1f,%.1f) active=%d",
                                 source, cell.spec.id, pt.x, pt.y, contacts.count + 1))
        }

        // Drop any lingering queued cursor arrow steps so a fresh tap after cursor-mode
        // exit can never be split into a double keydown by an in-flight arrow pulse.
        quickTapQueue.removeAll { $0.isCursorStep }

        // Register crisp 3-frame visual press hold (~24 ms) so ultra-fast taps are visible
        // at 120 Hz while rapid same-key taps still show clean release/re-press transitions.
        visualHoldUntil[cell.spec.id] = now + Self.minVisualHoldSec
        visualHoldFrames[cell.spec.id] = cell.frame
        scheduleVisualHoldCleanup()

        var contact = ActiveContact(
            keyID: cell.spec.id,
            spec: cell.spec,
            cellFrame: cell.frame,
            startPoint: pt,
            currentPoint: pt,
            downTime: now,
            hidUsage: 0,
            hidExtraMods: 0,
            emittedPrimaryChar: false,
            usedModifierAsChord: false,
            didFlick: false,
            isPreviewingFlick: false,
            isCursorDrag: false,
            cursorAnchor: pt,
            cursorLastMoveTime: now,
            cursorAccumX: 0,
            cursorAccumY: 0,
            cursorEmitReadyAt: now,
            isShowingVariants: false,
            variantIndex: 0,
            longPressWork: nil,
            charAutoReleaseWork: nil,
            repeatTimer: nil
        )

        // If another finger is physically holding a modifier, mark it as used in a physical chord
        for (otherID, var other) in contacts {
            if case .modifier = other.spec.role {
                other.usedModifierAsChord = true
                contacts[otherID] = other
            }
        }

        switch cell.spec.role {
        case .character(let usage, let primaryShift, let label, let shiftedLabel, _, _, _, let variants):
            let nonShiftMods = effectiveAllMods() & ~OPDHidMod.shift
            let shiftNow = isShiftVisuallyEngaged()
            contact.hidUsage = usage
            contact.hidExtraMods = primaryShift ? OPDHidMod.shift : 0
            contact.emittedPrimaryChar = (nonShiftMods == 0)
            contacts[id] = contact
            flushHidKeyState()
            consumeOneShotModifiersAfterKey()

            // Show elevated iPadOS Key Callout preview above fingertip
            if !cursorTrackpadActive {
                let displayGlyph = shiftNow ? (shiftedLabel ?? label.uppercased()) : label
                showCallout(keyID: cell.spec.id, text: displayGlyph, isFlick: false, cellFrame: cell.frame)
            }
            if nonShiftMods == 0 {
                let chStr = shiftNow ? (shiftedLabel ?? label.uppercased()) : label
                typedContextBuffer.append(chStr)
                if typedContextBuffer.count > 64 { typedContextBuffer = String(typedContextBuffer.suffix(64)) }
                lastTypedWasWordChar = (label.first?.isLetter == true || label.first?.isNumber == true)
                delegate?.keyboardViewDidUpdateTypedContext(typedContextBuffer)
                if quickPathEnabled && currentLayer == .letters && contacts.count == 1 && label.count == 1 && label.first?.isLetter == true {
                    quickPathContactID = id
                    quickPathPoints = [pt]
                    quickPathVisitedKeys = [cell.spec.id]
                    quickPathActive = false
                }
            }

            // Auto-release character HID key after 120 ms while still held:
            //   - Preserves 0 ms Touch Down typing & full 6KRO multi-finger rollover
            //   - Prevents macOS Key Repeat ('gggg') and PressAndHold popups during long-press
            //   - Guarantees EXACTLY 1 emitted char so any-key cursor mode backspaces cleanly!
            if nonShiftMods == 0 {
                let relWork = DispatchWorkItem { [weak self] in
                    guard let self, var c = self.contacts[id], c.hidUsage != 0 else { return }
                    c.hidUsage = 0
                    c.hidExtraMods = 0
                    c.charAutoReleaseWork = nil
                    self.contacts[id] = c
                    self.flushHidKeyState()
                }
                contacts[id]?.charAutoReleaseWork = relWork
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.12, execute: relWork)
            }

            // Schedule long-press extended character variants bubble (440 ms stationary hold,
            // leaving 280..440 ms clean window for horizontal-slide 2D cursor trackpad entry)
            if !variants.isEmpty {
                let work = DispatchWorkItem { [weak self] in
                    guard let self, var c = self.contacts[id],
                          !c.didFlick, !c.isCursorDrag else { return }
                    c.isShowingVariants = true
                    c.variantIndex = 0
                    self.contacts[id] = c
                    self.hideCalloutImmediately()
                    self.delegate?.keyboardViewDidShowVariants(
                        variants,
                        selectedIndex: 0,
                        anchorRectInScreen: self.screenRect(forLocal: c.cellFrame)
                    )
                }
                contacts[id]?.longPressWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + 0.44, execute: work)
            }

        case .modifier(let bit, _, _):
            contacts[id] = contact
            flushHidKeyState()
            if bit == OPDHidMod.shift {
                needsDisplay = true
                return
            }

        case .capsLock:
            contact.hidUsage = OPDHidKey.capsLock
            contacts[id] = contact
            flushHidKeyState()

        case .backspace:
            contact.hidUsage = OPDHidKey.backspace
            contacts[id] = contact
            flushHidKeyState()
            scheduleAutoRepeat(for: id, usage: OPDHidKey.backspace)

        case .forwardDelete:
            contact.hidUsage = OPDHidKey.forwardDelete
            contacts[id] = contact
            flushHidKeyState()
            scheduleAutoRepeat(for: id, usage: OPDHidKey.forwardDelete)

        case .enter:
            contact.hidUsage = OPDHidKey.enter
            contacts[id] = contact
            flushHidKeyState()
            consumeOneShotModifiersAfterKey()
            typedContextBuffer.append("\n")
            lastTypedWasWordChar = false
            delegate?.keyboardViewDidUpdateTypedContext("")
            if enableAutoCapitalize && inputContextKind == .normal && currentLayer == .letters {
                stickyMods[OPDHidMod.shift] = .oneShot
                invalidateKeyplaneCache()
                needsDisplay = true
            }

        case .tab:
            contact.hidUsage = OPDHidKey.tab
            contacts[id] = contact
            flushHidKeyState()
            consumeOneShotModifiersAfterKey()

        case .arrow(let usage, _):
            contact.hidUsage = usage
            contacts[id] = contact
            flushHidKeyState()
            consumeOneShotModifiersAfterKey()
            scheduleAutoRepeat(for: id, usage: usage)

        case .space:
            // Space emits on Touch Up ONLY if not held for 2D cursor trackpad mode (~300 ms).
            // Matches iPadOS 1:1 — zero unwanted spaces when entering cursor trackpad mode.
            contacts[id] = contact
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id], !c.isCursorDrag else { return }
                self.enterCursorTrackpadMode(id: id, triggerKind: "space", erasePrimaryChar: false)
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.30, execute: work)

        case .globe:
            contacts[id] = contact
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id] else { return }
                self.contacts[id]?.didFlick = true // suppress short-tap cycle on release
                self.delegate?.keyboardViewDidRequestGlobePicker(
                    anchorRectInScreen: self.screenRect(forLocal: c.cellFrame)
                )
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)

        case .dismiss:
            contacts[id] = contact
            let work = DispatchWorkItem { [weak self] in
                guard let self, let c = self.contacts[id] else { return }
                self.contacts[id]?.didFlick = true // suppress dismiss on release
                self.delegate?.keyboardViewDidRequestModeMenu(
                    anchorRectInScreen: self.screenRect(forLocal: c.cellFrame)
                )
            }
            contacts[id]?.longPressWork = work
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)

        case .layerSwitch(let target, _):
            contacts[id] = contact
            currentLayer = target

        case .shortcutPage(let page):
            contacts[id] = contact
            shortcutPage = page

        case .emoji:
            contacts[id] = contact
            delegate?.keyboardViewDidRequestEmoji()

        case .comboDeck:
            contacts[id] = contact
            delegate?.keyboardViewDidRequestComboDeck(anchorRectInScreen: screenRect(forLocal: cell.frame))

        case .dictation:
            contacts[id] = contact
            delegate?.keyboardViewDidRequestDictation()

        case .quickTypeCandidate(_, let text):
            contacts[id] = contact
            if !text.isEmpty {
                delegate?.keyboardViewDidSelectQuickType(candidate: text)
            }

        case .literalText(let str):
            contacts[id] = contact
            delegate?.keyboardViewDidTypeUnicodeText(str)
            typedContextBuffer.append(str)
            delegate?.keyboardViewDidUpdateTypedContext(typedContextBuffer)

        case .spacer:
            return

        case .combo(let mods, let usage, _, _):
            contact.hidUsage = usage
            contact.hidExtraMods = mods
            contacts[id] = contact
            flushHidKeyState()
            consumeOneShotModifiersAfterKey()
        }

        // Localized dirty-rect invalidation (~60x less CPU draw work during rapid tapping!)
        invalidateKeyRect(cell.frame)
    }

    private func enterCursorTrackpadMode(id: TouchContactID, triggerKind: String, erasePrimaryChar: Bool) {
        guard var c = contacts[id], !c.isCursorDrag else { return }
        let now = CACurrentMediaTime()

        c.longPressWork?.cancel()
        c.longPressWork = nil
        c.charAutoReleaseWork?.cancel()
        c.charAutoReleaseWork = nil
        c.isShowingVariants = false
        c.isPreviewingFlick = false
        c.isCursorDrag = true
        c.cursorAnchor = c.currentPoint
        c.cursorLastMoveTime = now
        c.cursorAccumX = 0
        c.cursorAccumY = 0
        c.cursorEmitReadyAt = erasePrimaryChar ? (now + 0.024) : now

        hideCalloutImmediately()
        delegate?.keyboardViewDidHideVariants()

        if erasePrimaryChar {
            c.hidUsage = 0
            c.hidExtraMods = 0
            c.emittedPrimaryChar = false
            contacts[id] = c
            flushHidKeyState()
            enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace)
        } else {
            contacts[id] = c
        }

        cursorTrackpadActive = true
        cursorTriggerLabel = triggerKind
        cursorLastDir = 0
        cursorStepsEmitted = 0
        opdKbdPerfLog("[kbd-cursor] enter trigger=\(triggerKind) erase=\(erasePrimaryChar ? 1 : 0)")
        needsDisplay = true
    }

    private func handleContactMove(id: TouchContactID, to pt: NSPoint) {
        guard var c = contacts[id] else { return }
        let now = CACurrentMediaTime()
        c.currentPoint = pt

        // 1. Active 2D Cursor Trackpad Mode (Spacebar OR Any-Key Long-Press + Horizontal Slide)
        if c.isCursorDrag {
            let fdx = pt.x - c.cursorAnchor.x
            var fdy = pt.y - c.cursorAnchor.y
            let dt = max(now - c.cursorLastMoveTime, 0.006)
            c.cursorAnchor = pt
            c.cursorLastMoveTime = now

            // Gentle horizontal anti-wobble: tiny vertical tremor during horizontal glide doesn't jump lines
            if abs(fdx) > abs(fdy) * 3.0 {
                fdy *= 0.25
            }

            // Smooth velocity curve: 1.0x surgical precision at slow speed, up to 2.2x on fast sweeps
            let speed = hypot(fdx, fdy) / dt
            let gain = 1.0 + min(max((speed - 180.0) / 520.0, 0.0), 1.2)
            c.cursorAccumX += fdx * gain
            c.cursorAccumY += fdy * gain

            if now >= c.cursorEmitReadyAt {
                let stepX: CGFloat = 11.0
                let stepY: CGFloat = 18.0
                let mods = effectiveStickyMods() | (cursorSelectingText ? OPDHidMod.shift : 0)
                var emitted = 0
                var dirChanged = false

                while abs(c.cursorAccumX) >= stepX && emitted < 4 {
                    let right = c.cursorAccumX > 0
                    let usage = right ? OPDHidKey.rightArrow : OPDHidKey.leftArrow
                    enqueueQuickTap(mods: mods, usage: usage, isCursorStep: true)
                    c.cursorAccumX += right ? -stepX : stepX
                    cursorStepsEmitted += 1
                    if cursorLastDir != usage {
                        cursorLastDir = usage
                        dirChanged = true
                    }
                    emitted += 1
                }
                while abs(c.cursorAccumY) >= stepY && emitted < 4 {
                    let down = c.cursorAccumY > 0
                    let usage = down ? OPDHidKey.downArrow : OPDHidKey.upArrow
                    enqueueQuickTap(mods: mods, usage: usage, isCursorStep: true)
                    c.cursorAccumY += down ? -stepY : stepY
                    cursorStepsEmitted += 1
                    if cursorLastDir != usage {
                        cursorLastDir = usage
                        dirChanged = true
                    }
                    emitted += 1
                }
                if dirChanged {
                    needsDisplay = true
                }
            }
            contacts[id] = c
            return
        }

        // 2. Long-press Extended Variants selection scrub
        if c.isShowingVariants,
           case .character(_, _, _, _, _, _, _, let variants) = c.spec.role,
           !variants.isEmpty {
            let relX = pt.x - c.startPoint.x
            let idx = max(0, min(variants.count - 1, Int(floor((relX + 22) / 40.0))))
            if idx != c.variantIndex {
                c.variantIndex = idx
                contacts[id] = c
                delegate?.keyboardViewDidShowVariants(
                    variants,
                    selectedIndex: idx,
                    anchorRectInScreen: screenRect(forLocal: c.cellFrame)
                )
            } else {
                contacts[id] = c
            }
            return
        }

        let rawDx = pt.x - c.startPoint.x
        let rawDy = pt.y - c.startPoint.y
        let absDx = abs(rawDx)
        let absDy = abs(rawDy)
        let elapsed = now - c.downTime

        // Stage 3 (P2): QuickPath continuous swipe-to-type tracking across letter keys
        if quickPathEnabled && quickPathContactID == id && contacts.count == 1 && !c.didFlick && !c.isShowingVariants {
            if let lastPt = quickPathPoints.last, hypot(pt.x - lastPt.x, pt.y - lastPt.y) >= 4.0 {
                quickPathPoints.append(pt)
                if let hovered = cellAt(pt), case .character(_, _, let hl, _, _, _, _, _) = hovered.spec.role,
                   hl.count == 1 && hl.first?.isLetter == true {
                    quickPathVisitedKeys.insert(hovered.spec.id)
                }
                if !quickPathActive && quickPathVisitedKeys.count >= 2 && hypot(rawDx, rawDy) >= 34.0 && !(rawDy >= 16 && rawDy > absDx * 1.2) {
                    quickPathActive = true
                    c.longPressWork?.cancel()
                    c.longPressWork = nil
                    hideCalloutImmediately()
                }
                if quickPathActive {
                    contacts[id] = c
                    needsDisplay = true
                    return
                }
            }
        }

        // 3. Spacebar early horizontal glide OR Any-Key Long-Press (>= 280 ms) + Horizontal Slide -> 2D Cursor Trackpad
        //    - Spacebar: stationary hold >= 300 ms enters via longPressWork; starting a horizontal slide >= 200 ms ALSO enters!
        //    - Character keys: single-finger hold >= 280 ms AND clear horizontal dominance (|dx| >= 14 && |dx| > |dy|*1.35)
        //      (excludes Backspace/Arrows/Modifiers/Globe/Dismiss/Enter/Tab; holding still NEVER false-triggers)
        if c.spec.role == .space, contacts.count == 1 {
            if elapsed >= 0.20 && absDx >= 14 && absDx > absDy * 1.2 {
                contacts[id] = c
                enterCursorTrackpadMode(id: id, triggerKind: "space", erasePrimaryChar: false)
                return
            }
        } else if case .character = c.spec.role,
                  !c.didFlick,
                  contacts.count == 1,
                  (effectiveAllMods() & ~OPDHidMod.shift) == 0 {
            // Cancel pending variants bubble as soon as clear horizontal slide begins
            if elapsed >= 0.18 && absDx >= 10 && absDx > absDy * 1.3 {
                c.longPressWork?.cancel()
                c.longPressWork = nil
            }
            if elapsed >= 0.28 && absDx >= 14 && absDx > absDy * 1.35 {
                contacts[id] = c
                enterCursorTrackpadMode(id: id, triggerKind: "key:\(c.keyID)", erasePrimaryChar: c.emittedPrimaryChar)
                return
            }
        }

        // 4. iPadOS Key Flicks: downward swipe >= 20 pt within 320 ms on letter key replaces primary char with flick char
        if !c.didFlick,
           case .character(_, _, let label, let shiftedLabel, let flickLabel, let flickUsage?, let flickShift, _) = c.spec.role,
           effectiveStickyMods() == 0,
           elapsed <= 0.32 {
            if rawDy >= 20 && rawDy > absDx * 1.25 {
                c.didFlick = true
                c.isPreviewingFlick = true
                c.longPressWork?.cancel()
                c.longPressWork = nil
                c.charAutoReleaseWork?.cancel()
                c.charAutoReleaseWork = nil
                c.hidUsage = 0
                c.hidExtraMods = 0
                c.emittedPrimaryChar = false
                contacts[id] = c
                flushHidKeyState()
                enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace)
                enqueueQuickTap(mods: flickShift ? OPDHidMod.shift : 0, usage: flickUsage)
                if let fl = flickLabel, !fl.isEmpty {
                    showCallout(keyID: c.keyID, text: fl, isFlick: true, cellFrame: c.cellFrame)
                }
                invalidateKeyRect(c.cellFrame)
                return
            } else if rawDy >= 10 && rawDy > absDx * 1.1, let fl = flickLabel, !fl.isEmpty {
                // Live flick preview in Key Callout before crossing 20 pt commit threshold
                if !c.isPreviewingFlick {
                    c.isPreviewingFlick = true
                    showCallout(keyID: c.keyID, text: fl, isFlick: true, cellFrame: c.cellFrame)
                }
            } else if c.isPreviewingFlick && rawDy < 8 {
                c.isPreviewingFlick = false
                let glyph = isShiftVisuallyEngaged() ? (shiftedLabel ?? label.uppercased()) : label
                showCallout(keyID: c.keyID, text: glyph, isFlick: false, cellFrame: c.cellFrame)
            }
        }

        // Cancel pending stationary long-press (variants / globe / dismiss) if finger drifted far away.
        // For Spacebar, only cancel on clear vertical leave so horizontal glide smoothly enters cursor mode.
        if c.spec.role == .space {
            if absDy > 30 {
                c.longPressWork?.cancel()
                c.longPressWork = nil
            }
        } else if hypot(rawDx, rawDy) > 16 {
            c.longPressWork?.cancel()
            c.longPressWork = nil
        }

        contacts[id] = c
    }

    private func handleContactUp(id: TouchContactID, cancelled: Bool) {
        if cursorSelectFingerID == id {
            cursorSelectFingerID = nil
            cursorSelectingText = false
            needsDisplay = true
            return
        }

        // Stage 3 (P2): Finalize QuickPath continuous swipe-to-type word on finger lift
        if quickPathContactID == id {
            let wasQP = quickPathActive
            let pathCopy = quickPathPoints
            quickPathContactID = nil
            quickPathActive = false
            quickPathPoints.removeAll(keepingCapacity: true)
            quickPathVisitedKeys.removeAll(keepingCapacity: true)
            if wasQP && !cancelled {
                if let c = contacts.removeValue(forKey: id) {
                    c.longPressWork?.cancel()
                    c.charAutoReleaseWork?.cancel()
                    c.repeatTimer?.invalidate()
                    flushHidKeyState()
                    let letterKeys = engineKeyRects.filter { $0.isLetter }
                    let cands = OPDQuickPathDecoder.decode(path: pathCopy, letterKeys: letterKeys, maxResults: 3)
                    if let best = cands.first {
                        if c.emittedPrimaryChar {
                            enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace)
                            if !typedContextBuffer.isEmpty { typedContextBuffer.removeLast() }
                        }
                        let finalWord = isShiftVisuallyEngaged() ? best.prefix(1).uppercased() + best.dropFirst() : best
                        consumeOneShotModifiersAfterKey()
                        delegate?.keyboardViewDidTypeUnicodeText(finalWord + " ")
                        typedContextBuffer.append(finalWord + " ")
                        quickTypeCandidates = cands
                        delegate?.keyboardViewDidUpdateTypedContext(typedContextBuffer)
                    }
                    needsDisplay = true
                    return
                }
            }
        }

        guard let c = contacts.removeValue(forKey: id) else { return }
        c.longPressWork?.cancel()
        c.charAutoReleaseWork?.cancel()
        c.repeatTimer?.invalidate()

        if debugTouchLogging {
            opdKbdPerfLog(String(format: "[kbd-touch] up key=%@ cancel=%d cursor=%d dur=%.0fms",
                                 c.keyID, cancelled ? 1 : 0, c.isCursorDrag ? 1 : 0,
                                 (CACurrentMediaTime() - c.downTime) * 1000.0))
        }

        if c.isCursorDrag {
            let steps = cursorStepsEmitted
            let trig = cursorTriggerLabel
            cursorTrackpadActive = false
            cursorSelectingText = false
            cursorSelectFingerID = nil
            cursorTriggerLabel = ""
            cursorLastDir = 0
            cursorStepsEmitted = 0
            quickTapQueue.removeAll { $0.isCursorStep }
            opdKbdPerfLog("[kbd-cursor] exit trigger=\(trig) steps=\(steps)")
            flushHidKeyState()
            needsDisplay = true
            return
        }

        if c.isShowingVariants {
            delegate?.keyboardViewDidHideVariants()
            if !cancelled,
               case .character(_, _, _, _, _, _, _, let variants) = c.spec.role,
               c.variantIndex >= 0 && c.variantIndex < variants.count {
                let chosen = variants[c.variantIndex]
                flushHidKeyState()
                if c.emittedPrimaryChar {
                    enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace)
                }
                if let uni = chosen.unicodeText, chosen.usage == 0 {
                    delegate?.keyboardViewDidTypeUnicodeText(uni)
                } else {
                    enqueueQuickTap(mods: chosen.mods, usage: chosen.usage)
                }
                needsDisplay = true
                return
            }
        }

        // Schedule callout dismissal honoring minimum visual press hold so quick taps remain visible
        if activeCalloutKeyID == c.keyID {
            let now = CACurrentMediaTime()
            let holdUntil = visualHoldUntil[c.keyID] ?? now
            let remaining = max(holdUntil - now, c.didFlick ? 0.085 : 0.0)
            if remaining > 0.004 {
                calloutHideWork?.cancel()
                let keyBeingReleased = c.keyID
                let work = DispatchWorkItem { [weak self] in
                    guard let self, self.activeCalloutKeyID == keyBeingReleased else { return }
                    self.activeCalloutKeyID = nil
                    self.delegate?.keyboardViewDidHideCallout()
                }
                calloutHideWork = work
                DispatchQueue.main.asyncAfter(deadline: .now() + remaining, execute: work)
            } else {
                hideCalloutImmediately()
            }
        }

        var needFullRedraw = false
        if !cancelled {
            switch c.spec.role {
            case .modifier(let bit, _, _):
                if bit == OPDHidMod.shift {
                    needFullRedraw = true
                }
                // If NOT held as physical chord with another key, toggle 3-state sticky (off -> oneShot -> locked -> off)
                if !c.usedModifierAsChord {
                    let now = CACurrentMediaTime()
                    let cur = stickyMods[bit] ?? .off
                    let prevTap = lastModifierTapTime[bit] ?? 0
                    if cur == .off {
                        stickyMods[bit] = .oneShot
                    } else if cur == .oneShot && (now - prevTap) <= 0.36 {
                        stickyMods[bit] = .locked
                    } else {
                        stickyMods[bit] = .off
                    }
                    lastModifierTapTime[bit] = now
                }
            case .space:
                // Emit Space cleanly on release (never triggers when held for cursor trackpad)
                // Stage 2 (P1): Double-Space Period (". ") + Auto-Capitalize + 123->ABC Auto-Return
                let now = CACurrentMediaTime()
                let sticky = effectiveAllMods()
                if enableDoubleSpacePeriod && sticky == 0 && lastTypedWasWordChar &&
                   (now - lastSpaceReleaseTime) <= 0.42 && typedContextBuffer.hasSuffix(" ") {
                    enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace)
                    enqueueQuickTap(mods: 0, usage: OPDHidKey.period)
                    enqueueQuickTap(mods: 0, usage: OPDHidKey.space)
                    lastSpaceReleaseTime = 0
                    lastTypedWasWordChar = false
                    typedContextBuffer.removeLast()
                    typedContextBuffer.append(". ")
                    if enableAutoCapitalize && inputContextKind == .normal && currentLayer == .letters {
                        stickyMods[OPDHidMod.shift] = .oneShot
                        needFullRedraw = true
                    }
                } else {
                    enqueueQuickTap(mods: sticky, usage: OPDHidKey.space)
                    consumeOneShotModifiersAfterKey()
                    lastSpaceReleaseTime = now
                    typedContextBuffer.append(" ")
                    if currentLayer != .letters {
                        currentLayer = .letters
                        needFullRedraw = true
                    }
                }
                delegate?.keyboardViewDidUpdateTypedContext(typedContextBuffer)
            case .globe:
                if !c.didFlick {
                    delegate?.keyboardViewDidRequestGlobeTap()
                }
            case .dismiss:
                if !c.didFlick {
                    delegate?.keyboardViewDidRequestDismiss()
                }
            default:
                break
            }
        }

        flushHidKeyState()
        if needFullRedraw {
            needsDisplay = true
        } else {
            invalidateKeyRect(c.cellFrame)
        }
    }

    // -------------------------------------------------------------------------
    // Visual Hold & Callout Helpers (Zero Idle Timers, Localized Dirty Rects)
    // -------------------------------------------------------------------------
    private func scheduleVisualHoldCleanup() {
        let now = CACurrentMediaTime()
        let expiredNow = visualHoldUntil.filter { $0.value <= now }.map { $0.key }
        for kid in expiredNow {
            visualHoldUntil.removeValue(forKey: kid)
            if let rect = visualHoldFrames.removeValue(forKey: kid) {
                invalidateKeyRect(rect)
            }
        }
        visualHoldCleanupWork?.cancel()
        visualHoldCleanupWork = nil
        guard let earliest = visualHoldUntil.values.min() else { return }
        let delay = max(earliest - now + 0.002, 0.006)
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            let t = CACurrentMediaTime()
            let expired = self.visualHoldUntil.filter { $0.value <= t }.map { $0.key }
            for kid in expired {
                self.visualHoldUntil.removeValue(forKey: kid)
                if let rect = self.visualHoldFrames.removeValue(forKey: kid) {
                    self.invalidateKeyRect(rect)
                } else {
                    self.invalidateKeyID(kid)
                }
            }
            if !self.visualHoldUntil.isEmpty {
                self.scheduleVisualHoldCleanup()
            } else {
                self.visualHoldCleanupWork = nil
            }
        }
        visualHoldCleanupWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + delay, execute: work)
    }

    private func showCallout(keyID: String, text: String, isFlick: Bool, cellFrame: NSRect) {
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = keyID
        delegate?.keyboardViewDidShowCallout(
            text: text,
            isFlick: isFlick,
            anchorRectInScreen: screenRect(forLocal: cellFrame)
        )
    }

    private func hideCalloutImmediately() {
        calloutHideWork?.cancel()
        calloutHideWork = nil
        activeCalloutKeyID = nil
        delegate?.keyboardViewDidHideCallout()
    }

    private func scheduleAutoRepeat(for id: TouchContactID, usage: UInt8) {
        let downStart = contacts[id]?.downTime ?? CACurrentMediaTime()
        let work = DispatchWorkItem { [weak self] in
            guard let self, self.contacts[id] != nil else { return }
            var wordTickToggle = false
            let timer = Timer.scheduledTimer(withTimeInterval: 0.055, repeats: true) { [weak self] t in
                Task { @MainActor [weak self] in
                    guard let self, self.contacts[id] != nil else {
                        t.invalidate()
                        return
                    }
                    // Stage 2 (P1): iPadOS Smart Backspace Acceleration — after 1.2s continuous hold,
                    // switch from char-by-char deletion to word-by-word deletion (Opt+Backspace @ ~110ms)!
                    if usage == OPDHidKey.backspace && (CACurrentMediaTime() - downStart) >= 1.20 {
                        wordTickToggle.toggle()
                        if wordTickToggle {
                            self.enqueueQuickTap(mods: self.effectiveAllMods() | OPDHidMod.opt, usage: usage)
                            self.soundEngine.play(.delete)
                        }
                    } else {
                        self.enqueueQuickTap(mods: self.effectiveAllMods(), usage: usage)
                    }
                }
            }
            self.contacts[id]?.repeatTimer = timer
        }
        contacts[id]?.longPressWork = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.36, execute: work)
    }

    private func effectiveStickyMods() -> UInt8 {
        var m: UInt8 = 0
        for (bit, st) in stickyMods where st != .off {
            m |= bit
        }
        return m
    }

    private func effectiveAllMods() -> UInt8 {
        var m = effectiveStickyMods()
        for (_, c) in contacts {
            m |= c.hidExtraMods
            if case .modifier(let bit, _, _) = c.spec.role {
                m |= bit
            }
        }
        return m
    }

    private func isShiftVisuallyEngaged() -> Bool {
        if (stickyMods[OPDHidMod.shift] ?? .off) != .off || isCapsLockOn { return true }
        return contacts.values.contains {
            if case .modifier(let b, _, _) = $0.spec.role, b == OPDHidMod.shift { return true }
            return false
        }
    }

    private func consumeOneShotModifiersAfterKey() {
        var changed = false
        for (bit, st) in stickyMods where st == .oneShot {
            stickyMods[bit] = .off
            changed = true
        }
        if changed { needsDisplay = true }
    }

    private func flushHidKeyState() {
        var keys: [UInt8] = []
        var mods = effectiveStickyMods()
        for (_, c) in contacts {
            mods |= c.hidExtraMods
            if case .modifier(let bit, _, _) = c.spec.role {
                mods |= bit
            }
            if c.hidUsage != 0 && !keys.contains(c.hidUsage) && keys.count < 6 {
                keys.append(c.hidUsage)
            }
        }
        // Only send physical key/modifier state (don't hold sticky mods down in kernel while idle!)
        let physicalActive = !keys.isEmpty || contacts.values.contains {
            if case .modifier = $0.spec.role { return true }
            return false
        }
        if physicalActive {
            keys.withUnsafeBufferPointer { ptr in
                _ = bridge?.sendKeyStateMods(mods, keys: ptr.baseAddress, count: UInt32(ptr.count))
            }
            ensureHeartbeatRunning()
        } else {
            _ = bridge?.clearAllKeys()
            stopHeartbeat()
        }
    }

    /// Serialized pulse queue for Backspace, Key Flicks, Space, Auto-Repeat, and 2D Cursor Arrows.
    /// Stage 1 (P0): Cap pending cursor steps (<= 3) to prevent overrun lag & run at 9 ms (~111 Hz) cadence.
    private func enqueueQuickTap(mods: UInt8, usage: UInt8, isCursorStep: Bool = false) {
        if isCursorStep {
            let pendingCursor = quickTapQueue.filter { $0.isCursorStep }.count
            if pendingCursor >= 3 {
                if let firstIdx = quickTapQueue.firstIndex(where: { $0.isCursorStep }) {
                    quickTapQueue.remove(at: firstIdx)
                }
            }
        }
        quickTapQueue.append(QueuedTap(mods: mods, usage: usage, isCursorStep: isCursorStep))
        if !quickTapDraining {
            drainNextQuickTap()
        }
    }

    private func drainNextQuickTap() {
        guard !quickTapQueue.isEmpty else {
            quickTapDraining = false
            return
        }
        quickTapDraining = true
        let next = quickTapQueue.removeFirst()
        let k: [UInt8] = [next.usage]
        k.withUnsafeBufferPointer { ptr in
            _ = bridge?.sendKeyStateMods(next.mods, keys: ptr.baseAddress, count: 1)
        }
        let holdDelay = next.isCursorStep ? 0.005 : 0.006
        let gapDelay  = next.isCursorStep ? 0.004 : 0.004
        DispatchQueue.main.asyncAfter(deadline: .now() + holdDelay) { [weak self] in
            guard let self else { return }
            self.flushHidKeyState()
            if self.quickTapQueue.isEmpty {
                self.quickTapDraining = false
            } else {
                DispatchQueue.main.asyncAfter(deadline: .now() + gapDelay) { [weak self] in
                    self?.drainNextQuickTap()
                }
            }
        }
    }

    private func ensureHeartbeatRunning() {
        guard watchdogHeartbeatTimer == nil else { return }
        // Renews kernel 3000 ms watchdog ONLY while a key is physically held down (0 idle wakeups!)
        watchdogHeartbeatTimer = Timer.scheduledTimer(withTimeInterval: 1.5, repeats: true) { [weak self] _ in
            Task { @MainActor [weak self] in
                guard let self else { return }
                if self.contacts.isEmpty {
                    self.stopHeartbeat()
                } else {
                    self.flushHidKeyState()
                }
            }
        }
    }

    private func stopHeartbeat() {
        watchdogHeartbeatTimer?.invalidate()
        watchdogHeartbeatTimer = nil
    }

    private func screenPoint(forLocal pt: NSPoint) -> NSPoint {
        guard let win = window else { return pt }
        let wp = convert(pt, to: nil)
        return win.convertPoint(toScreen: wp)
    }

    private func screenRect(forLocal rect: NSRect) -> NSRect {
        guard let win = window else { return rect }
        let wr = convert(rect, to: nil)
        return win.convertToScreen(wr)
    }

    // -------------------------------------------------------------------------
    // Stage 1 (P0): UIKBKeyplaneView-style Pre-Cached Keyplane + Incremental Key Redraw
    // Static unpressed keyboard is rendered once into a Retina CGImage; active keypresses
    // only blit the cached plane + paint the 1-2 pressed/flicking keys (<0.15 ms @ 120 Hz).
    // -------------------------------------------------------------------------
    override func draw(_ dirtyRect: NSRect) {
        guard let ctx = NSGraphicsContext.current?.cgContext else { return }
        ctx.setAllowsAntialiasing(true)
        ctx.setShouldAntialias(true)
        ctx.setShouldSmoothFonts(true)

        let now = CACurrentMediaTime()
        var pressedIDs = Set<String>()
        pressedIDs.reserveCapacity(8)
        var flickedIDs = Set<String>()
        for (_, c) in contacts {
            pressedIDs.insert(c.keyID)
            if c.didFlick || c.isPreviewingFlick { flickedIDs.insert(c.keyID) }
        }
        for (kid, expiry) in visualHoldUntil where expiry > now {
            pressedIDs.insert(kid)
        }
        let shiftEngaged = isShiftVisuallyEngaged()

        if let baseImg = ensureStaticKeyplaneCache(shiftEngaged: shiftEngaged) {
            // Blit pre-rendered static keyplane in 1 GPU-backed draw (compensate for flipped view)
            ctx.saveGState()
            ctx.translateBy(x: 0, y: bounds.height)
            ctx.scaleBy(x: 1.0, y: -1.0)
            ctx.draw(baseImg, in: bounds)
            ctx.restoreGState()

            // Incrementally overdraw ONLY the 1-2 active pressed/flicking keys!
            if !cursorTrackpadActive && (!pressedIDs.isEmpty || !flickedIDs.isEmpty) {
                for cell in cells {
                    let isPressed = pressedIDs.contains(cell.spec.id)
                    let isFlicking = flickedIDs.contains(cell.spec.id)
                    if !isPressed && !isFlicking { continue }
                    if !cell.frame.insetBy(dx: -3.0, dy: -3.0).intersects(dirtyRect) { continue }
                    // Clear behind active keycap before painting pressed state cleanly
                    ctx.saveGState()
                    ctx.setBlendMode(.clear)
                    ctx.fill(cell.frame.insetBy(dx: -1.5, dy: -1.5))
                    ctx.restoreGState()
                    drawKeyCell(cell, isPressed: isPressed, isFlicking: isFlicking, shiftEngaged: shiftEngaged, in: ctx)
                }
            }
        } else {
            for cell in cells {
                if !cell.frame.insetBy(dx: -3.0, dy: -3.0).intersects(dirtyRect) { continue }
                let isPressed = !cursorTrackpadActive && pressedIDs.contains(cell.spec.id)
                let isFlicking = !cursorTrackpadActive && flickedIDs.contains(cell.spec.id)
                drawKeyCell(cell, isPressed: isPressed, isFlicking: isFlicking, shiftEngaged: shiftEngaged, in: ctx)
            }
            if isCompactFloating && !grabberRect.isEmpty {
                let gw: CGFloat = 46
                let gh: CGFloat = 4.5
                let gr = NSRect(x: (bounds.width - gw) * 0.5, y: grabberRect.midY - gh * 0.5, width: gw, height: gh)
                let path = NSBezierPath(roundedRect: gr, xRadius: gh * 0.5, yRadius: gh * 0.5)
                (isDarkAppearance ? NSColor.white.withAlphaComponent(0.38) : NSColor.black.withAlphaComponent(0.24)).setFill()
                path.fill()
            }
        }

        // Centered iPadOS 2D Cursor Trackpad Overlay HUD when cursor mode is active
        if cursorTrackpadActive {
            drawCursorTrackpadHUD(in: ctx)
        }

        // Stage 3 (P2): QuickPath continuous swipe-to-type translucent ink trail
        if quickPathActive && quickPathPoints.count >= 2 {
            ctx.saveGState()
            let trail = NSBezierPath()
            trail.lineCapStyle = .round
            trail.lineJoinStyle = .round
            trail.lineWidth = 6.0
            trail.move(to: quickPathPoints[0])
            for pt in quickPathPoints.dropFirst() {
                trail.line(to: pt)
            }
            NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.58).setStroke()
            trail.stroke()
            ctx.restoreGState()
        }
    }

    private func drawCursorTrackpadHUD(in ctx: CGContext) {
        let pillW: CGFloat = isCompactFloating ? 204 : 244
        let pillH: CGFloat = isCompactFloating ? 40 : 46
        let pr = NSRect(
            x: round((bounds.width - pillW) * 0.5),
            y: round((bounds.height - pillH) * 0.52),
            width: pillW,
            height: pillH
        )
        let path = NSBezierPath(roundedRect: pr, xRadius: pillH * 0.5, yRadius: pillH * 0.5)

        ctx.saveGState()
        let shadow = NSShadow()
        shadow.shadowColor = NSColor.black.withAlphaComponent(isDarkAppearance ? 0.45 : 0.22)
        shadow.shadowBlurRadius = 10
        shadow.shadowOffset = NSSize(width: 0, height: -2)
        shadow.set()

        let bg = isDarkAppearance
            ? NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.88)
            : NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.92)
        bg.setFill()
        path.fill()
        ctx.restoreGState()

        NSColor.white.withAlphaComponent(0.38).setStroke()
        path.lineWidth = 0.8
        path.stroke()

        // Icon + label + directional chevron indicator
        let dirSym: String
        switch cursorLastDir {
        case OPDHidKey.leftArrow:  dirSym = "arrow.left"
        case OPDHidKey.rightArrow: dirSym = "arrow.right"
        case OPDHidKey.upArrow:    dirSym = "arrow.up"
        case OPDHidKey.downArrow:  dirSym = "arrow.down"
        default:                   dirSym = "hand.draw"
        }

        let iconRect = NSRect(x: pr.minX + 14, y: pr.minY, width: 20, height: pr.height)
        drawSFSymbol(dirSym, pointSize: isCompactFloating ? 13.5 : 15, weight: .semibold, in: iconRect, color: .white, ctx: ctx)

        let textRect = NSRect(x: pr.minX + 36, y: pr.minY, width: pr.width - 46, height: pr.height)
        let font = NSFont.systemFont(ofSize: isCompactFloating ? 12 : 13.5, weight: .semibold)
        let hudText = cursorSelectingText ? "光标选区 · 拖动选择文本" : "光标触控板 · 上下左右滑动"
        drawCenteredText(hudText, in: textRect, font: font, color: .white)
    }

    private func drawKeyCell(
        _ cell: OPDKeyCell,
        isPressed: Bool,
        isFlicking: Bool,
        shiftEngaged: Bool,
        in ctx: CGContext
    ) {
        if case .spacer = cell.spec.role { return }
        // Subtle tactile press depress (+0.75 pt) when pressed
        let baseRect = cell.frame
        let r = isPressed ? baseRect.offsetBy(dx: 0, dy: 0.75) : baseRect
        let corner: CGFloat = (cell.spec.style == .shortcut) ? 8.5 : (isCompactFloating ? 6.5 : 8.5)
        let dimAll = cursorTrackpadActive

        // Determine active/highlighted state (sticky modifiers, caps lock, active shortcut page)
        var modState: OPDModifierStickyState = .off
        var isActiveAccent = false
        if !dimAll {
            switch cell.spec.role {
            case .modifier(let bit, _, _):
                modState = stickyMods[bit] ?? .off
                isActiveAccent = (modState != .off)
            case .capsLock:
                isActiveAccent = isCapsLockOn
            case .shortcutPage(let p):
                isActiveAccent = (p == shortcutPage)
            default:
                break
            }
        }

        // 1. Keycap Fill & Bottom Edge Shadow (High-Contrast iPadOS 26/27 Light & Dark Liquid Glass)
        let bgColor: NSColor
        let fgColor: NSColor
        let secColor: NSColor

        if dimAll {
            // Uniform sleek dimmed blank trackpad surface across the entire keyboard
            if isDarkAppearance {
                bgColor = NSColor.white.withAlphaComponent(cell.spec.style == .shortcut ? 0.05 : 0.09)
                fgColor = NSColor.white.withAlphaComponent(0.14)
                secColor = NSColor.white.withAlphaComponent(0.06)
            } else {
                bgColor = NSColor.white.withAlphaComponent(cell.spec.style == .shortcut ? 0.24 : 0.36)
                fgColor = NSColor(calibratedWhite: 0.15, alpha: 0.14)
                secColor = NSColor(calibratedWhite: 0.30, alpha: 0.08)
            }
        } else if isActiveAccent {
            bgColor = NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: isPressed ? 1.0 : 0.90)
            fgColor = .white
            secColor = NSColor.white.withAlphaComponent(0.84)
        } else if cell.spec.style == .accent {
            if isDarkAppearance {
                bgColor = isPressed
                    ? NSColor(calibratedRed: 0.24, green: 0.66, blue: 1.0, alpha: 1.0)
                    : NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.84)
            } else {
                bgColor = isPressed
                    ? NSColor(calibratedRed: 0.02, green: 0.38, blue: 0.86, alpha: 1.0)
                    : NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.92)
            }
            fgColor = .white
            secColor = NSColor.white.withAlphaComponent(0.78)
        } else if isDarkAppearance {
            switch cell.spec.style {
            case .standard, .spacebar:
                bgColor = isPressed
                    ? NSColor.white.withAlphaComponent(0.62)
                    : NSColor.white.withAlphaComponent(0.24)
            case .function:
                bgColor = isPressed
                    ? NSColor.white.withAlphaComponent(0.48)
                    : NSColor.white.withAlphaComponent(0.13)
            case .shortcut:
                bgColor = isPressed
                    ? NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.78)
                    : NSColor.white.withAlphaComponent(0.12)
            case .accent:
                bgColor = NSColor.systemBlue
            }
            fgColor = isPressed ? .white : NSColor.white.withAlphaComponent(0.96)
            secColor = NSColor.white.withAlphaComponent(isPressed ? 0.80 : 0.52)
        } else {
            // Light Mode: bright white floating keycaps + unmistakable cool-blue pressed contrast
            switch cell.spec.style {
            case .standard, .spacebar:
                bgColor = isPressed
                    ? NSColor(calibratedRed: 0.72, green: 0.76, blue: 0.84, alpha: 0.98)
                    : NSColor.white.withAlphaComponent(0.95)
            case .function:
                // Classic iPadOS inversion: cool silver function key flashes bright white when pressed
                bgColor = isPressed
                    ? NSColor.white.withAlphaComponent(0.99)
                    : NSColor(calibratedRed: 0.68, green: 0.71, blue: 0.76, alpha: 0.60)
            case .shortcut:
                bgColor = isPressed
                    ? NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.86)
                    : NSColor.white.withAlphaComponent(0.64)
            case .accent:
                bgColor = NSColor.systemBlue
            }
            let shortcutBluePressed = isPressed && cell.spec.style == .shortcut
            fgColor = shortcutBluePressed ? .white : NSColor(calibratedWhite: 0.08, alpha: 0.96)
            secColor = shortcutBluePressed ? NSColor.white.withAlphaComponent(0.85) : NSColor(calibratedWhite: 0.34, alpha: 0.72)
        }

        // Subtle 1 pt bottom lip shadow (collapses when pressed for tactile key-press depth)
        if !dimAll && !isPressed && cell.spec.style != .shortcut {
            let shadowRect = NSRect(x: r.minX, y: r.minY + 1.1, width: r.width, height: r.height)
            let sp = NSBezierPath(roundedRect: shadowRect, xRadius: corner, yRadius: corner)
            (isDarkAppearance ? NSColor.black.withAlphaComponent(0.34) : NSColor.black.withAlphaComponent(0.18)).setFill()
            sp.fill()
        }

        let path = NSBezierPath(roundedRect: r, xRadius: corner, yRadius: corner)
        bgColor.setFill()
        path.fill()

        // Crisp specular rim (brightened when pressed for immediate tactile feedback)
        let rimColor: NSColor
        if dimAll {
            rimColor = isDarkAppearance ? NSColor.white.withAlphaComponent(0.06) : NSColor.white.withAlphaComponent(0.20)
        } else if isPressed {
            rimColor = isDarkAppearance
                ? NSColor.white.withAlphaComponent(0.75)
                : NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 0.55)
        } else {
            rimColor = isDarkAppearance
                ? NSColor.white.withAlphaComponent(0.15)
                : NSColor.white.withAlphaComponent(isActiveAccent ? 0.28 : 0.64)
        }
        rimColor.setStroke()
        path.lineWidth = isPressed ? 1.0 : 0.6
        path.stroke()

        // In cursor trackpad mode, keep keys visually blank & calm (iPadOS style)
        if dimAll { return }

        // Locked modifier underline indicator
        if modState == .locked {
            let ul = NSRect(x: r.midX - 8, y: r.maxY - 5, width: 16, height: 2.0)
            NSColor.white.setFill()
            NSBezierPath(roundedRect: ul, xRadius: 1, yRadius: 1).fill()
        }

        // CapsLock live indicator LED dot (top-left of CapsLock key)
        if case .capsLock = cell.spec.role {
            let dot = NSRect(x: r.minX + 6, y: r.minY + 6, width: 5, height: 5)
            (isCapsLockOn ? NSColor.white : (isDarkAppearance ? NSColor.white.withAlphaComponent(0.26) : NSColor.black.withAlphaComponent(0.20))).setFill()
            NSBezierPath(ovalIn: dot).fill()
        }

        // 2. Render Content (Cached SF Symbols vector template OR SF Pro typography)
        switch cell.spec.role {
        case .character(_, _, let label, let shiftedLabel, let flickLabel, _, _, _):
            let mainText = (shiftEngaged ? (shiftedLabel ?? label.uppercased()) : label)
            let mainSize: CGFloat = isCompactFloating ? 16 : 19
            let mainFont = NSFont.systemFont(ofSize: mainSize, weight: isPressed ? .medium : .regular)
            let mainOffsetY: CGFloat = (flickLabel != nil && !isCompactFloating) ? 3.5 : 0
            drawCenteredText(mainText, in: r.offsetBy(dx: 0, dy: mainOffsetY), font: mainFont, color: fgColor)

            if let fl = flickLabel, !fl.isEmpty {
                let flFont = NSFont.systemFont(ofSize: isCompactFloating ? 9.5 : 10.5, weight: isFlicking ? .bold : .medium)
                let flColor = isFlicking ? NSColor(calibratedRed: 0.04, green: 0.52, blue: 1.0, alpha: 1.0) : secColor
                let flAttr: [NSAttributedString.Key: Any] = [.font: flFont, .foregroundColor: flColor]
                let sz = (fl as NSString).size(withAttributes: flAttr)
                let pt = NSPoint(x: r.maxX - sz.width - (isCompactFloating ? 3.5 : 5.5), y: r.minY + (isCompactFloating ? 1.5 : 2.5))
                (fl as NSString).draw(at: pt, withAttributes: flAttr)
            }

        case .space:
            let font = NSFont.systemFont(ofSize: isCompactFloating ? 12 : 13, weight: .medium)
            drawCenteredText(currentSourceName, in: r, font: font, color: isActiveAccent ? .white : secColor)

        case .layerSwitch(_, let label):
            let font = NSFont.systemFont(ofSize: isCompactFloating ? 12 : 13.5, weight: .medium)
            drawCenteredText(label, in: r, font: font, color: fgColor)

        case .shortcutPage(let p):
            drawSFSymbol(p.symbol, pointSize: isCompactFloating ? 11.5 : 12.5, weight: .semibold, in: r, color: fgColor, ctx: ctx)

        case .combo(_, _, let sym, let label):
            drawShortcutContent(symbol: sym, label: label, in: r, color: fgColor, compact: isCompactFloating)

        case .comboDeck:
            drawShortcutContent(symbol: cell.spec.sfSymbol ?? "command.square.fill", label: cell.spec.secondaryHint ?? "组合键", in: r, color: fgColor, compact: isCompactFloating)

        case .quickTypeCandidate(_, let text):
            let label = cell.spec.secondaryHint ?? (text.isEmpty ? "—" : text)
            let font = NSFont.systemFont(ofSize: isCompactFloating ? 11.5 : 13.0, weight: text.isEmpty ? .regular : .medium)
            drawCenteredText(label, in: r, font: font, color: text.isEmpty ? secColor : fgColor)

        case .literalText(let text):
            let font = NSFont.systemFont(ofSize: isCompactFloating ? 12 : 13.5, weight: .medium)
            drawCenteredText(text, in: r, font: font, color: fgColor)

        case .spacer:
            break

        case .modifier(let bit, let sym, _):
            let filled = (bit == OPDHidMod.shift && (stickyMods[bit] ?? .off) != .off) ? "shift.fill" : sym
            drawSFSymbol(filled, pointSize: isCompactFloating ? 13 : 15, weight: .medium, in: r, color: fgColor, ctx: ctx)

        case .capsLock:
            let sym = isCapsLockOn ? "capslock.fill" : "capslock"
            drawSFSymbol(sym, pointSize: isCompactFloating ? 13 : 15, weight: .medium, in: r, color: fgColor, ctx: ctx)

        case .backspace:
            let sym = isPressed ? "delete.left.fill" : "delete.left"
            drawSFSymbol(sym, pointSize: isCompactFloating ? 14 : 16, weight: .medium, in: r, color: fgColor, ctx: ctx)

        case .forwardDelete:
            let sym = isPressed ? "delete.right.fill" : "delete.right"
            drawSFSymbol(sym, pointSize: isCompactFloating ? 12 : 13.5, weight: .medium, in: r, color: fgColor, ctx: ctx)

        default:
            if let sym = cell.spec.sfSymbol {
                let sz: CGFloat = (cell.spec.style == .shortcut) ? 12.5 : (isCompactFloating ? 14 : 15.5)
                drawSFSymbol(sym, pointSize: sz, weight: .medium, in: r, color: fgColor, ctx: ctx)
            }
        }
    }

    private func drawShortcutContent(symbol: String?, label: String, in rect: NSRect, color: NSColor, compact: Bool) {
        if let sym = symbol, rect.width >= 42, !compact {
            if let img = cachedTintedSymbol(name: sym, pointSize: 10.5, weight: .semibold, color: color) {
                let font = NSFont.systemFont(ofSize: 10.5, weight: .medium)
                let attr: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: color]
                let tsz = (label as NSString).size(withAttributes: attr)
                let isz = img.size
                let totalW = isz.width + 3 + tsz.width
                if totalW + 6 <= rect.width {
                    let x0 = rect.midX - totalW * 0.5
                    img.draw(in: NSRect(x: x0, y: rect.midY - isz.height * 0.5, width: isz.width, height: isz.height))
                    (label as NSString).draw(at: NSPoint(x: x0 + isz.width + 3, y: rect.midY - tsz.height * 0.5), withAttributes: attr)
                    return
                }
            }
        }
        if let sym = symbol {
            if let img = cachedTintedSymbol(name: sym, pointSize: compact ? 11.5 : 12.5, weight: .semibold, color: color) {
                let isz = img.size
                img.draw(in: NSRect(x: rect.midX - isz.width * 0.5, y: rect.midY - isz.height * 0.5, width: isz.width, height: isz.height))
                return
            }
        }
        let font = NSFont.systemFont(ofSize: compact ? 10 : 11, weight: .semibold)
        drawCenteredText(label, in: rect, font: font, color: color)
    }

    private func drawCenteredText(_ text: String, in rect: NSRect, font: NSFont, color: NSColor) {
        let attr: [NSAttributedString.Key: Any] = [.font: font, .foregroundColor: color]
        let sz = (text as NSString).size(withAttributes: attr)
        let pt = NSPoint(x: round(rect.midX - sz.width * 0.5), y: round(rect.midY - sz.height * 0.5))
        (text as NSString).draw(at: pt, withAttributes: attr)
    }

    private func drawSFSymbol(_ name: String, pointSize: CGFloat, weight: NSFont.Weight, in rect: NSRect, color: NSColor, ctx: CGContext) {
        _ = ctx
        guard let img = cachedTintedSymbol(name: name, pointSize: pointSize, weight: weight, color: color) else { return }
        let isz = img.size
        let dr = NSRect(
            x: round(rect.midX - isz.width * 0.5),
            y: round(rect.midY - isz.height * 0.5),
            width: isz.width,
            height: isz.height
        )
        img.draw(in: dr)
    }

    private func cachedTintedSymbol(name: String, pointSize: CGFloat, weight: NSFont.Weight, color: NSColor) -> NSImage? {
        let rgb = color.usingColorSpace(.sRGB) ?? color
        let r8 = Int((rgb.redComponent * 255).rounded())
        let g8 = Int((rgb.greenComponent * 255).rounded())
        let b8 = Int((rgb.blueComponent * 255).rounded())
        let a8 = Int((rgb.alphaComponent * 255).rounded())
        let cacheKey = "\(name)|\(Int((pointSize * 10).rounded()))|\(Int((weight.rawValue * 100).rounded()))|\(r8),\(g8),\(b8),\(a8)"
        if let hit = symbolCache[cacheKey] {
            return hit
        }
        let config = NSImage.SymbolConfiguration(pointSize: pointSize, weight: weight)
        guard let base = NSImage(systemSymbolName: name, accessibilityDescription: name)?
            .withSymbolConfiguration(config) else {
            return nil
        }
        let tinted = NSImage(size: base.size, flipped: false) { dst in
            base.draw(in: dst)
            color.set()
            dst.fill(using: .sourceAtop)
            return true
        }
        tinted.isTemplate = false
        if symbolCache.count > 256 {
            symbolCache.removeAll(keepingCapacity: true)
        }
        symbolCache[cacheKey] = tinted
        return tinted
    }
}
