// SPDX-License-Identifier: BSD-2-Clause-Patent
// InputMethodKit controller for OPDInputMethod.app (Phase 1 A1: librime + rime-ice).
//
// When OPDTouchControl virtual keyboard is visible:
//   - Suppresses caret-anchored IMKCandidates floating window!
//   - Streams (preedit, candidates[]) over <0.05 ms local UNIX-domain socket to
//     OPDTouchControl's independent top candidate bar.
//   - Candidate tap commits atomically via IMKTextInput.insertText(_:replacementRange:).
//
// When virtual keyboard is hidden (e.g. external hardware keyboard connected):
//   - Automatically falls back to standard macOS IMKCandidates at the text caret!

import Cocoa
import InputMethodKit

@MainActor
final class OPDRimeRuntime {
    static let shared = OPDRimeRuntime()

    let bridge: OPDRimeBridge
    let ipc: OPDDatagramEndpoint
    var candidatesPanel: IMKCandidates?
    weak var activeController: OPDInputMethodController?
    private(set) var isVirtualKeyboardVisible: Bool = false
    private(set) var hasExternalHardwareKeyboard: Bool = false
    private(set) var generation: UInt64 = 0
    private(set) var currentState: OPDRimeState = OPDRimeState()
    private var lastStateSyncTime: CFTimeInterval = 0

    // Single strongly-retained NSMenu + NSMenuItem shared with IMKInputController.menu().
    // TextInputMenuAgent proxies menu() over XPC; returning a fresh temporary NSMenu on
    // every open can leave IMK with a deallocated/stale placeholder ("..........").
    let inputMenu: NSMenu
    let toggleKeyboardMenuItem: NSMenuItem

    private init() {
        let bundle = Bundle.main
        let sharedDir = bundle.sharedSupportPath ?? (bundle.bundlePath + "/Contents/SharedSupport")
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        let userDir = home + "/Library/RimeOPD"
        let logDir = "/tmp/opd-rime-logs"

        // Seed default.custom.yaml on first launch if user hasn't customized it
        let fm = FileManager.default
        try? fm.createDirectory(atPath: userDir, withIntermediateDirectories: true)
        let userCustom = userDir + "/default.custom.yaml"
        let bundledCustom = sharedDir + "/default.custom.yaml"
        if !fm.fileExists(atPath: userCustom), fm.fileExists(atPath: bundledCustom) {
            try? fm.copyItem(atPath: bundledCustom, toPath: userCustom)
        }

        // Copy pre-built rime-ice compiled binaries on first launch for instant cold start
        let bundledBuild = sharedDir + "/build"
        let userBuild = userDir + "/build"
        if !fm.fileExists(atPath: userBuild), fm.fileExists(atPath: bundledBuild) {
            try? fm.copyItem(atPath: bundledBuild, toPath: userBuild)
        }

        bridge = OPDRimeBridge(sharedDataDir: sharedDir, userDataDir: userDir, logDir: logDir)
        let menu = NSMenu(title: "OPD 拼音")
        menu.autoenablesItems = false
        let item = NSMenuItem(
            title: "显示虚拟键盘",
            action: #selector(OPDInputMethodController.toggleVirtualKeyboard(_:)),
            keyEquivalent: ""
        )
        item.isEnabled = true
        menu.addItem(item)
        self.inputMenu = menu
        self.toggleKeyboardMenuItem = item

        ipc = OPDDatagramEndpoint(
            localPath: OPDKeyboardIPCPaths.inputMethodSocketPath(),
            peerPath: OPDKeyboardIPCPaths.keyboardSocketPath(),
            queueLabel: "org.unixnu.opdrime.ipc"
        )
        ipc.onMessage = { [weak self] msg in
            Task { @MainActor [weak self] in
                self?.handleIPCMessage(msg)
            }
        }
        ipc.start()
        // Announce readiness so OPDTouchControl immediately syncs current keyboardState(visible:)
        ipc.send(.imePong)

        _ = bridge.start()
        _ = bridge.selectSchema("rime_ice")
    }

