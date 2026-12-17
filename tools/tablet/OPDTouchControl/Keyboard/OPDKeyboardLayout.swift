// SPDX-License-Identifier: BSD-2-Clause-Patent
// 1:1 iPadOS 26/27 5-Row Full Keyboard + Floating Mini Layout + Key Flicks +
// Paged Desktop/Terminal/Function Shortcut Bar.
//
// STRICT VISUAL RULE: ZERO Emoji characters anywhere. Every single icon is a
// macOS native SF Symbol rendered as a crisp vector template.

import Foundation

enum OPDKeyboardLayer: Int {
    case letters = 0
    case numbers = 1
    case symbols = 2
}

enum OPDShortcutBarPage: Int, CaseIterable {
    case quickType = 0
    case daily = 1
    case terminal = 2
    case functionKeys = 3

    var title: String {
        switch self {
        case .quickType: return "预测"
        case .daily: return "日常"
        case .terminal: return "终端"
        case .functionKeys: return "F1–12"
        }
    }

    var symbol: String {
        switch self {
        case .quickType: return "text.bubble"
        case .daily: return "command"
        case .terminal: return "terminal"
        case .functionKeys: return "fn"
        }
    }
}

struct OPDKeyVariant: Equatable {
    let display: String
    let usage: UInt8
    let mods: UInt8
    let unicodeText: String?

    init(display: String, usage: UInt8, mods: UInt8, unicodeText: String? = nil) {
        self.display = display
        self.usage = usage
        self.mods = mods
        self.unicodeText = unicodeText
    }
}

enum OPDKeyRole: Equatable {
    case character(
        usage: UInt8,
        primaryShift: Bool,
        label: String,
        shiftedLabel: String?,
        flickLabel: String?,
        flickUsage: UInt8?,
        flickShift: Bool,
        variants: [OPDKeyVariant]
    )
    case modifier(bit: UInt8, symbol: String, compactLabel: String)
    case capsLock
    case backspace
    case forwardDelete
    case enter
    case tab
    case space
    case globe
    case emoji
    case dictation
    case dismiss
    case layerSwitch(target: OPDKeyboardLayer, label: String)
    case arrow(usage: UInt8, symbol: String)
    case combo(mods: UInt8, usage: UInt8, symbol: String?, label: String)
    case shortcutPage(OPDShortcutBarPage)
    case quickTypeCandidate(index: Int, text: String)
    case comboDeck
    case literalText(String)
    case spacer
}

enum OPDKeyStyle: Equatable {
    case standard
    case function
    case accent
    case shortcut
    case spacebar
}

struct OPDKeySpec: Identifiable, Equatable {
    let id: String
    let role: OPDKeyRole
    let style: OPDKeyStyle
    let weight: CGFloat
    let sfSymbol: String?
    let secondaryHint: String?

    init(
        id: String,
        role: OPDKeyRole,
        style: OPDKeyStyle = .standard,
        weight: CGFloat = 1.0,
        sfSymbol: String? = nil,
        secondaryHint: String? = nil
    ) {
        self.id = id
        self.role = role
        self.style = style
        self.weight = weight
        self.sfSymbol = sfSymbol
        self.secondaryHint = secondaryHint
    }
}

struct OPDCustomShortcut: Codable, Equatable, Identifiable {
    let id: String
    var label: String
    var symbol: String?
    var mods: UInt8
    var usage: UInt8

    static let presets: [OPDCustomShortcut] = [
        OPDCustomShortcut(id: "newtab",    label: "新标签",  symbol: "plus.square",      mods: OPDHidMod.cmd,                    usage: 0x17), // Cmd+T
        OPDCustomShortcut(id: "cmdpal",    label: "命令板",  symbol: "command.square",   mods: OPDHidMod.cmd | OPDHidMod.shift,  usage: 0x13), // Shift+Cmd+P
        OPDCustomShortcut(id: "termback",  label: "终端切换", symbol: "apple.terminal",   mods: OPDHidMod.ctrl,                   usage: 0x35), // Ctrl+`
        OPDCustomShortcut(id: "reload",    label: "刷新",    symbol: "arrow.clockwise",  mods: OPDHidMod.cmd,                    usage: 0x15), // Cmd+R
        OPDCustomShortcut(id: "back",      label: "返回",    symbol: "chevron.left",     mods: OPDHidMod.cmd,                    usage: 0x2F), // Cmd+[
        OPDCustomShortcut(id: "forward",   label: "前进",    symbol: "chevron.right",    mods: OPDHidMod.cmd,                    usage: 0x30), // Cmd+]
        OPDCustomShortcut(id: "quit",      label: "退出",    symbol: "power",            mods: OPDHidMod.cmd,                    usage: 0x14), // Cmd+Q
        OPDCustomShortcut(id: "shot4",     label: "截屏",    symbol: "camera.viewfinder",mods: OPDHidMod.cmd | OPDHidMod.shift,  usage: 0x21), // Shift+Cmd+4
        OPDCustomShortcut(id: "forcequit", label: "强制退出", symbol: "xmark.octagon",    mods: OPDHidMod.cmd | OPDHidMod.opt,    usage: 0x29), // Opt+Cmd+Esc
    ]

    static let defaultSlots: [OPDCustomShortcut] = [
        presets[0], // Cmd+T
        presets[1], // Shift+Cmd+P
        presets[2], // Ctrl+`
    ]
}

// Standard USB HID Usage Page 0x07 modifier bits & key codes
enum OPDHidMod {
    static let ctrl:  UInt8 = 0x01
    static let shift: UInt8 = 0x02
    static let opt:   UInt8 = 0x04
    static let cmd:   UInt8 = 0x08
}

