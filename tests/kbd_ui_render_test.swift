// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real AppKit offscreen render, layout geometry, top-bar decoupling, non-blocking audio,
// CALayer highlight isolation, and IPC round-trip test.
// Links directly against production OPDKeyboardEngine, OPDKeyboardIPC, OPDKeyboardLayout,
// OPDQuickTypeEngine, OPDTopBarView, and OPDMultiTouchKeyView!

import AppKit
import AVFoundation
import CoreText
import Foundation
import QuartzCore

// Minimal shims for OPDTouchBridge / OPDInputContextKind / opdKbdPerfLog
func opdKbdPerfLog(_ msg: String) { _ = msg }

enum OPDInputContextKind: Int, Equatable, Sendable {
    case normal = 0, url = 1, email = 2, search = 3, password = 4, terminal = 5, messaging = 6
    var returnKeyLabel: String {
        switch self {
        case .url: return "前往"; case .search: return "搜索"; case .messaging: return "发送"
        case .password, .email: return "完成"; case .terminal, .normal: return "换行"
        }
    }
    var returnKeySymbol: String {
        switch self {
        case .url: return "arrow.right"; case .search: return "magnifyingglass"; case .messaging: return "paperplane.fill"
        case .password, .email: return "checkmark"; case .terminal, .normal: return "return"
        }
    }
}

final class OPDTouchBridge {
    @discardableResult func sendKeyStateMods(_ mods: UInt8, keys: UnsafePointer<UInt8>?, count: UInt32) -> Bool { true }
    @discardableResult func clearAllKeys() -> Bool { true }
}

func check(_ cond: Bool, _ msg: String) {
    if !cond {
        fputs("FAIL: \(msg)\n", stderr)
        exit(1)
    }
}

@MainActor
func renderSnapshot(
    topBar: OPDTopBarView,
    keyView: OPDMultiTouchKeyView,
    size: NSSize,
    isDark: Bool,
    isFloating: Bool,
    backdropColor: NSColor,
    outPath: String
) {
    let container = NSView(frame: NSRect(origin: .zero, size: size))
    container.wantsLayer = true
    container.layer?.backgroundColor = backdropColor.cgColor

    let pal = OPDKeyboardPalette.resolve(isDark: isDark, isFloating: isFloating)
    let card = NSView(frame: NSRect(origin: .zero, size: size).insetBy(dx: 4, dy: 4))
    card.wantsLayer = true
    card.layer?.cornerRadius = isFloating ? 22 : 20
    card.layer?.backgroundColor = NSColor(srgbRed: pal.backdropTint.r, green: pal.backdropTint.g, blue: pal.backdropTint.b, alpha: pal.backdropTint.a).cgColor

    let tbH: CGFloat = isFloating ? 38 : 44
    let kvH = card.bounds.height - tbH
    topBar.frame = NSRect(x: 0, y: kvH, width: card.bounds.width, height: tbH)
    keyView.frame = NSRect(x: 0, y: 0, width: card.bounds.width, height: kvH)
    topBar.syncLayerNow()
    keyView.syncAllLayersNow()
    card.addSubview(topBar)
    card.addSubview(keyView)
    container.addSubview(card)

    guard let rep = container.bitmapImageRepForCachingDisplay(in: container.bounds) else {
        fatalError("Failed to allocate bitmapImageRep")
    }
    container.cacheDisplay(in: container.bounds, to: rep)
    guard let png = rep.representation(using: .png, properties: [:]) else {
        fatalError("Failed to encode PNG")
    }
    try! png.write(to: URL(fileURLWithPath: outPath))
}

