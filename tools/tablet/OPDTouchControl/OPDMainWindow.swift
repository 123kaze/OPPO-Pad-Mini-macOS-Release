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
private struct OPDSidebarListView: View {
    @ObservedObject var box: OPDMainWindowController.SelectionBox

    var body: some View {
        List(OPDControlCenterSection.allCases, selection: $box.section) { sec in
            Label(sec.title, systemImage: sec.symbol)
                .tag(sec)
        }
        .navigationSplitViewColumnWidth(min: 170, ideal: 190, max: 230)
        .listStyle(.sidebar)
    }
}

/// Persistent lazy-mounted AppKit container for the 5 Control Center tabs.
/// Keeps each tab's NSHostingView alive after first visit and switches visibility
/// via `NSView.isHidden`, eliminating per-click Form(.grouped)/SwiftUI teardown,
/// DisplayList recreation, and AppKit NSKeyValueDependency accumulation.
@available(macOS 26.0, *)
@MainActor
private final class OPDPersistentTabContainerView: NSView {
    private let store: TouchControlStore
    private let kbd: OPDKeyboardController
    private let telemetry: OPDTelemetryStore
    private var pages: [OPDControlCenterSection: NSView] = [:]
    private var activeSection: OPDControlCenterSection?

    init(store: TouchControlStore, kbd: OPDKeyboardController, telemetry: OPDTelemetryStore) {
        self.store = store
        self.kbd = kbd
        self.telemetry = telemetry
        super.init(frame: .zero)
        autoresizingMask = [.width, .height]
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) { fatalError() }

    override func layout() {
        super.layout()
        if let active = activeSection, let v = pages[active], v.frame != bounds {
            v.frame = bounds
        }
    }

    func select(_ section: OPDControlCenterSection) {
        let changed = (activeSection != section)
        activeSection = section
        telemetry.setMainWindowOverviewActive(section == .overview)

        let targetView: NSView
        if let existing = pages[section] {
            targetView = existing
        } else {
            let hosting = makeHostingView(for: section)
            hosting.sizingOptions = []
            hosting.translatesAutoresizingMaskIntoConstraints = true
            hosting.autoresizingMask = [.width, .height]
            hosting.frame = bounds
            addSubview(hosting)
            pages[section] = hosting
            targetView = hosting
        }

        if targetView.frame != bounds {
            targetView.frame = bounds
        }
        for (sec, view) in pages {
            let wantHidden = (sec != section)
            if view.isHidden != wantHidden {
                view.isHidden = wantHidden
            }
        }
        if changed {
            if let win = self.window, win.title != section.title {
                win.title = section.title
            }
            if section == .power {
                telemetry.refreshRecorderStatus()
                store.unlockStore.refresh()
            }
        }
    }

    private func makeHostingView(for section: OPDControlCenterSection) -> NSHostingView<AnyView> {
        switch section {
        case .overview:
            return NSHostingView(rootView: AnyView(OPDHardwareMonitorView(telemetry: telemetry)))
        case .touch:
            return NSHostingView(rootView: AnyView(OPDTouchSettingsView(store: store, kbd: kbd)))
        case .keyboard:
            return NSHostingView(rootView: AnyView(OPDKeyboardSettingsView(store: store, kbd: kbd)))
        case .display:
            return NSHostingView(rootView: AnyView(OPDDisplaySensorsSettingsView(store: store, telemetry: telemetry)))
        case .power:
            return NSHostingView(rootView: AnyView(OPDPowerSystemSettingsView(store: store, telemetry: telemetry)))
        }
    }
}

@available(macOS 26.0, *)
private struct OPDPersistentTabDetailView: NSViewRepresentable {
    let store: TouchControlStore
    let kbd: OPDKeyboardController
    let telemetry: OPDTelemetryStore
    @ObservedObject var box: OPDMainWindowController.SelectionBox

    func makeNSView(context: Context) -> OPDPersistentTabContainerView {
        let container = OPDPersistentTabContainerView(store: store, kbd: kbd, telemetry: telemetry)
        container.select(box.section)
        return container
    }

    func updateNSView(_ nsView: OPDPersistentTabContainerView, context: Context) {
        nsView.select(box.section)
    }
}

@available(macOS 26.0, *)
struct OPDMainWindowView: View {
    let store: TouchControlStore
    let kbd: OPDKeyboardController
    let telemetry: OPDTelemetryStore
    let box: OPDMainWindowController.SelectionBox

    @State private var exportAlertTitle = ""
    @State private var exportAlertMsg = ""
    @State private var showExportAlert = false
    @State private var showDiagSheet = false