enum OPDHidKey {
    static let a: UInt8 = 0x04
    static let c: UInt8 = 0x06
    static let d: UInt8 = 0x07
    static let e: UInt8 = 0x08
    static let f: UInt8 = 0x09
    static let h: UInt8 = 0x0B
    static let k: UInt8 = 0x0E
    static let l: UInt8 = 0x0F
    static let m: UInt8 = 0x10
    static let n: UInt8 = 0x11
    static let p: UInt8 = 0x13
    static let q: UInt8 = 0x14
    static let r: UInt8 = 0x15
    static let s: UInt8 = 0x16
    static let t: UInt8 = 0x17
    static let v: UInt8 = 0x19
    static let w: UInt8 = 0x1A
    static let x: UInt8 = 0x1B
    static let z: UInt8 = 0x1D

    static let num1: UInt8 = 0x1E
    static let num2: UInt8 = 0x1F
    static let num3: UInt8 = 0x20
    static let num4: UInt8 = 0x21
    static let num5: UInt8 = 0x22
    static let num6: UInt8 = 0x23
    static let num7: UInt8 = 0x24
    static let num8: UInt8 = 0x25
    static let num9: UInt8 = 0x26
    static let num0: UInt8 = 0x27

    static let enter: UInt8 = 0x28
    static let escape: UInt8 = 0x29
    static let backspace: UInt8 = 0x2A
    static let tab: UInt8 = 0x2B
    static let space: UInt8 = 0x2C
    static let minus: UInt8 = 0x2D
    static let equal: UInt8 = 0x2E
    static let lBracket: UInt8 = 0x2F
    static let rBracket: UInt8 = 0x30
    static let backslash: UInt8 = 0x31
    static let semicolon: UInt8 = 0x33
    static let quote: UInt8 = 0x34
    static let grave: UInt8 = 0x35
    static let comma: UInt8 = 0x36
    static let period: UInt8 = 0x37
    static let slash: UInt8 = 0x38
    static let capsLock: UInt8 = 0x39

    static let f1: UInt8 = 0x3A
    static let home: UInt8 = 0x4A
    static let pageUp: UInt8 = 0x4B
    static let forwardDelete: UInt8 = 0x4C
    static let end: UInt8 = 0x4D
    static let pageDown: UInt8 = 0x4E
    static let rightArrow: UInt8 = 0x4F
    static let leftArrow: UInt8 = 0x50
    static let downArrow: UInt8 = 0x51
    static let upArrow: UInt8 = 0x52
}

