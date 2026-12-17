// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS Carbon Text Input Source (TIS) manager for OPD2515 Virtual Keyboard.
// Zero polling: strictly driven by kTISNotifySelectedKeyboardInputSourceChanged,
// kTISNotifyEnabledKeyboardInputSourcesChanged, and global flagsChanged events.

import AppKit
import Carbon
import Combine
import Foundation

struct OPDInputSourceItem: Identifiable, Equatable {
    let id: String
    let localizedName: String
    let shortName: String
    let isChinese: Bool
    let isSelected: Bool
}

@MainActor
final class OPDInputSourceManager: ObservableObject {
    @Published private(set) var sources: [OPDInputSourceItem] = []
    @Published private(set) var currentSourceID: String = ""
    @Published private(set) var currentSourceName: String = "ABC"
    @Published private(set) var isChineseActive: Bool = false
    @Published private(set) var isCapsLockOn: Bool = false

    var onChange: (() -> Void)?

    private var flagsMonitor: Any?
    private var dncObservers: [NSObjectProtocol] = []

    init() {
        refresh()
    }

    func start() {
        refresh()
        let dnc = DistributedNotificationCenter.default()
        let names = [
            Notification.Name(kTISNotifySelectedKeyboardInputSourceChanged as String),
            Notification.Name(kTISNotifyEnabledKeyboardInputSourcesChanged as String),
        ]
        for name in names {
            let obs = dnc.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in
                Task { @MainActor [weak self] in
                    self?.refresh()
                }
            }
            dncObservers.append(obs)
        }
        flagsMonitor = NSEvent.addGlobalMonitorForEvents(matching: .flagsChanged) { [weak self] ev in
            let caps = ev.modifierFlags.contains(.capsLock)
            Task { @MainActor [weak self] in
                guard let self, self.isCapsLockOn != caps else { return }
                self.isCapsLockOn = caps
                self.onChange?()
            }
        }
    }

    func stop() {
        let dnc = DistributedNotificationCenter.default()
        for obs in dncObservers { dnc.removeObserver(obs) }
        dncObservers.removeAll()
        if let m = flagsMonitor {
            NSEvent.removeMonitor(m)
            flagsMonitor = nil
        }
    }

    var isSecureEventInputEnabled: Bool {
        IsSecureEventInputEnabled()
    }

    func refresh() {
        let curRef = TISCopyCurrentKeyboardInputSource()?.takeRetainedValue()
        let curID = curRef.flatMap { stringProperty($0, key: kTISPropertyInputSourceID) } ?? ""

        let filter: [CFString: Any] = [
            kTISPropertyInputSourceCategory: kTISCategoryKeyboardInputSource as Any,
            kTISPropertyInputSourceIsEnabled: kCFBooleanTrue as Any,
            kTISPropertyInputSourceIsSelectCapable: kCFBooleanTrue as Any,
        ]
        var list: [OPDInputSourceItem] = []
        if let rawList = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource] {
            for src in rawList {
                guard let sid = stringProperty(src, key: kTISPropertyInputSourceID) else { continue }
                // Skip non-typing utility modes if any appear
                if sid.contains("PressAndHold") || sid.contains("CharacterPalette") { continue }
                let fullName = stringProperty(src, key: kTISPropertyLocalizedName) ?? sid
                let isZh = isChineseSource(id: sid, src: src)
                let item = OPDInputSourceItem(
                    id: sid,
                    localizedName: fullName,
                    shortName: makeShortName(id: sid, localized: fullName, isChinese: isZh),
                    isChinese: isZh,
                    isSelected: sid == curID
                )
                list.append(item)
            }
        }

        sources = list
        currentSourceID = curID
        if let active = list.first(where: { $0.isSelected }) {
            currentSourceName = active.shortName
            isChineseActive = active.isChinese
        } else if let curRef {
            let fullName = stringProperty(curRef, key: kTISPropertyLocalizedName) ?? "ABC"
            let isZh = isChineseSource(id: curID, src: curRef)
            currentSourceName = makeShortName(id: curID, localized: fullName, isChinese: isZh)
            isChineseActive = isZh
        }

        let hidFlags = CGEventSource.flagsState(.hidSystemState)
        isCapsLockOn = hidFlags.contains(.maskAlphaShift)
        onChange?()
    }

    /// Short press on Globe key: directly cycles Carbon TIS input source; falls back to
    /// HID Consumer 0x029D (Globe) when Secure Event Input blocks TIS selection.
    func cycleNextInputSource(hidFallback: () -> Void) {
        refresh()
        if isSecureEventInputEnabled || sources.count < 2 {
            hidFallback()
            return
        }
        let idx = sources.firstIndex(where: { $0.id == currentSourceID }) ?? -1
        let nextIdx = (idx + 1) % sources.count
        let targetID = sources[nextIdx].id
        if !selectInputSource(id: targetID) {
            hidFallback()
        }
    }

    @discardableResult
    func selectInputSource(id targetID: String) -> Bool {
        let filter: [CFString: Any] = [
            kTISPropertyInputSourceID: targetID,
        ]
        guard let rawList = TISCreateInputSourceList(filter as CFDictionary, false)?.takeRetainedValue() as? [TISInputSource],
              let target = rawList.first else {
            return false
        }
        let status = TISSelectInputSource(target)
        if status == noErr {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.04) { [weak self] in
                self?.refresh()
            }
            return true
        }
        return false
    }

    private func stringProperty(_ src: TISInputSource, key: CFString) -> String? {
        guard let ptr = TISGetInputSourceProperty(src, key) else { return nil }
        return Unmanaged<CFString>.fromOpaque(ptr).takeUnretainedValue() as String
    }

    private func isChineseSource(id: String, src: TISInputSource) -> Bool {
        let low = id.lowercased()
        if low.contains("scim") || low.contains("tcim") || low.contains("pinyin") ||
           low.contains("wubi") || low.contains("shuangpin") || low.contains("chinese") {
            return true
        }
        if let ptr = TISGetInputSourceProperty(src, kTISPropertyInputSourceLanguages) {
            let langs = Unmanaged<CFArray>.fromOpaque(ptr).takeUnretainedValue() as? [String] ?? []
            if langs.contains(where: { $0.hasPrefix("zh") }) { return true }
        }
        return false
    }

    private func makeShortName(id: String, localized: String, isChinese: Bool) -> String {
        let low = id.lowercased()
        if low.contains("itabc") || low.contains("pinyin") { return "简体拼音" }
        if low.contains("wubi") { return "五笔" }
        if low.hasSuffix(".abc") || localized == "ABC" { return "ABC" }
        if low.hasSuffix(".us") || localized == "U.S." { return "English" }
        if isChinese && localized.count > 8 { return "中文" }
        return localized
    }
}