    private func handleIPCMessage(_ msg: OPDIMEMessage) {
        switch msg {
        case .keyboardState(let visible, _):
            lastStateSyncTime = CACurrentMediaTime()
            isVirtualKeyboardVisible = visible
            refreshMenu(target: nil)
            if visible {
                candidatesPanel?.hide()
                if currentState.isComposing {
                    pushSnapshotToKeyboard(currentState)
                }
            } else if currentState.isComposing {
                candidatesPanel?.update()
                candidatesPanel?.show(kIMKLocateCandidatesBelowHint)
            }
        case .externalKeyboardState(let connected):
            lastStateSyncTime = CACurrentMediaTime()
            hasExternalHardwareKeyboard = connected
            refreshMenu(target: nil)
        case .selectCandidate(let index, let gen):
            guard gen == generation || gen == 0 else { return }
            activeController?.selectCandidateFromKeyboard(index: index)
        case .pageChange(let delta):
            activeController?.changePageFromKeyboard(backward: delta < 0)
        case .commitRaw:
            activeController?.commitRawFromKeyboard()
        case .clearComposition:
            activeController?.clearFromKeyboard()
        case .toggleAsciiMode:
            bridge.setAsciiMode(!currentState.isAsciiMode)
            let st = bridge.snapshotState(withCommit: nil)
            publishState(st)
        case .imePing:
            ipc.send(.imePong)
        default:
            break
        }
    }

    func publishState(_ st: OPDRimeState) {
        currentState = st
        generation &+= 1
        if isVirtualKeyboardVisible {
            candidatesPanel?.hide()
            pushSnapshotToKeyboard(st)
        } else {
            // Virtual keyboard hidden -> native caret-anchored IMKCandidates for hardware keyboard!
            ipc.send(.candidateUpdate(.empty))
            if st.isComposing && !st.candidates.isEmpty {
                candidatesPanel?.update()
                candidatesPanel?.show(kIMKLocateCandidatesBelowHint)
            } else {
                candidatesPanel?.hide()
            }
        }
    }

    private func pushSnapshotToKeyboard(_ st: OPDRimeState) {
        let snap = OPDCandidateSnapshot(
            isComposing: st.isComposing,
            isAsciiMode: st.isAsciiMode,
            preedit: st.preedit,
            caretIndex: st.caretIndex,
            candidates: st.candidates,
            highlightedIndex: st.highlightedIndex,
            page: st.pageNo,
            isLastPage: st.isLastPage,
            generation: generation
        )
        ipc.send(.candidateUpdate(snap))
    }

    func syncStateIfNeeded() {
        let now = CACurrentMediaTime()
        if (now - lastStateSyncTime) >= 1.5 {
            lastStateSyncTime = now
            ipc.send(.imePong)
        }
    }

    func refreshMenu(target: AnyObject?) {
        if let target {
            toggleKeyboardMenuItem.target = target
        }
        if hasExternalHardwareKeyboard {
            toggleKeyboardMenuItem.title = "虚拟键盘（已连接外接键盘）"
            toggleKeyboardMenuItem.isEnabled = false
        } else {
            toggleKeyboardMenuItem.title = isVirtualKeyboardVisible ? "隐藏虚拟键盘" : "显示虚拟键盘"
            toggleKeyboardMenuItem.isEnabled = true
        }
    }

    func requestToggleVirtualKeyboard() {
        guard !hasExternalHardwareKeyboard else { return }
        ipc.send(.toggleVirtualKeyboard)
    }
}

// X11 KeySym constants expected by librime
private enum RimeKeySym {
    static let backSpace: Int32 = 0xff08
    static let tab: Int32       = 0xff09
    static let returnKey: Int32 = 0xff0d
    static let escape: Int32    = 0xff1b
    static let left: Int32      = 0xff51
    static let up: Int32        = 0xff52
    static let right: Int32     = 0xff53
    static let down: Int32      = 0xff54
    static let pageUp: Int32    = 0xff55
    static let pageDown: Int32  = 0xff56
    static let shiftMask: Int32 = 1 << 0
    static let ctrlMask: Int32  = 1 << 2
    static let altMask: Int32   = 1 << 3
}

@objc(OPDInputMethodController)
@MainActor
final class OPDInputMethodController: IMKInputController, NSMenuItemValidation {
    override func activateServer(_ sender: Any!) {
        super.activateServer(sender)
        OPDRimeRuntime.shared.activeController = self
        OPDRimeRuntime.shared.refreshMenu(target: self)
        OPDRimeRuntime.shared.syncStateIfNeeded()
    }

    override func menu() -> NSMenu! {
        let rt = OPDRimeRuntime.shared
        rt.syncStateIfNeeded()
        rt.refreshMenu(target: self)
        return rt.inputMenu
    }