enum OPDKeyboardLayoutBuilder {
    static func shortcutBarKeys(
        page: OPDShortcutBarPage,
        customSlots: [OPDCustomShortcut],
        compact: Bool,
        quickTypeCandidates: [String] = [],
        isSplit: Bool = false
    ) -> [OPDKeySpec] {
        var keys: [OPDKeySpec] = []
        // Compact page switcher pills on the left
        for p in OPDShortcutBarPage.allCases {
            keys.append(OPDKeySpec(
                id: "sp_\(p.rawValue)",
                role: .shortcutPage(p),
                style: .shortcut,
                weight: compact ? 0.78 : 0.78,
                sfSymbol: p.symbol,
                secondaryHint: p.title
            ))
        }

        switch page {
        case .quickType:
            // Smart Hybrid iPadOS 27 QuickType + macOS Desktop Remote-Control Combo Strip:
            // - Actively typing words -> live 3-slot QuickType candidates + Undo/Copy/Paste + Combo Deck
            // - Idle / Desktop use    -> zero wasted empty dashes; instant one-tap macOS desktop combos!
            if !quickTypeCandidates.isEmpty {
                if !compact {
                    keys += [
                        combo("qt_undo",  OPDHidMod.cmd, OPDHidKey.z, "arrow.uturn.backward", "撤销", 0.72),
                        combo("qt_copy",  OPDHidMod.cmd, OPDHidKey.c, "doc.on.doc",           "复制", 0.72),
                        combo("qt_paste", OPDHidMod.cmd, OPDHidKey.v, "doc.on.clipboard",     "粘贴", 0.72),
                    ]
                }
                for idx in 0..<3 {
                    let text = idx < quickTypeCandidates.count ? quickTypeCandidates[idx] : ""
                    let label = text.isEmpty ? "—" : (idx == 0 && quickTypeCandidates.count > 1 ? "\"\(text)\"" : text)
                    keys.append(OPDKeySpec(
                        id: "qt_cand_\(idx)",
                        role: .quickTypeCandidate(index: idx, text: text),
                        style: .shortcut,
                        weight: compact ? 1.55 : 2.10,
                        secondaryHint: label
                    ))
                }
            } else if compact {
                keys += [
                    combo("qd_esc",   0,             OPDHidKey.escape, nil,                     "Esc",  0.84),
                    combo("qd_copy",  OPDHidMod.cmd, OPDHidKey.c,      nil,                     "⌘C",   0.84),
                    combo("qd_paste", OPDHidMod.cmd, OPDHidKey.v,      nil,                     "⌘V",   0.84),
                    combo("qd_undo",  OPDHidMod.cmd, OPDHidKey.z,      nil,                     "⌘Z",   0.84),
                    combo("qd_tab",   OPDHidMod.cmd, OPDHidKey.tab,    nil,                     "⌘Tab", 0.96),
                    combo("qd_spot",  OPDHidMod.cmd, OPDHidKey.space,  "magnifyingglass",       "聚焦", 0.88),
                ]
            } else {
                keys += [
                    combo("qd_esc",   0,                                 OPDHidKey.escape, nil,               "Esc",   0.78),
                    combo("qd_copy",  OPDHidMod.cmd,                     OPDHidKey.c,      nil,               "⌘C",    0.78),
                    combo("qd_paste", OPDHidMod.cmd,                     OPDHidKey.v,      nil,               "⌘V",    0.78),
                    combo("qd_all",   OPDHidMod.cmd,                     OPDHidKey.a,      nil,               "⌘A",    0.76),
                    combo("qd_undo",  OPDHidMod.cmd,                     OPDHidKey.z,      nil,               "⌘Z",    0.76),
                    combo("qd_save",  OPDHidMod.cmd,                     OPDHidKey.s,      nil,               "⌘S",    0.76),
                    combo("qd_close", OPDHidMod.cmd,                     OPDHidKey.w,      nil,               "⌘W",    0.76),
                    combo("qd_quit",  OPDHidMod.cmd,                     OPDHidKey.q,      nil,               "⌘Q",    0.76),
                    combo("qd_tab",   OPDHidMod.cmd,                     OPDHidKey.tab,    nil,               "⌘Tab",  0.94),
                    combo("qd_spot",  OPDHidMod.cmd,                     OPDHidKey.space,  "magnifyingglass", "聚焦",  0.86),
                    combo("qd_shot",  OPDHidMod.shift | OPDHidMod.cmd,   OPDHidKey.num4,   "camera.viewfinder","⇧⌘4",  0.90),
                    combo("qd_fq",    OPDHidMod.opt | OPDHidMod.cmd,     OPDHidKey.escape, nil,               "⌥⌘Esc", 1.02),
                ]
            }
            keys.append(OPDKeySpec(
                id: "qt_combo_deck",
                role: .comboDeck,
                style: .accent,
                weight: compact ? 0.95 : 1.08,
                sfSymbol: "command.square.fill",
                secondaryHint: "组合键"
            ))

        case .daily:
            if compact {
                keys += [
                    combo("sc_esc",  0,                OPDHidKey.escape, "escape",               "Esc",  0.82),
                    combo("sc_undo", OPDHidMod.cmd,    OPDHidKey.z,      "arrow.uturn.backward", "撤销",  0.82),
                    combo("sc_copy", OPDHidMod.cmd,    OPDHidKey.c,      "doc.on.doc",           "复制",  0.82),
                    combo("sc_paste",OPDHidMod.cmd,    OPDHidKey.v,      "doc.on.clipboard",     "粘贴",  0.82),
                    combo("sc_all",  OPDHidMod.cmd,    OPDHidKey.a,      nil,                    "⌘A",   0.78),
                    combo("sc_tab",  OPDHidMod.cmd,    OPDHidKey.tab,    "square.on.square",     "⌘Tab", 0.88),
                ]
            } else {
                keys += [
                    combo("sc_esc",   0,                                 OPDHidKey.escape, "escape",               "Esc",   0.76),
                    combo("sc_undo",  OPDHidMod.cmd,                     OPDHidKey.z,      "arrow.uturn.backward", "撤销",  0.76),
                    combo("sc_redo",  OPDHidMod.cmd | OPDHidMod.shift,   OPDHidKey.z,      "arrow.uturn.forward",  "重做",  0.76),
                    combo("sc_cut",   OPDHidMod.cmd,                     OPDHidKey.x,      "scissors",             "剪切",  0.76),
                    combo("sc_copy",  OPDHidMod.cmd,                     OPDHidKey.c,      "doc.on.doc",           "复制",  0.76),
                    combo("sc_paste", OPDHidMod.cmd,                     OPDHidKey.v,      "doc.on.clipboard",     "粘贴",  0.76),
                    combo("sc_all",   OPDHidMod.cmd,                     OPDHidKey.a,      nil,                    "⌘A",    0.70),
                    combo("sc_find",  OPDHidMod.cmd,                     OPDHidKey.f,      "magnifyingglass",      "查找",  0.76),
                    combo("sc_spot",  OPDHidMod.cmd,                     OPDHidKey.space,  "sparkle.magnifyingglass","聚焦", 0.76),
                    combo("sc_swapp", OPDHidMod.cmd,                     OPDHidKey.tab,    "square.on.square",     "⌘Tab",  0.84),
                    combo("sc_full",  OPDHidMod.ctrl | OPDHidMod.cmd,    OPDHidKey.f,      nil,                    "⌃⌘F",   0.78),
                    combo("sc_quit",  OPDHidMod.cmd,                     OPDHidKey.q,      nil,                    "⌘Q",    0.70),
                    combo("sc_close", OPDHidMod.cmd,                     OPDHidKey.w,      "xmark",                "⌘W",    0.72),
                ]
                for (idx, c) in customSlots.prefix(2).enumerated() {
                    keys.append(combo("sc_custom_\(idx)", c.mods, c.usage, c.symbol, c.label, 0.80))
                }
            }
            keys.append(OPDKeySpec(
                id: "sc_combo_deck",
                role: .comboDeck,
                style: .accent,
                weight: compact ? 0.92 : 0.96,
                sfSymbol: "command.square.fill",
                secondaryHint: "组合键"
            ))

        case .terminal:
            if compact {
                keys += [
                    combo("tm_cc",   OPDHidMod.ctrl, OPDHidKey.c, nil, "⌃C", 0.80),
                    combo("tm_cd",   OPDHidMod.ctrl, OPDHidKey.d, nil, "⌃D", 0.80),
                    combo("tm_cl",   OPDHidMod.ctrl, OPDHidKey.l, nil, "⌃L", 0.80),
                    combo("tm_cr",   OPDHidMod.ctrl, OPDHidKey.r, nil, "⌃R", 0.80),
                    OPDKeySpec(id: "tm_fdel", role: .forwardDelete, style: .shortcut, weight: 0.86, sfSymbol: "delete.right"),
                    combo("tm_home", 0, OPDHidKey.home, nil, "Home", 0.86),
                    combo("tm_end",  0, OPDHidKey.end,  nil, "End",  0.80),
                ]
            } else {
                keys += [
                    combo("tm_cc",   OPDHidMod.ctrl, OPDHidKey.c, nil, "⌃C", 0.72),
                    combo("tm_cd",   OPDHidMod.ctrl, OPDHidKey.d, nil, "⌃D", 0.72),
                    combo("tm_cz",   OPDHidMod.ctrl, OPDHidKey.z, nil, "⌃Z", 0.72),
                    combo("tm_cl",   OPDHidMod.ctrl, OPDHidKey.l, nil, "⌃L", 0.72),
                    combo("tm_ca",   OPDHidMod.ctrl, OPDHidKey.a, nil, "⌃A", 0.72),
                    combo("tm_ce",   OPDHidMod.ctrl, OPDHidKey.e, nil, "⌃E", 0.72),
                    combo("tm_cr",   OPDHidMod.ctrl, OPDHidKey.r, nil, "⌃R", 0.72),
                    combo("tm_ck",   OPDHidMod.cmd,  OPDHidKey.k, nil, "⌘K", 0.72),
                    OPDKeySpec(id: "tm_fdel", role: .forwardDelete, style: .shortcut, weight: 0.84, sfSymbol: "delete.right"),
                    combo("tm_home", 0, OPDHidKey.home,     nil, "Home", 0.82),
                    combo("tm_end",  0, OPDHidKey.end,      nil, "End",  0.74),
                    combo("tm_pgup", 0, OPDHidKey.pageUp,   nil, "PgUp", 0.82),
                    combo("tm_pgdn", 0, OPDHidKey.pageDown, nil, "PgDn", 0.82),
                    combo("tm_fq",   OPDHidMod.opt | OPDHidMod.cmd,   OPDHidKey.escape, "xmark.octagon",     "⌥⌘Esc", 0.90),
                    combo("tm_shot", OPDHidMod.shift | OPDHidMod.cmd, OPDHidKey.num4,   "camera.viewfinder", "⇧⌘4",   0.84),
                    combo("tm_lock", OPDHidMod.ctrl | OPDHidMod.cmd,  OPDHidKey.q,      "lock.fill",         "锁屏",  0.80),
                ]
            }

        case .functionKeys:
            let count = compact ? 8 : 12
            for i in 0..<count {
                let usage = OPDHidKey.f1 + UInt8(i)
                keys.append(combo("fn_f\(i+1)", 0, usage, nil, "F\(i+1)", 0.78))
            }
        }
        if isSplit && !compact {
            let splitIdx = max(1, (keys.count + 1) / 2)
            return normalizeSplitRow(
                left: Array(keys.prefix(splitIdx)),
                right: Array(keys.suffix(keys.count - splitIdx)),
                gapID: "split_gap_sc"
            )
        }
        return keys
    }