    var body: some View {
        NavigationSplitView {
            OPDSidebarListView(box: box)
        } detail: {
            OPDPersistentTabDetailView(store: store, kbd: kbd, telemetry: telemetry, box: box)
                .frame(maxWidth: .infinity, maxHeight: .infinity)
        }
        .toolbar {
            ToolbarItem(id: "opd.export", placement: .automatic) {
                Menu {
                    Button {
                        showDiagSheet = true
                    } label: {
                        Label("导出诊断日志包 (.zip)…", systemImage: "doc.zipper")
                    }
                    Button {
                        exportReport()
                    } label: {
                        Label("仅导出硬件快照 (.json + .md)", systemImage: "doc.plaintext")
                    }
                    Divider()
                    Button {
                        NSWorkspace.shared.open(OPDLogRecorder.shared.logsDirectoryURL)
                    } label: {
                        Label("打开历史日志目录", systemImage: "folder")
                    }
                } label: {
                    Label("导出日志", systemImage: "square.and.arrow.up")
                } primaryAction: {
                    showDiagSheet = true
                }
                .help("导出脱敏诊断日志包 (.zip) 或硬件快照")
            }
        }
        .alert(exportAlertTitle, isPresented: $showExportAlert) {
            Button("好", role: .cancel) {}
        } message: {
            Text(exportAlertMsg)
        }
        .sheet(isPresented: $showDiagSheet) {
            OPDDiagExportSheet(telemetry: telemetry)
        }
        .onAppear {
            if telemetry.requestExportSheet {
                telemetry.requestExportSheet = false
                showDiagSheet = true
            }
        }
        .onReceive(telemetry.$requestExportSheet) { want in
            if want {
                telemetry.requestExportSheet = false
                showDiagSheet = true
            }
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
        telemetry.setMainWindowOverviewActive(section == .overview)
        if section == .power {
            store.unlockStore.refresh()
        }
        if window == nil {
            createWindow()
        }
        guard let win = window else { return }
        win.title = section.title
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
        win.title = selectionBox.section.title
        win.titlebarAppearsTransparent = true
        win.toolbarStyle = .unified
        win.isReleasedWhenClosed = false
        win.minSize = NSSize(width: 600, height: 480)
        win.delegate = self

        let root = OPDMainWindowView(store: store, kbd: kbd, telemetry: telemetry, box: selectionBox)
        let host = NSHostingController(rootView: root)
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
}

@available(macOS 26.0, *)
struct OPDDiagExportSheet: View {
    @ObservedObject var telemetry: OPDTelemetryStore
    @Environment(\.dismiss) private var dismiss

    @State private var category: OPDDiagCategory = .other
    @State private var note: String = ""
    @State private var includePreviousBoot: Bool = true
    @State private var includeUnifiedLog: Bool = false
    @State private var exporting: Bool = false
    @State private var result: OPDDiagExportResult? = nil
    @State private var errorMsg: String? = nil
    @State private var copiedSummary: Bool = false

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack {
                Label("导出脱敏诊断日志包", systemImage: "doc.zipper")
                    .font(.headline)
                Spacer()
                Button("关闭") { dismiss() }
                    .keyboardShortcut(.cancelAction)
            }

            if let res = result {
                HStack(spacing: 8) {
                    Image(systemName: "checkmark.circle.fill")
                        .foregroundStyle(.green)
                    VStack(alignment: .leading, spacing: 2) {
                        Text(res.zipURL.lastPathComponent)
                            .font(.subheadline.weight(.semibold))
                        Text("已保存至桌面 · \(ByteCountFormatter.string(fromByteCount: res.sizeBytes, countStyle: .file)) · 已自动脱敏")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }
                ScrollView {
                    Text(res.summary)
                        .font(.system(.caption, design: .monospaced))
                        .textSelection(.enabled)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(10)
                }
                .frame(height: 190)
                .background(Color.secondary.opacity(0.08), in: RoundedRectangle(cornerRadius: 10))

                HStack(spacing: 10) {
                    ShareLink(item: res.zipURL) {
                        Label("AirDrop / 分享", systemImage: "square.and.arrow.up")
                    }
                    .buttonStyle(.borderedProminent)
                    Button {
                        NSPasteboard.general.clearContents()
                        NSPasteboard.general.setString(res.summary, forType: .string)
                        copiedSummary = true
                    } label: {
                        Label(copiedSummary ? "已复制摘要" : "复制摘要", systemImage: copiedSummary ? "checkmark" : "doc.on.doc")
                    }
                    Button {
                        NSWorkspace.shared.activateFileViewerSelecting([res.zipURL])
                    } label: {
                        Label("在访达中显示", systemImage: "folder")
                    }
                    Spacer()
                }
            } else {
                Form {
                    Picker("问题分类", selection: $category) {
                        ForEach(OPDDiagCategory.allCases) { c in
                            Text(c.rawValue).tag(c)
                        }
                    }
                    TextField("可选备注（如：切横屏时卡顿约 2 秒）", text: $note)
                    Toggle("包含上次启动日志（适合刚经历意外重启）", isOn: $includePreviousBoot)
                        .disabled(!telemetry.recorderStatus.hasPreviousBoot)
                    Toggle("附带系统近 5 分钟错误日志（log show）", isOn: $includeUnifiedLog)
                }
                .formStyle(.grouped)
                .frame(height: 190)

                Text("将自动脱敏 SSID/BSSID/MAC/IP/用户名/序列号/邮箱，并排除输入法日志（/tmp/opd-rime-logs）。所有数据仅保存在本地桌面，不会自动上传。")
                    .font(.caption)
                    .foregroundStyle(.secondary)

                if let err = errorMsg {
                    Text("导出失败：\(err)")
                        .font(.caption)
                        .foregroundStyle(.red)
                }

                HStack {
                    Spacer()
                    if exporting {
                        ProgressView()
                            .controlSize(.small)
                        Text("正在打包脱敏…")
                            .font(.callout)
                            .foregroundStyle(.secondary)
                    } else {
                        Button("开始导出 (.zip)") {
                            runExport()
                        }
                        .buttonStyle(.borderedProminent)
                        .keyboardShortcut(.defaultAction)
                    }
                }
            }
        }
        .padding(18)
        .frame(width: 480)
        .onAppear {
            telemetry.refreshRecorderStatus()
        }
    }

    private func runExport() {
        exporting = true
        errorMsg = nil
        copiedSummary = false
        OPDLogRecorder.shared.exportDiagnosticBundle(
            bridge: telemetry.bridge,
            category: category,
            note: note,
            includePreviousBoot: includePreviousBoot && telemetry.recorderStatus.hasPreviousBoot,
            includeUnifiedLog: includeUnifiedLog
        ) { outcome in
            exporting = false
            switch outcome {
            case .success(let res):
                result = res
                telemetry.refreshRecorderStatus()
            case .failure(let err):
                errorMsg = err.localizedDescription
            }
        }
    }
}