@MainActor
func runAll() {
    let outDir = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "/tmp/opd-kbd-verify"
    try? FileManager.default.createDirectory(atPath: outDir, withIntermediateDirectories: true)

    let topBar = OPDTopBarView()
    let keyView = OPDMultiTouchKeyView()
    let bridge = OPDTouchBridge()
    keyView.bridge = bridge

    // D6: Portrait Docked (660 x 336)
    keyView.isDarkAppearance = true
    keyView.isCompactFloating = false
    keyView.isSplitLayout = false
    keyView.isPortrait = true
    keyView.isChineseActive = true
    keyView.currentSourceName = "OPD 拼音"
    keyView.inputContextKind = .normal
    topBar.isDarkAppearance = true
    topBar.isFloating = false
    topBar.isChineseActive = true
    topBar.contextKind = .normal

    renderSnapshot(
        topBar: topBar, keyView: keyView,
        size: NSSize(width: 668, height: 336),
        isDark: true, isFloating: false,
        backdropColor: .black,
        outPath: "\(outDir)/portrait-dark-normal.png"
    )

    let ids = Set(keyView.cells.map { $0.spec.id })
    check(!ids.contains("tab"), "Portrait docked must NOT have Tab")
    check(!ids.contains("caps"), "Portrait docked must NOT have CapsLock")
    check(!ids.contains("arr_l") && !ids.contains("arr_r") && !ids.contains("arr_u") && !ids.contains("arr_d"), "Portrait docked must NOT have 4 arrow keys")
    let spaceCell = keyView.cells.first(where: { $0.spec.id == "space" })!
    let spaceRatio = spaceCell.frame.width / keyView.bounds.width
    check(spaceRatio >= 0.40, "Portrait spacebar width ratio \(spaceRatio) < 0.40")
    let aCell = keyView.cells.first(where: { $0.spec.id == "a" })!
    check(aCell.frame.width >= 50.0, "Portrait letter 'a' width \(aCell.frame.width) < 50 pt")

    // D5: Candidate bar updates MUST cause 0 keyplane rebuilds!
    let rebuildsBefore = keyView.keyplaneRebuildCount
    let snap = OPDCandidateSnapshot(
        isComposing: true, isAsciiMode: false, preedit: "ni hao", caretIndex: 6,
        candidates: ["你好", "的", "了", "拟好", "泥嚎", "你号", "尼豪", "霓虹"],
        highlightedIndex: 0, page: 0, isLastPage: false, generation: 1
    )
    topBar.candidateState = snap
    renderSnapshot(
        topBar: topBar, keyView: keyView,
        size: NSSize(width: 668, height: 336),
        isDark: true, isFloating: false,
        backdropColor: .black,
        outPath: "\(outDir)/portrait-dark-composing.png"
    )
    let rebuildsAfterCand = keyView.keyplaneRebuildCount
    check(rebuildsAfterCand == rebuildsBefore, "Candidate update rebuilt keyplane! \(rebuildsBefore) -> \(rebuildsAfterCand)")

    // K5.1: 50-iteration Chinese candidate snapshot + redraw stress benchmark (RC3 anti-regression)
    let stressWords: [(String, [String])] = [
        ("n", ["你", "那", "能", "年", "女", "呢", "内", "南"]),
        ("ni", ["你", "拟", "泥", "尼", "逆", "腻", "匿", "妮"]),
        ("ni h", ["你好", "你和", "你很", "你会", "你话", "你喝", "你画", "你回"]),
        ("ni ha", ["你好", "你哈", "你喊", "你害", "你海", "你汉", "你航", "你汗"]),
        ("ni hao", ["你好", "拟好", "泥嚎", "你号", "尼豪", "霓虹", "你好呀", "你好吗"]),
    ]
    let tbRep = topBar.bitmapImageRepForCachingDisplay(in: topBar.bounds)!
    // Warm one pass so symbol cache is primed for steady-state measurement
    topBar.candidateState = OPDCandidateSnapshot(
        isComposing: true, isAsciiMode: false, preedit: "ni hao", caretIndex: 6,
        candidates: stressWords[4].1, highlightedIndex: 0, page: 0, isLastPage: false, generation: 10
    )
    topBar.syncLayerNow()

    let symMissBefore = topBar.symbolCacheMissCount
    let rebuildsBeforeStress = keyView.keyplaneRebuildCount
    let tStressStart = CACurrentMediaTime()
    for i in 0..<50 {
        let entry = stressWords[i % stressWords.count]
        topBar.candidateState = OPDCandidateSnapshot(
            isComposing: true, isAsciiMode: false, preedit: entry.0, caretIndex: entry.0.count,
            candidates: entry.1, highlightedIndex: 0, page: 0, isLastPage: false, generation: UInt64(100 + i)
        )
        topBar.syncLayerNow()
    }
    let avgTopBarMs = ((CACurrentMediaTime() - tStressStart) * 1000.0) / 50.0
    let symMissDelta = topBar.symbolCacheMissCount - symMissBefore
    check(keyView.keyplaneRebuildCount == rebuildsBeforeStress, "50x candidate stress rebuilt keyplane!")
    check(keyView.fullViewDrawCount == 0, "OPDMultiTouchKeyView must NOT invoke full-view draw(_:): got \(keyView.fullViewDrawCount)")
    check(symMissDelta == 0, "OPDTopBarView rebuilt SF Symbol during 50x candidate redraws (misses=\(symMissDelta))")
    check(avgTopBarMs < 2.5, String(format: "OPDTopBarView 50x avg layout+draw too slow: %.3f ms >= 2.5 ms", avgTopBarMs))

    // Unchanged visual snapshot (generation bump only) MUST skip layoutComposingStrip
    let layoutBeforeNoop = topBar.layoutComposingCount
    let lastSnap = topBar.candidateState
    topBar.candidateState = OPDCandidateSnapshot(
        isComposing: lastSnap.isComposing, isAsciiMode: lastSnap.isAsciiMode,
        preedit: lastSnap.preedit, caretIndex: lastSnap.caretIndex,
        candidates: lastSnap.candidates, highlightedIndex: lastSnap.highlightedIndex,
        page: lastSnap.page, isLastPage: lastSnap.isLastPage, generation: lastSnap.generation + 1
    )
    check(topBar.layoutComposingCount == layoutBeforeNoop, "No-op candidate snapshot needlessly triggered layoutComposingStrip")

    // K5.1: Verify real OPDKeySoundEngine resume()/play()/suspend() never block @MainActor (RC1 anti-regression)
    let sound = OPDKeySoundEngine()
    sound.enabled = true
    let tAudioStart = CACurrentMediaTime()
    sound.warmUp()
    sound.resume()
    sound.play(.letter)
    sound.suspend()
    let audioMainThreadMs = (CACurrentMediaTime() - tAudioStart) * 1000.0
    check(audioMainThreadMs < 5.0, String(format: "OPDKeySoundEngine blocked @MainActor for %.2f ms (>= 5.0 ms)!", audioMainThreadMs))

    // D5: Context pruning across all contexts
    let pwItems = OPDKeyboardLayoutBuilder.topBarItems(context: .password, isChinese: false, quickTypeCandidates: ["secret"], compact: false)
    check(pwItems.allSatisfy { if case .quickType = $0.action { return false }; return true }, "Password field must hide QuickType")
    let urlItems = OPDKeyboardLayoutBuilder.topBarItems(context: .url, isChinese: true, quickTypeCandidates: ["abc"], compact: false)
    check(urlItems.contains(where: { $0.action == .pasteAndGo }) && urlItems.contains(where: { $0.label == ".com" }), "URL bar missing .com / pasteAndGo")
    check(urlItems.allSatisfy { if case .quickType = $0.action { return false }; return true }, "URL bar must suppress predictions")
    let termItems = OPDKeyboardLayoutBuilder.topBarItems(context: .terminal, isChinese: false, quickTypeCandidates: ["ls"], compact: false)
    check(termItems.contains(where: { $0.label == "Esc" }) && termItems.contains(where: { $0.label == "⌃C" }) && termItems.contains(where: { $0.label == "~" }), "Terminal bar missing keys")
    let normItems = OPDKeyboardLayoutBuilder.topBarItems(context: .normal, isChinese: false, quickTypeCandidates: [], compact: false).filter { $0.action != .spacer }
    check(normItems.count >= 3 && normItems.count <= 6, "Normal idle top bar count \(normItems.count) outside 3..6")
    check(!normItems.contains(where: { $0.label == "⌃C" }), "Normal bar must NOT show Terminal ⌃C")

    // D6: Landscape Comfort vs Pro (Light appearance)
    topBar.candidateState = .empty
    keyView.isPortrait = false
    keyView.landscapeStyle = .comfort
    keyView.isDarkAppearance = false
    topBar.isDarkAppearance = false
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 980, height: 260), isDark: false, isFloating: false, backdropColor: .white, outPath: "\(outDir)/landscape-light-comfort.png")
    let comfortIDs = Set(keyView.cells.map { $0.spec.id })
    check(!comfortIDs.contains("arr_l") && !comfortIDs.contains("cmd_r") && !comfortIDs.contains("tab"), "Landscape comfort must omit arrows/tab")

    keyView.landscapeStyle = .pro
    keyView.inputContextKind = .terminal
    topBar.contextKind = .terminal
    keyView.isDarkAppearance = true
    topBar.isDarkAppearance = true
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 980, height: 260), isDark: true, isFloating: false, backdropColor: .darkGray, outPath: "\(outDir)/landscape-dark-pro-terminal.png")
    let proIDs = Set(keyView.cells.map { $0.spec.id })
    check(proIDs.contains("arr_l") && proIDs.contains("tab") && proIDs.contains("cmd_l"), "Landscape pro must retain arrows/tab/cmd")

    // D8: Floating Dark over pure white backdrop + prominent Grabber
    keyView.isCompactFloating = true
    topBar.isFloating = true
    keyView.inputContextKind = .url
    topBar.contextKind = .url
    keyView.isDarkAppearance = true
    topBar.isDarkAppearance = true
    renderSnapshot(topBar: topBar, keyView: keyView, size: NSSize(width: 352, height: 258), isDark: true, isFloating: true, backdropColor: .white, outPath: "\(outDir)/floating-dark-over-white-url.png")
    check(keyView.grabberRect.height >= 20.0, "Floating grabber rect height \(keyView.grabberRect.height) < 20 pt")

    // D9: IPC round-trip test
    let kbdSock = "/tmp/opd-test-kbd-\(getpid()).sock"
    let imSock  = "/tmp/opd-test-im-\(getpid()).sock"
    let kbdEP = OPDDatagramEndpoint(localPath: kbdSock, peerPath: imSock, queueLabel: "t.kbd")
    let imEP  = OPDDatagramEndpoint(localPath: imSock, peerPath: kbdSock, queueLabel: "t.im")
    let sem = DispatchSemaphore(value: 0)
    var gotPong = false
    var gotSnap: OPDCandidateSnapshot?
    var gotToggle = false
    var gotExtKbd: Bool?
    imEP.onMessage = { msg in
        switch msg {
        case .imePing: imEP.send(.imePong)
        case .externalKeyboardState(let c): gotExtKbd = c; sem.signal()
        default: break
        }
    }
    kbdEP.onMessage = { msg in
        switch msg {
        case .imePong: gotPong = true; sem.signal()
        case .candidateUpdate(let s): gotSnap = s; sem.signal()
        case .toggleVirtualKeyboard: gotToggle = true; sem.signal()
        default: break
        }
    }
    check(kbdEP.start() && imEP.start(), "IPC endpoints failed to bind")
    kbdEP.send(.imePing)
    check(sem.wait(timeout: .now() + 1.0) == .success && gotPong, "IPC ping/pong failed")
    imEP.send(.candidateUpdate(snap))
    check(sem.wait(timeout: .now() + 1.0) == .success && gotSnap == snap, "IPC candidateUpdate mismatch")
    kbdEP.send(.externalKeyboardState(connected: true))
    check(sem.wait(timeout: .now() + 1.0) == .success && gotExtKbd == true, "IPC externalKeyboardState(true) mismatch")
    kbdEP.send(.externalKeyboardState(connected: false))
    check(sem.wait(timeout: .now() + 1.0) == .success && gotExtKbd == false, "IPC externalKeyboardState(false) mismatch")
    imEP.send(.toggleVirtualKeyboard)
    check(sem.wait(timeout: .now() + 1.0) == .success && gotToggle, "IPC toggleVirtualKeyboard failed")
    kbdEP.stop()
    imEP.stop()

    print(String(format: "PASS: kbd_ui_render_test (portrait space=%.1f%%, a=%.1fpt, candRebuilds=%d->%d, topBar50x=%.3fms/iter symMiss=%d, fullDraw=%d, audioMain=%.3fms, 5 PNGs rendered to %@, IPC round-trip OK)",
                 spaceRatio * 100.0, aCell.frame.width, rebuildsBefore, rebuildsAfterCand, avgTopBarMs, symMissDelta, keyView.fullViewDrawCount, audioMainThreadMs, outDir))
}

@main
struct KbdUIRenderTestMain {
    static func main() {
        let _ = NSApplication.shared
        MainActor.assumeIsolated {
            runAll()
        }
    }
}