    /// Normalize left & right wings of a split thumb keyboard row to exact 40.5% / 19.0% / 40.5% proportions
    /// so every single row (including the QuickType bar) aligns cleanly inside the dual Liquid Glass cards.
    private static func normalizeSplitRow(left: [OPDKeySpec], right: [OPDKeySpec], gapID: String) -> [OPDKeySpec] {
        let targetWing: CGFloat = 40.5
        let gapWeight: CGFloat = 19.0
        let leftSum = max(0.01, left.reduce(0) { $0 + $1.weight })
        let rightSum = max(0.01, right.reduce(0) { $0 + $1.weight })
        let scaledLeft = left.map { k in
            OPDKeySpec(id: k.id, role: k.role, style: k.style, weight: k.weight * (targetWing / leftSum), sfSymbol: k.sfSymbol, secondaryHint: k.secondaryHint)
        }
        let scaledRight = right.map { k in
            OPDKeySpec(id: k.id, role: k.role, style: k.style, weight: k.weight * (targetWing / rightSum), sfSymbol: k.sfSymbol, secondaryHint: k.secondaryHint)
        }
        let gap = OPDKeySpec(id: gapID, role: .spacer, style: .standard, weight: gapWeight)
        return scaledLeft + [gap] + scaledRight
    }

    /// Build the 4 main keyboard rows (below the Shortcut Bar) matching iPadOS 26/27 5-row keyboard.
    static func mainRows(
        layer: OPDKeyboardLayer,
        isChinese: Bool,
        compact: Bool,
        isSplit: Bool = false,
        contextKind: OPDInputContextKind = .normal
    ) -> [[OPDKeySpec]] {
        let baseRows: [[OPDKeySpec]]
        switch layer {
        case .letters:
            baseRows = letterRows(isChinese: isChinese, compact: compact, contextKind: contextKind)
        case .numbers:
            baseRows = numberRows(isChinese: isChinese, compact: compact, contextKind: contextKind)
        case .symbols:
            baseRows = symbolRows(isChinese: isChinese, compact: compact, contextKind: contextKind)
        }
        guard isSplit && !compact else { return baseRows }
        return baseRows.enumerated().map { (rIdx, row) in
            var left: [OPDKeySpec] = []
            var right: [OPDKeySpec] = []
            if rIdx == 3 {
                // Keep .?123 / Globe / Emoji / Mic / Space on left wing, Space / Arrows / Dismiss on right wing
                let spaceIdx = row.firstIndex(where: { $0.role == .space }) ?? (row.count / 2)
                left = Array(row.prefix(spaceIdx)) + [OPDKeySpec(id: "space_l", role: .space, style: .spacebar, weight: 2.1)]
                right = [OPDKeySpec(id: "space_r", role: .space, style: .spacebar, weight: 2.1)] + Array(row.suffix(from: min(row.count, spaceIdx + 1)))
            } else {
                let splitIdx = max(1, (row.count + 1) / 2)
                left = Array(row.prefix(splitIdx))
                right = Array(row.suffix(row.count - splitIdx))
            }
            return normalizeSplitRow(left: left, right: right, gapID: "split_gap_\(rIdx)")
        }
    }

