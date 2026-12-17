// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M4.1: Standalone macOS 27 Liquid Glass "OPPO Pad 控制中心" Window
// Uses NavigationSplitView with native floating Liquid Glass sidebar,
// adaptive Light/Dark appearance, toolbar history window picker & report export.

import AppKit
import SwiftUI

enum OPDControlCenterSection: String, CaseIterable, Identifiable {
    case overview
    case touch
    case keyboard
    case display
    case power

    var id: String { rawValue }
    var title: String {
        switch self {
        case .overview: return "硬件总览"
        case .touch:    return "触控与手势"
        case .keyboard: return "虚拟键盘"
        case .display:  return "显示与传感"
        case .power:    return "电源与系统"
        }
    }
    var symbol: String {
        switch self {
        case .overview: return "gauge.with.dots.needle.67percent"
        case .touch:    return "hand.point.up.left.and.text"
        case .keyboard: return "keyboard"
        case .display:  return "display"
        case .power:    return "battery.75percent"
        }
    }
}

@available(macOS 26.0, *)
struct OPDMainWindowView: View {
    @ObservedObject var store: TouchControlStore
    @ObservedObject var kbd: OPDKeyboardController
    @ObservedObject var telemetry: OPDTelemetryStore
    @Binding var selection: OPDControlCenterSection

    @State private var exportAlertTitle = ""
    @State private var exportAlertMsg = ""
    @State private var showExportAlert = false

    var body: some View {
        NavigationSplitView {
            List(OPDControlCenterSection.allCases, selection: $selection) { sec in
                Label(sec.title, systemImage: sec.symbol)
                    .tag(sec)
            }
            .navigationSplitViewColumnWidth(min: 170, ideal: 190, max: 230)
            .listStyle(.sidebar)
        } detail: {
            Group {
                switch selection {
                case .overview:
                    OPDHardwareMonitorView(telemetry: telemetry)
                case .touch:
                    OPDTouchSettingsView(store: store, kbd: kbd)
                case .keyboard:
                    OPDKeyboardSettingsView(store: store, kbd: kbd)
                case .display:
                    OPDDisplaySensorsSettingsView(store: store, telemetry: telemetry)
                case .power:
                    OPDPowerSystemSettingsView(store: store, telemetry: telemetry)
                }
            }
            .navigationTitle(selection.title)
            .frame(maxWidth: .infinity, maxHeight: .infinity)
        }
        .toolbar {
            ToolbarItemGroup(placement: .automatic) {
                if selection == .overview {
                    Picker("时间窗", selection: $telemetry.historyWindow) {
                        ForEach(OPDHistoryWindow.allCases) { w in
                            Text(w.label).tag(w)
                        }
                    }
                    .pickerStyle(.segmented)
                    .frame(width: 148)
                }
                Button {
                    exportReport()
                } label: {
                    Label("导出报告", systemImage: "square.and.arrow.up")
                }
                .help("在桌面生成脱敏硬件体检报告 (.json + .md)")
            }
        }
        .alert(exportAlertTitle, isPresented: $showExportAlert) {
            Button("好", role: .cancel) {}
        } message: {
            Text(exportAlertMsg)
        }
    }

    private func exportReport() {
        do {
            let base = try telemetry.bridge.exportSanitizedReport()
            exportAlertTitle = "体检报告已导出"
            exportAlertMsg = "已保存至桌面（已脱敏）：\n\(URL(fileURLWithPath: base).lastPathComponent).json\n\(URL(fileURLWithPath: base).lastPathComponent).md"
        } catch {
            exportAlertTitle = "导出失败"
            exportAlertMsg = error.localizedDescription
        }
        showExportAlert = true
    }
}

@available(macOS 26.0, *)
@MainActor
final class OPDMainWindowController: NSObject, NSWindowDelegate {
    private var window: NSWindow?
    var currentWindow: NSWindow? { window }
    private let store: TouchControlStore
    private let kbd: OPDKeyboardController
    private let telemetry: OPDTelemetryStore
    private let selectionBox = SelectionBox()
    private var onVisibilityChanged: (Bool) -> Void

    @MainActor
    final class SelectionBox: ObservableObject {
        @Published var section: OPDControlCenterSection = .overview
    }

    init(store: TouchControlStore,
         kbd: OPDKeyboardController,
         telemetry: OPDTelemetryStore,
         onVisibilityChanged: @escaping (Bool) -> Void) {
        self.store = store
        self.kbd = kbd
        self.telemetry = telemetry
        self.onVisibilityChanged = onVisibilityChanged
    }

    func show(section: OPDControlCenterSection) {
        selectionBox.section = section
        if section == .power {
            store.unlockStore.refresh()
        }
        if window == nil {
            createWindow()
        }
        guard let win = window else { return }
        if win.isMiniaturized { win.deminiaturize(nil) }
        win.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        onVisibilityChanged(true)
    }

    func hide() {
        window?.orderOut(nil)
        onVisibilityChanged(false)
    }

    private func createWindow() {
        let scr = NSScreen.main ?? NSScreen.screens.first
        let vf = scr?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1008, height: 672)
        let w = min(max(vf.width * 0.90, 620), 920)
        let h = min(max(vf.height * 0.88, 520), 680)
        let rect = NSRect(x: vf.midX - w * 0.5, y: vf.midY - h * 0.5, width: w, height: h)

        let win = NSWindow(
            contentRect: rect,
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        win.title = "OPPO Pad 控制中心"
        win.titlebarAppearsTransparent = true
        win.toolbarStyle = .unified
        win.isReleasedWhenClosed = false
        win.minSize = NSSize(width: 600, height: 480)
        win.delegate = self

        let wrapper = WrapperView(store: store, kbd: kbd, telemetry: telemetry, box: selectionBox)
        let host = NSHostingController(rootView: wrapper)
        win.contentViewController = host
        win.setFrame(rect, display: false)
        window = win
    }

    func windowWillClose(_ notification: Notification) {
        onVisibilityChanged(false)
    }

    func windowDidMiniaturize(_ notification: Notification) {
        onVisibilityChanged(false)
    }

    func windowDidDeminiaturize(_ notification: Notification) {
        onVisibilityChanged(true)
    }

    private struct WrapperView: View {
        @ObservedObject var store: TouchControlStore
        @ObservedObject var kbd: OPDKeyboardController
        @ObservedObject var telemetry: OPDTelemetryStore
        @ObservedObject var box: SelectionBox
        var body: some View {
            OPDMainWindowView(store: store, kbd: kbd, telemetry: telemetry, selection: $box.section)
        }
    }
}