    func validateMenuItem(_ menuItem: NSMenuItem) -> Bool {
        if menuItem.action == #selector(toggleVirtualKeyboard(_:)) {
            return !OPDRimeRuntime.shared.hasExternalHardwareKeyboard
        }
        return true
    }

    @objc func toggleVirtualKeyboard(_ sender: Any!) {
        OPDRimeRuntime.shared.requestToggleVirtualKeyboard()
    }

    override func deactivateServer(_ sender: Any!) {
        commitComposition(sender)
        if OPDRimeRuntime.shared.activeController === self {
            OPDRimeRuntime.shared.activeController = nil
        }
        OPDRimeRuntime.shared.candidatesPanel?.hide()
        OPDRimeRuntime.shared.ipc.send(.candidateUpdate(.empty))
        super.deactivateServer(sender)
    }

    override func handle(_ event: NSEvent!, client sender: Any!) -> Bool {
        guard let event, event.type == .keyDown else { return false }
        let flags = event.modifierFlags
        // Let Command shortcuts pass straight through to macOS / host app
        if flags.contains(.command) { return false }
        if flags.contains(.control) || flags.contains(.option) { return false }

        let keySym: Int32
        switch event.keyCode {
        case 51:  keySym = RimeKeySym.backSpace
        case 48:  keySym = RimeKeySym.tab
        case 36, 76: keySym = RimeKeySym.returnKey
        case 53:  keySym = RimeKeySym.escape
        case 123: keySym = RimeKeySym.left
        case 126: keySym = RimeKeySym.up
        case 124: keySym = RimeKeySym.right
        case 125: keySym = RimeKeySym.down
        case 116: keySym = RimeKeySym.pageUp
        case 121: keySym = RimeKeySym.pageDown
        default:
            guard let chars = event.characters, let scalar = chars.unicodeScalars.first, scalar.value >= 0x20, scalar.value <= 0x7e else {
                return false
            }
            keySym = Int32(scalar.value)
        }

        var rimeMods: Int32 = 0
        if flags.contains(.shift) { rimeMods |= RimeKeySym.shiftMask }

        var outState: OPDRimeState?
        let handled = OPDRimeRuntime.shared.bridge.processKeyCode(keySym, modifiers: rimeMods, state: &outState)
        if let st = outState {
            applyState(st, client: sender)
        }
        return handled
    }

    override func candidates(_ sender: Any!) -> [Any]! {
        OPDRimeRuntime.shared.currentState.candidates
    }

    override func candidateSelected(_ candidateString: NSAttributedString!) {
        guard let text = candidateString?.string,
              let idx = OPDRimeRuntime.shared.currentState.candidates.firstIndex(of: text) else { return }
        selectCandidateFromKeyboard(index: idx)
    }

    override func commitComposition(_ sender: Any!) {
        var outState: OPDRimeState?
        _ = OPDRimeRuntime.shared.bridge.commitComposition(&outState)
        if let st = outState {
            applyState(st, client: sender)
        }
    }

    func selectCandidateFromKeyboard(index: Int) {
        guard index >= 0 else { return }
        var outState: OPDRimeState?
        _ = OPDRimeRuntime.shared.bridge.selectCandidate(onCurrentPage: UInt(index), state: &outState)
        if let st = outState {
            applyState(st, client: client())
        }
    }

    func changePageFromKeyboard(backward: Bool) {
        var outState: OPDRimeState?
        _ = OPDRimeRuntime.shared.bridge.changePage(backward, state: &outState)
        if let st = outState {
            applyState(st, client: client())
        }
    }

    func commitRawFromKeyboard() {
        let raw = OPDRimeRuntime.shared.currentState.preedit.replacingOccurrences(of: " ", with: "")
        OPDRimeRuntime.shared.bridge.clearComposition()
        if let c = client(), !raw.isEmpty {
            c.insertText(raw, replacementRange: NSRange(location: NSNotFound, length: 0))
        }
        let st = OPDRimeRuntime.shared.bridge.snapshotState(withCommit: nil)
        OPDRimeRuntime.shared.publishState(st)
    }

    func clearFromKeyboard() {
        OPDRimeRuntime.shared.bridge.clearComposition()
        if let c = client() {
            c.setMarkedText("", selectionRange: NSRange(location: 0, length: 0), replacementRange: NSRange(location: NSNotFound, length: 0))
        }
        let st = OPDRimeRuntime.shared.bridge.snapshotState(withCommit: nil)
        OPDRimeRuntime.shared.publishState(st)
    }

    private func applyState(_ st: OPDRimeState, client sender: Any?) {
        if let c = (sender as? IMKTextInput) ?? client() {
            if let commit = st.commitText, !commit.isEmpty {
                c.insertText(commit, replacementRange: NSRange(location: NSNotFound, length: 0))
            }
            if st.isComposing {
                let attr = NSAttributedString(string: st.preedit, attributes: [
                    .underlineStyle: NSUnderlineStyle.single.rawValue,
                ])
                c.setMarkedText(attr, selectionRange: NSRange(location: st.preedit.utf16.count, length: 0), replacementRange: NSRange(location: NSNotFound, length: 0))
            } else {
                c.setMarkedText("", selectionRange: NSRange(location: 0, length: 0), replacementRange: NSRange(location: NSNotFound, length: 0))
            }
        }
        OPDRimeRuntime.shared.publishState(st)
    }
}