    private static func letterRows(isChinese: Bool, compact: Bool, contextKind: OPDInputContextKind = .normal) -> [[OPDKeySpec]] {
        let r1: [OPDKeySpec] = (compact ? [] : [
            OPDKeySpec(id: "tab", role: .tab, style: .function, weight: 1.25, sfSymbol: "arrow.right.to.line"),
        ]) + [
            flick("q", 0x14, "q", "Q", "1", OPDHidKey.num1, false, [v("1", OPDHidKey.num1, 0), v("`", OPDHidKey.grave, 0)]),
            flick("w", 0x1A, "w", "W", "2", OPDHidKey.num2, false),
            flick("e", 0x08, "e", "E", "3", OPDHidKey.num3, false, [v("3", OPDHidKey.num3, 0), v("=", OPDHidKey.equal, 0)]),
            flick("r", 0x15, "r", "R", "4", OPDHidKey.num4, false),
            flick("t", 0x17, "t", "T", "5", OPDHidKey.num5, false),
            flick("y", 0x1C, "y", "Y", "6", OPDHidKey.num6, false),
            flick("u", 0x18, "u", "U", "7", OPDHidKey.num7, false),
            flick("i", 0x0C, "i", "I", "8", OPDHidKey.num8, false),
            flick("o", 0x12, "o", "O", "9", OPDHidKey.num9, false),
            flick("p", 0x13, "p", "P", "0", OPDHidKey.num0, false),
        ] + [
            OPDKeySpec(id: "bs", role: .backspace, style: .function, weight: compact ? 1.35 : 1.45, sfSymbol: "delete.left"),
        ]

        let r2: [OPDKeySpec] = (compact ? [] : [
            OPDKeySpec(id: "caps", role: .capsLock, style: .function, weight: 1.55, sfSymbol: "capslock"),
        ]) + [
            flick("a", 0x04, "a", "A", "@", OPDHidKey.num2, true),
            flick("s", 0x16, "s", "S", "#", OPDHidKey.num3, true),
            flick("d", 0x07, "d", "D", "$", OPDHidKey.num4, true),
            flick("f", 0x09, "f", "F", "&", OPDHidKey.num7, true),
            flick("g", 0x0A, "g", "G", "*", OPDHidKey.num8, true),
            flick("h", 0x0B, "h", "H", isChinese ? "（" : "(", OPDHidKey.num9, true, [v("(", OPDHidKey.num9, OPDHidMod.shift), v("[", OPDHidKey.lBracket, 0), v("{", OPDHidKey.lBracket, OPDHidMod.shift)]),
            flick("j", 0x0D, "j", "J", isChinese ? "）" : ")", OPDHidKey.num0, true, [v(")", OPDHidKey.num0, OPDHidMod.shift), v("]", OPDHidKey.rBracket, 0), v("}", OPDHidKey.rBracket, OPDHidMod.shift)]),
            flick("k", 0x0E, "k", "K", "'", OPDHidKey.quote, false),
            flick("l", 0x0F, "l", "L", isChinese ? "“" : "\"", OPDHidKey.quote, true),
        ] + [
            OPDKeySpec(id: "ret", role: .enter, style: .accent, weight: compact ? 1.45 : 1.65, sfSymbol: contextKind == .search ? "magnifyingglass" : "return", secondaryHint: contextKind == .search ? "搜索" : nil),
        ]

        let commaLbl = isChinese ? "，" : ","
        let dotLbl   = isChinese ? "。" : "."
        let slashLbl = isChinese ? "、" : "/"
        let exclamLbl = isChinese ? "！" : "!"
        let questLbl  = isChinese ? "？" : "?"

        var r3: [OPDKeySpec] = [
            OPDKeySpec(id: "lshift", role: .modifier(bit: OPDHidMod.shift, symbol: "shift", compactLabel: "⇧"), style: .function, weight: compact ? 1.30 : 1.45, sfSymbol: "shift"),
            flick("z", 0x1D, "z", "Z", "%", OPDHidKey.num5, true),
            flick("x", 0x1B, "x", "X", "-", OPDHidKey.minus, false),
            flick("c", 0x06, "c", "C", "+", OPDHidKey.equal, true),
            flick("v", 0x19, "v", "V", "=", OPDHidKey.equal, false),
            flick("b", 0x05, "b", "B", slashLbl, OPDHidKey.slash, false),
            flick("n", 0x11, "n", "N", isChinese ? "；" : ";", OPDHidKey.semicolon, false),
            flick("m", 0x10, "m", "M", isChinese ? "：" : ":", OPDHidKey.semicolon, true),
        ]
        if !compact {
            r3 += [
                OPDKeySpec(id: "comma", role: .character(usage: OPDHidKey.comma, primaryShift: false, label: commaLbl, shiftedLabel: isChinese ? "《" : "<", flickLabel: exclamLbl, flickUsage: OPDHidKey.num1, flickShift: true, variants: [
                    v(commaLbl, OPDHidKey.comma, 0),
                    v(isChinese ? "《" : "<", OPDHidKey.comma, OPDHidMod.shift),
                    v(exclamLbl, OPDHidKey.num1, OPDHidMod.shift),
                    v(isChinese ? "；" : ";", OPDHidKey.semicolon, 0),
                ])),
                OPDKeySpec(id: "dot", role: .character(usage: OPDHidKey.period, primaryShift: false, label: dotLbl, shiftedLabel: isChinese ? "》" : ">", flickLabel: questLbl, flickUsage: OPDHidKey.slash, flickShift: true, variants: [
                    v(dotLbl, OPDHidKey.period, 0),
                    v(isChinese ? "》" : ">", OPDHidKey.period, OPDHidMod.shift),
                    v(questLbl, OPDHidKey.slash, OPDHidMod.shift),
                    v(isChinese ? "：" : ":", OPDHidKey.semicolon, OPDHidMod.shift),
                ])),
                OPDKeySpec(id: "slash", role: .character(usage: OPDHidKey.slash, primaryShift: false, label: slashLbl, shiftedLabel: questLbl, flickLabel: "\\", flickUsage: OPDHidKey.backslash, flickShift: false, variants: [
                    v(slashLbl, OPDHidKey.slash, 0),
                    v(questLbl, OPDHidKey.slash, OPDHidMod.shift),
                    v("\\", OPDHidKey.backslash, 0),
                    v("|", OPDHidKey.backslash, OPDHidMod.shift),
                ])),
            ]
        }
        r3.append(OPDKeySpec(id: "rshift", role: .modifier(bit: OPDHidMod.shift, symbol: "shift", compactLabel: "⇧"), style: .function, weight: compact ? 1.30 : 1.45, sfSymbol: "shift"))

        let r4 = bottomRow(layer: .letters, compact: compact, contextKind: contextKind)
        return [r1, r2, r3, r4]
    }

    private static func numberRows(isChinese: Bool, compact: Bool, contextKind: OPDInputContextKind = .normal) -> [[OPDKeySpec]] {
        let r1: [OPDKeySpec] = (compact ? [] : [
            OPDKeySpec(id: "tab", role: .tab, style: .function, weight: 1.25, sfSymbol: "arrow.right.to.line"),
        ]) + [
            sym("1", OPDHidKey.num1, false, "1", "!"),
            sym("2", OPDHidKey.num2, false, "2", "@"),
            sym("3", OPDHidKey.num3, false, "3", "#"),
            sym("4", OPDHidKey.num4, false, "4", "$"),
            sym("5", OPDHidKey.num5, false, "5", "%"),
            sym("6", OPDHidKey.num6, false, "6", "^"),
            sym("7", OPDHidKey.num7, false, "7", "&"),
            sym("8", OPDHidKey.num8, false, "8", "*"),
            sym("9", OPDHidKey.num9, false, "9", "("),
            sym("0", OPDHidKey.num0, false, "0", ")"),
        ] + [
            OPDKeySpec(id: "bs", role: .backspace, style: .function, weight: compact ? 1.35 : 1.45, sfSymbol: "delete.left"),
        ]

        let r2: [OPDKeySpec] = (compact ? [] : [
            OPDKeySpec(id: "sym_sw1", role: .layerSwitch(target: .symbols, label: "#+="), style: .function, weight: 1.55),
        ]) + [
            sym("at",     OPDHidKey.num2,      true,  "@"),
            sym("hash",   OPDHidKey.num3,      true,  "#"),
            sym("dollar", OPDHidKey.num4,      true,  isChinese ? "¥" : "$"),
            sym("amp",    OPDHidKey.num7,      true,  "&"),
            sym("star",   OPDHidKey.num8,      true,  "*"),
            sym("lparen", OPDHidKey.num9,      true,  isChinese ? "（" : "("),
            sym("rparen", OPDHidKey.num0,      true,  isChinese ? "）" : ")"),
            sym("quote",  OPDHidKey.quote,     false, "'"),
            sym("dquote", OPDHidKey.quote,     true,  isChinese ? "“”" : "\""),
        ] + [
            OPDKeySpec(id: "ret", role: .enter, style: .accent, weight: compact ? 1.45 : 1.65, sfSymbol: "return"),
        ]

        var r3: [OPDKeySpec] = [
            OPDKeySpec(id: "sym_sw2", role: .layerSwitch(target: .symbols, label: "#+="), style: .function, weight: compact ? 1.30 : 1.45),
            sym("pct",   OPDHidKey.num5,      true,  "%"),
            sym("minus", OPDHidKey.minus,     false, "-"),
            sym("plus",  OPDHidKey.equal,     true,  "+"),
            sym("eq",    OPDHidKey.equal,     false, "="),
            sym("slash", OPDHidKey.slash,     false, isChinese ? "、" : "/"),
            sym("semi",  OPDHidKey.semicolon, false, isChinese ? "；" : ";"),
            sym("colon", OPDHidKey.semicolon, true,  isChinese ? "：" : ":"),
        ]
        if !compact {
            r3 += [
                sym("bang",  OPDHidKey.num1,   true,  isChinese ? "！" : "!"),
                sym("quest", OPDHidKey.slash,  true,  isChinese ? "？" : "?"),
                sym("comma", OPDHidKey.comma,  false, isChinese ? "，" : ","),
            ]
        }
        r3.append(OPDKeySpec(id: "sym_sw3", role: .layerSwitch(target: .symbols, label: "#+="), style: .function, weight: compact ? 1.30 : 1.45))

        return [r1, r2, r3, bottomRow(layer: .numbers, compact: compact, contextKind: contextKind)]
    }

    private static func symbolRows(isChinese: Bool, compact: Bool, contextKind: OPDInputContextKind = .normal) -> [[OPDKeySpec]] {
        let r1: [OPDKeySpec] = (compact ? [] : [
            OPDKeySpec(id: "tab", role: .tab, style: .function, weight: 1.25, sfSymbol: "arrow.right.to.line"),
        ]) + [
            sym("lb",    OPDHidKey.lBracket,  false, isChinese ? "【" : "["),
            sym("rb",    OPDHidKey.rBracket,  false, isChinese ? "】" : "]"),
            sym("lbr",   OPDHidKey.lBracket,  true,  "{"),
            sym("rbr",   OPDHidKey.rBracket,  true,  "}"),
            sym("hash2", OPDHidKey.num3,      true,  "#"),
            sym("pct2",  OPDHidKey.num5,      true,  "%"),
            sym("caret", OPDHidKey.num6,      true,  "^"),
            sym("star2", OPDHidKey.num8,      true,  "*"),
            sym("plus2", OPDHidKey.equal,     true,  "+"),
            sym("eq2",   OPDHidKey.equal,     false, "="),
        ] + [
            OPDKeySpec(id: "bs", role: .backspace, style: .function, weight: compact ? 1.35 : 1.45, sfSymbol: "delete.left"),
        ]

        let r2: [OPDKeySpec] = (compact ? [] : [
            OPDKeySpec(id: "num_sw1", role: .layerSwitch(target: .numbers, label: "123"), style: .function, weight: 1.55),
        ]) + [
            sym("under", OPDHidKey.minus,     true,  "_"),
            sym("bsl",   OPDHidKey.backslash, false, "\\"),
            sym("pipe",  OPDHidKey.backslash, true,  "|"),
            sym("tilde", OPDHidKey.grave,     true,  "~"),
            sym("lt",    OPDHidKey.comma,     true,  isChinese ? "《" : "<"),
            sym("gt",    OPDHidKey.period,    true,  isChinese ? "》" : ">"),
            sym("grave", OPDHidKey.grave,     false, "`"),
            sym("dot2",  OPDHidKey.period,    false, isChinese ? "。" : "."),
            sym("cma2",  OPDHidKey.comma,     false, isChinese ? "，" : ","),
        ] + [
            OPDKeySpec(id: "ret", role: .enter, style: .accent, weight: compact ? 1.45 : 1.65, sfSymbol: "return"),
        ]

        var r3: [OPDKeySpec] = [
            OPDKeySpec(id: "num_sw2", role: .layerSwitch(target: .numbers, label: "123"), style: .function, weight: compact ? 1.30 : 1.45),
            sym("s_bang", OPDHidKey.num1,      true,  isChinese ? "！" : "!"),
            sym("s_qst",  OPDHidKey.slash,     true,  isChinese ? "？" : "?"),
            sym("s_at",   OPDHidKey.num2,      true,  "@"),
            sym("s_dlr",  OPDHidKey.num4,      true,  "$"),
            sym("s_amp",  OPDHidKey.num7,      true,  "&"),
            sym("s_qt",   OPDHidKey.quote,     false, "'"),
            sym("s_dqt",  OPDHidKey.quote,     true,  "\""),
        ]
        if !compact {
            r3 += [
                sym("s_sl",  OPDHidKey.slash,     false, "/"),
                sym("s_col", OPDHidKey.semicolon, true,  ":"),
                sym("s_sem", OPDHidKey.semicolon, false, ";"),
            ]
        }
        r3.append(OPDKeySpec(id: "num_sw3", role: .layerSwitch(target: .numbers, label: "123"), style: .function, weight: compact ? 1.30 : 1.45))

        return [r1, r2, r3, bottomRow(layer: .symbols, compact: compact, contextKind: contextKind)]
    }

    private static func bottomRow(layer: OPDKeyboardLayer, compact: Bool, contextKind: OPDInputContextKind = .normal) -> [OPDKeySpec] {
        let swTarget: OPDKeyboardLayer = (layer == .letters) ? .numbers : .letters
        let swLabel = (layer == .letters) ? ".?123" : "ABC"
        if compact {
            return [
                OPDKeySpec(id: "layer_l", role: .layerSwitch(target: swTarget, label: swLabel), style: .function, weight: 1.25),
                OPDKeySpec(id: "globe",   role: .globe, style: .function, weight: 1.0, sfSymbol: "globe"),
                OPDKeySpec(id: "emoji",   role: .emoji, style: .function, weight: 0.90, sfSymbol: "face.smiling"),
                OPDKeySpec(id: "space",   role: .space, style: .spacebar, weight: 3.95),
                OPDKeySpec(id: "arr_l",   role: .arrow(usage: OPDHidKey.leftArrow, symbol: "arrow.left"), style: .function, weight: 0.85, sfSymbol: "arrow.left"),
                OPDKeySpec(id: "arr_r",   role: .arrow(usage: OPDHidKey.rightArrow, symbol: "arrow.right"), style: .function, weight: 0.85, sfSymbol: "arrow.right"),
                OPDKeySpec(id: "dismiss", role: .dismiss, style: .function, weight: 1.15, sfSymbol: "keyboard.chevron.compact.down"),
            ]
        }
        var row: [OPDKeySpec] = [
            OPDKeySpec(id: "layer_l", role: .layerSwitch(target: swTarget, label: swLabel), style: .function, weight: 1.12),
            OPDKeySpec(id: "globe",   role: .globe, style: .function, weight: 0.95, sfSymbol: "globe"),
            OPDKeySpec(id: "emoji",   role: .emoji, style: .function, weight: 0.88, sfSymbol: "face.smiling"),
            OPDKeySpec(id: "dict",    role: .dictation, style: .function, weight: 0.86, sfSymbol: "mic"),
            OPDKeySpec(id: "ctrl_l",  role: .modifier(bit: OPDHidMod.ctrl, symbol: "control", compactLabel: "⌃"), style: .function, weight: 0.84, sfSymbol: "control"),
            OPDKeySpec(id: "opt_l",   role: .modifier(bit: OPDHidMod.opt,  symbol: "option",  compactLabel: "⌥"), style: .function, weight: 0.84, sfSymbol: "option"),
            OPDKeySpec(id: "cmd_l",   role: .modifier(bit: OPDHidMod.cmd,  symbol: "command", compactLabel: "⌘"), style: .function, weight: 0.92, sfSymbol: "command"),
        ]
        if contextKind == .url {
            row.append(OPDKeySpec(id: "space", role: .space, style: .spacebar, weight: 3.0))
            row.append(OPDKeySpec(id: "url_sl", role: .literalText("/"), style: .function, weight: 0.82))
            row.append(OPDKeySpec(id: "url_com", role: .literalText(".com"), style: .function, weight: 1.18))
        } else if contextKind == .email {
            row.append(OPDKeySpec(id: "space", role: .space, style: .spacebar, weight: 3.1))
            row.append(OPDKeySpec(id: "em_at", role: .literalText("@"), style: .function, weight: 0.90))
            row.append(OPDKeySpec(id: "em_dot", role: .literalText("."), style: .function, weight: 0.90))
        } else {
            row.append(OPDKeySpec(id: "space", role: .space, style: .spacebar, weight: 4.15))
        }
        row += [
            OPDKeySpec(id: "arr_l",   role: .arrow(usage: OPDHidKey.leftArrow,  symbol: "arrow.left"),  style: .function, weight: 0.80, sfSymbol: "arrow.left"),
            OPDKeySpec(id: "arr_u",   role: .arrow(usage: OPDHidKey.upArrow,    symbol: "arrow.up"),    style: .function, weight: 0.80, sfSymbol: "arrow.up"),
            OPDKeySpec(id: "arr_d",   role: .arrow(usage: OPDHidKey.downArrow,  symbol: "arrow.down"),  style: .function, weight: 0.80, sfSymbol: "arrow.down"),
            OPDKeySpec(id: "arr_r",   role: .arrow(usage: OPDHidKey.rightArrow, symbol: "arrow.right"), style: .function, weight: 0.80, sfSymbol: "arrow.right"),
            OPDKeySpec(id: "dismiss", role: .dismiss, style: .function, weight: 1.10, sfSymbol: "keyboard.chevron.compact.down"),
        ]
        return row
    }

    private static func mergedIPadVariants(for keyLabel: String, explicit: [OPDKeyVariant]) -> [OPDKeyVariant] {
        var out = explicit
        var seen = Set(explicit.map { $0.display })
        for sym in OPDIPadOSVariants.variants(for: keyLabel) {
            if seen.insert(sym).inserted {
                out.append(OPDKeyVariant(display: sym, usage: 0, mods: 0, unicodeText: sym))
            }
        }
        return Array(out.prefix(10))
    }

    private static func flick(
        _ id: String,
        _ usage: UInt8,
        _ lower: String,
        _ upper: String,
        _ flickLbl: String,
        _ flickUsage: UInt8,
        _ flickShift: Bool,
        _ variants: [OPDKeyVariant] = []
    ) -> OPDKeySpec {
        let allVars = mergedIPadVariants(for: lower, explicit: variants)
        return OPDKeySpec(
            id: id,
            role: .character(
                usage: usage,
                primaryShift: false,
                label: lower,
                shiftedLabel: upper,
                flickLabel: flickLbl,
                flickUsage: flickUsage,
                flickShift: flickShift,
                variants: allVars
            ),
            style: .standard,
            weight: 1.0
        )
    }

    private static func sym(
        _ id: String,
        _ usage: UInt8,
        _ shift: Bool,
        _ label: String,
        _ flickLbl: String? = nil
    ) -> OPDKeySpec {
        OPDKeySpec(
            id: id,
            role: .character(
                usage: usage,
                primaryShift: shift,
                label: label,
                shiftedLabel: label,
                flickLabel: flickLbl,
                flickUsage: nil,
                flickShift: false,
                variants: []
            ),
            style: .standard,
            weight: 1.0
        )
    }

    private static func combo(
        _ id: String,
        _ mods: UInt8,
        _ usage: UInt8,
        _ symbol: String?,
        _ label: String,
        _ weight: CGFloat
    ) -> OPDKeySpec {
        OPDKeySpec(
            id: id,
            role: .combo(mods: mods, usage: usage, symbol: symbol, label: label),
            style: .shortcut,
            weight: weight,
            sfSymbol: symbol
        )
    }

    private static func v(_ display: String, _ usage: UInt8, _ mods: UInt8) -> OPDKeyVariant {
        OPDKeyVariant(display: display, usage: usage, mods: mods)
    }
}
