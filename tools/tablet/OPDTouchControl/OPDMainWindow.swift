// SPDX-License-Identifier: BSD-2-Clause-Patent
// Phase M4.1: Standalone macOS 27 Liquid Glass "OPPO Pad 控制中心" Window
// Built on pure AppKit NSSplitViewController + source-list sidebar + static NSToolbar +
// lazily mounted non-nested NSHostingController tabs (zero nested NSHostingView re-entrancy,
// zero SwiftUI ToolbarBridge churn, zero per-click Form/ViewGraph teardown).

import AppKit
import Combine
import SwiftUI

enum OPDControlCenterSection: String, CaseIterable, Identifiable {
    case overview
    case touch
    case keyboard
    case display
    case power
    case update

    var id: String { rawValue }
    var title: String {
        switch self {
        case .overview: return "硬件总览"
        case .touch:    return "触控与手势"
        case .keyboard: return "虚拟键盘"
        case .display:  return "显示与传感"
        case .power:    return "电源与系统"
        case .update:   return "系统更新"
        }
    }
    var symbol: String {
        switch self {
        case .overview: return "gauge.with.dots.needle.67percent"
        case .touch:    return "hand.point.up.left.and.text"
        case .keyboard: return "keyboard"
        case .display:  return "display"
        case .power:    return "battery.75percent"
        case .update:   return "arrow.triangle.2.circlepath.circle"
        }
    }
}

// MARK: - Native AppKit Liquid Glass Sidebar (Zero SwiftUI Diffing)

@available(macOS 26.0, *)
@MainActor
private final class OPDSidebarViewController: NSViewController, NSTableViewDataSource, NSTableViewDelegate {
    private let sections = OPDControlCenterSection.allCases
    private let tableView = NSTableView()
    private let scrollView = NSScrollView()
    private var isSyncingSelection = false
    var onSelect: ((OPDControlCenterSection) -> Void)?

    override func loadView() {
        let col = NSTableColumn(identifier: NSUserInterfaceItemIdentifier("section"))
        col.resizingMask = .autoresizingMask
        tableView.addTableColumn(col)
        tableView.headerView = nil
        tableView.style = .sourceList
        tableView.rowSizeStyle = .custom
        tableView.rowHeight = 32
        tableView.intercellSpacing = NSSize(width: 0, height: 2)
        tableView.allowsEmptySelection = false
        tableView.allowsMultipleSelection = false
        tableView.backgroundColor = .clear
        tableView.floatsGroupRows = false
        tableView.dataSource = self
        tableView.delegate = self

        scrollView.documentView = tableView
        scrollView.drawsBackground = false
        scrollView.hasVerticalScroller = false
        scrollView.hasHorizontalScroller = false
        scrollView.borderType = .noBorder
        scrollView.automaticallyAdjustsContentInsets = true
        self.view = scrollView
    }

    func selectSection(_ section: OPDControlCenterSection) {
        guard let idx = sections.firstIndex(of: section) else { return }
        if tableView.selectedRow == idx { return }
        isSyncingSelection = true
        tableView.selectRowIndexes(IndexSet(integer: idx), byExtendingSelection: false)
        isSyncingSelection = false
    }

    func numberOfRows(in tableView: NSTableView) -> Int {
        sections.count
    }

    func tableView(_ tableView: NSTableView, viewFor tableColumn: NSTableColumn?, row: Int) -> NSView? {
        guard row >= 0 && row < sections.count else { return nil }
        let sec = sections[row]
        let cellID = NSUserInterfaceItemIdentifier("OPDSidebarRowCell")
        let cell: NSTableCellView
        if let reused = tableView.makeView(withIdentifier: cellID, owner: self) as? NSTableCellView {
            cell = reused
        } else {
            cell = NSTableCellView()
            cell.identifier = cellID

            let iv = NSImageView()
            iv.translatesAutoresizingMaskIntoConstraints = false
            iv.imageScaling = .scaleProportionallyDown
            iv.contentTintColor = .controlAccentColor
            cell.addSubview(iv)
            cell.imageView = iv

            let tf = NSTextField(labelWithString: "")
            tf.translatesAutoresizingMaskIntoConstraints = false
            tf.font = NSFont.systemFont(ofSize: 13, weight: .regular)
            tf.lineBreakMode = .byTruncatingTail
            cell.addSubview(tf)
            cell.textField = tf

            NSLayoutConstraint.activate([
                iv.leadingAnchor.constraint(equalTo: cell.leadingAnchor, constant: 6),
                iv.centerYAnchor.constraint(equalTo: cell.centerYAnchor),
                iv.widthAnchor.constraint(equalToConstant: 20),
                iv.heightAnchor.constraint(equalToConstant: 20),
                tf.leadingAnchor.constraint(equalTo: iv.trailingAnchor, constant: 7),
                tf.trailingAnchor.constraint(equalTo: cell.trailingAnchor, constant: -6),
                tf.centerYAnchor.constraint(equalTo: cell.centerYAnchor),
            ])
        }
        let cfg = NSImage.SymbolConfiguration(pointSize: 14, weight: .medium)
        if let img = NSImage(systemSymbolName: sec.symbol, accessibilityDescription: sec.title)?.withSymbolConfiguration(cfg) {
            img.isTemplate = true
            cell.imageView?.image = img
        }
        cell.textField?.stringValue = sec.title
        return cell
    }

    func tableViewSelectionDidChange(_ notification: Notification) {
        guard !isSyncingSelection else { return }
        let row = tableView.selectedRow
        guard row >= 0 && row < sections.count else { return }
        onSelect?(sections[row])
    }
}

// MARK: - Non-Nested Persistent AppKit Detail Host (One Top-Level NSHostingController per Tab)

@available(macOS 26.0, *)
@MainActor
private final class OPDPersistentDetailRootView: NSView {
    weak var activeChildView: NSView?

    override func layout() {
        super.layout()
        if let active = activeChildView, active.frame != bounds {
            active.frame = bounds
        }
    }
}

@available(macOS 26.0, *)
@MainActor
private final class OPDPersistentTabDetailViewController: NSViewController {
    private let store: TouchControlStore
    private let kbd: OPDKeyboardController
    private let telemetry: OPDTelemetryStore
    private let updateStore = OPDUpdateStore()
    private let rootContainer = OPDPersistentDetailRootView()
    private var controllers: [OPDControlCenterSection: NSViewController] = [:]
    private(set) var activeSection: OPDControlCenterSection?

    init(store: TouchControlStore, kbd: OPDKeyboardController, telemetry: OPDTelemetryStore) {
        self.store = store
        self.kbd = kbd
        self.telemetry = telemetry
        super.init(nibName: nil, bundle: nil)
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) { fatalError() }

    override func loadView() {
        rootContainer.autoresizingMask = [.width, .height]
        self.view = rootContainer
    }

    func select(_ section: OPDControlCenterSection) {
        let changed = (activeSection != section)
        activeSection = section
        telemetry.setMainWindowOverviewActive(section == .overview)

        let targetVC: NSViewController
        if let existing = controllers[section] {
            targetVC = existing
        } else {
            let hosting = makeHostingController(for: section)
            hosting.sizingOptions = []
            addChild(hosting)
            let v = hosting.view
            v.translatesAutoresizingMaskIntoConstraints = true
            v.autoresizingMask = [.width, .height]
            v.frame = rootContainer.bounds
            rootContainer.addSubview(v)
            controllers[section] = hosting
            targetVC = hosting
        }

        if targetVC.view.frame != rootContainer.bounds {
            targetVC.view.frame = rootContainer.bounds
        }
        rootContainer.activeChildView = targetVC.view

        CATransaction.begin()
        CATransaction.setDisableActions(true)
        for (sec, vc) in controllers {
            let wantHidden = (sec != section)
            if vc.view.isHidden != wantHidden {
                vc.view.isHidden = wantHidden
            }
        }
        CATransaction.commit()

        if changed {
            if let win = view.window, win.title != section.title {
                win.title = section.title
            }
            if section == .power {
                telemetry.refreshRecorderStatus()
                store.unlockStore.refresh()
            } else if section == .update {
                updateStore.refreshStatus()
            }
        }
    }

    private func makeHostingController(for section: OPDControlCenterSection) -> NSHostingController<AnyView> {
        switch section {
        case .overview:
            return NSHostingController(rootView: AnyView(OPDHardwareMonitorView(telemetry: telemetry)))
        case .touch:
            return NSHostingController(rootView: AnyView(OPDTouchSettingsView(store: store, kbd: kbd)))
        case .keyboard:
            return NSHostingController(rootView: AnyView(OPDKeyboardSettingsView(store: store, kbd: kbd)))
        case .display:
            return NSHostingController(rootView: AnyView(OPDDisplaySensorsSettingsView(store: store, telemetry: telemetry)))
        case .power:
            return NSHostingController(rootView: AnyView(OPDPowerSystemSettingsView(store: store, telemetry: telemetry)))
        case .update:
            return NSHostingController(rootView: AnyView(OPDUpdateView(updateStore: updateStore, telemetry: telemetry)))
        }
    }
}

// MARK: - Main Window Controller (Pure AppKit NSSplitViewController + Static NSToolbar)

@available(macOS 26.0, *)
@MainActor
final class OPDMainWindowController: NSObject, NSWindowDelegate, NSToolbarDelegate {
    private static let toolbarID = NSToolbar.Identifier("org.unixnu.opd.MainWindowToolbar")
    private static let exportItemID = NSToolbarItem.Identifier("org.unixnu.opd.export")

    private var window: NSWindow?
    var currentWindow: NSWindow? { window }
    private var splitVC: NSSplitViewController?
    private var sidebarVC: OPDSidebarViewController?
    private var detailVC: OPDPersistentTabDetailViewController?
    private var diagSheetVC: NSViewController?
    private var exportSheetSub: AnyCancellable?

    private let store: TouchControlStore
    private let kbd: OPDKeyboardController
    private let telemetry: OPDTelemetryStore
    private var currentSection: OPDControlCenterSection = .overview
    private var onVisibilityChanged: (Bool) -> Void

    init(store: TouchControlStore,
         kbd: OPDKeyboardController,
         telemetry: OPDTelemetryStore,
         onVisibilityChanged: @escaping (Bool) -> Void) {
        self.store = store
        self.kbd = kbd
        self.telemetry = telemetry
        self.onVisibilityChanged = onVisibilityChanged
        super.init()

        exportSheetSub = telemetry.$requestExportSheet
            .receive(on: DispatchQueue.main)
            .sink { [weak self] want in
                guard let self, want else { return }
                self.telemetry.requestExportSheet = false
                if self.window?.isVisible == true {
                    self.presentDiagExportSheet()
                }
            }
    }

    func show(section: OPDControlCenterSection) {
        currentSection = section
        if window == nil {
            createWindow()
        }
        guard let win = window else { return }
        sidebarVC?.selectSection(section)
        detailVC?.select(section)
        win.title = section.title
        if win.isMiniaturized { win.deminiaturize(nil) }
        win.makeKeyAndOrderFront(nil)
        NSApp.activate(ignoringOtherApps: true)
        onVisibilityChanged(true)
        if telemetry.requestExportSheet {
            telemetry.requestExportSheet = false
            presentDiagExportSheet()
        }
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

        let sidebar = OPDSidebarViewController()
        let detail = OPDPersistentTabDetailViewController(store: store, kbd: kbd, telemetry: telemetry)
        sidebar.onSelect = { [weak self] sec in
            guard let self else { return }
            self.currentSection = sec
            self.detailVC?.select(sec)
        }

        let split = NSSplitViewController()
        let sidebarItem = NSSplitViewItem(sidebarWithViewController: sidebar)
        sidebarItem.minimumThickness = 170
        sidebarItem.maximumThickness = 230
        sidebarItem.canCollapse = true
        sidebarItem.titlebarSeparatorStyle = .automatic

        let detailItem = NSSplitViewItem(viewController: detail)
        detailItem.minimumThickness = 420
        detailItem.titlebarSeparatorStyle = .automatic

        split.addSplitViewItem(sidebarItem)
        split.addSplitViewItem(detailItem)

        let win = NSWindow(
            contentRect: rect,
            styleMask: [.titled, .closable, .miniaturizable, .resizable, .fullSizeContentView],
            backing: .buffered,
            defer: false
        )
        win.title = currentSection.title
        win.titlebarAppearsTransparent = true
        win.toolbarStyle = .unified
        win.isReleasedWhenClosed = false
        win.minSize = NSSize(width: 600, height: 480)
        win.delegate = self

        let tb = NSToolbar(identifier: Self.toolbarID)
        tb.delegate = self
        tb.displayMode = .iconOnly
        tb.allowsUserCustomization = false
        win.toolbar = tb

        win.contentViewController = split
        win.setFrame(rect, display: false)

        sidebarVC = sidebar
        detailVC = detail
        splitVC = split
        window = win

        sidebar.selectSection(currentSection)
        detail.select(currentSection)
    }

    // MARK: - Static NSToolbarDelegate

    func toolbarAllowedItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.toggleSidebar, .sidebarTrackingSeparator, .flexibleSpace, Self.exportItemID]
    }

    func toolbarDefaultItemIdentifiers(_ toolbar: NSToolbar) -> [NSToolbarItem.Identifier] {
        [.toggleSidebar, .sidebarTrackingSeparator, .flexibleSpace, Self.exportItemID]
    }

    func toolbar(_ toolbar: NSToolbar,
                 itemForItemIdentifier itemIdentifier: NSToolbarItem.Identifier,
                 willBeInsertedIntoToolbar flag: Bool) -> NSToolbarItem? {
        guard itemIdentifier == Self.exportItemID else { return nil }
        let item = NSMenuToolbarItem(itemIdentifier: itemIdentifier)
        item.label = "导出日志"
        item.paletteLabel = "导出日志"
        item.toolTip = "导出脱敏诊断日志包 (.zip) 或硬件快照"
        item.showsIndicator = true
        item.isBordered = true
        let cfg = NSImage.SymbolConfiguration(pointSize: 13.5, weight: .medium)
        item.image = NSImage(systemSymbolName: "square.and.arrow.up", accessibilityDescription: "导出日志")?.withSymbolConfiguration(cfg)
        item.target = self
        item.action = #selector(onExportPrimaryAction(_:))

        let menu = NSMenu()
        let miZip = NSMenuItem(title: "导出诊断日志包 (.zip)…", action: #selector(onExportPrimaryAction(_:)), keyEquivalent: "")
        miZip.target = self
        miZip.image = NSImage(systemSymbolName: "doc.zipper", accessibilityDescription: nil)
        menu.addItem(miZip)

        let miSnap = NSMenuItem(title: "仅导出硬件快照 (.json + .md)", action: #selector(onExportSnapshotAction(_:)), keyEquivalent: "")
        miSnap.target = self
        miSnap.image = NSImage(systemSymbolName: "doc.plaintext", accessibilityDescription: nil)
        menu.addItem(miSnap)

        menu.addItem(.separator())

        let miFolder = NSMenuItem(title: "打开历史日志目录", action: #selector(onOpenLogsFolderAction(_:)), keyEquivalent: "")
        miFolder.target = self
        miFolder.image = NSImage(systemSymbolName: "folder", accessibilityDescription: nil)
        menu.addItem(miFolder)

        item.menu = menu
        return item
    }

    @objc private func onExportPrimaryAction(_ sender: Any?) {
        presentDiagExportSheet()
    }

    @objc private func onExportSnapshotAction(_ sender: Any?) {
        let alert = NSAlert()
        do {
            let base = try telemetry.bridge.exportSanitizedReport()
            alert.alertStyle = .informational
            alert.messageText = "体检报告已导出"
            alert.informativeText = "已保存至桌面（已脱敏）：\n\(URL(fileURLWithPath: base).lastPathComponent).json\n\(URL(fileURLWithPath: base).lastPathComponent).md"
        } catch {
            alert.alertStyle = .warning
            alert.messageText = "导出失败"
            alert.informativeText = error.localizedDescription
        }
        alert.addButton(withTitle: "好")
        if let win = window {
            alert.beginSheetModal(for: win)
        } else {
            alert.runModal()
        }
    }

    @objc private func onOpenLogsFolderAction(_ sender: Any?) {
        NSWorkspace.shared.open(OPDLogRecorder.shared.logsDirectoryURL)
    }

    private func presentDiagExportSheet() {
        guard let split = splitVC else { return }
        if let existing = diagSheetVC, split.presentedViewControllers?.contains(existing) == true {
            return
        }
        let sheet = NSHostingController(rootView: OPDDiagExportSheet(telemetry: telemetry) { [weak self] in
            guard let self, let sp = self.splitVC, let vc = self.diagSheetVC else { return }
            sp.dismiss(vc)
            self.diagSheetVC = nil
        })
        diagSheetVC = sheet
        split.presentAsSheet(sheet)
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
    var onClose: (() -> Void)? = nil
    @Environment(\.dismiss) private var dismiss

    @State private var category: OPDDiagCategory = .other
    @State private var note: String = ""
    @State private var triggerSteps: String = ""
    @State private var includePreviousBoot: Bool = true
    @State private var includeUnifiedLog: Bool = true
    @State private var exporting: Bool = false
    @State private var startingRepro: Bool = false
    @State private var reproBaseline: OPDReproBaseline? = OPDLogRecorder.shared.activeReproBaseline
    @State private var result: OPDDiagExportResult? = nil
    @State private var errorMsg: String? = nil
    @State private var copiedSummary: Bool = false

    private func closeSheet() {
        if let onClose { onClose() } else { dismiss() }
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            HStack {
                Label("导出脱敏诊断日志包 / 上报问题", systemImage: "doc.zipper")
                    .font(.headline)
                Spacer()
                Button("关闭") { closeSheet() }
                    .keyboardShortcut(.cancelAction)
            }

            if let res = result {
                HStack(spacing: 8) {
                    Image(systemName: "checkmark.circle.fill")
                        .foregroundStyle(.green)
                    VStack(alignment: .leading, spacing: 2) {
                        Text(res.zipURL.lastPathComponent)
                            .font(.subheadline.weight(.semibold))
                        let reproBadge = res.reproDurationSec.map { " · 含 T0→T1 录制 (\($0)s, 新增报告 \(res.reproNewReportsCount))" } ?? ""
                        Text("已保存至桌面 · \(ByteCountFormatter.string(fromByteCount: res.sizeBytes, countStyle: .file)) · 已自动脱敏\(reproBadge)")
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

                HStack(spacing: 8) {
                    if let ghURL = res.githubIssueURL {
                        Button {
                            NSPasteboard.general.clearContents()
                            NSPasteboard.general.setString(res.summary, forType: .string)
                            copiedSummary = true
                            NSWorkspace.shared.open(ghURL)
                        } label: {
                            Label("在 GitHub 预填提交", systemImage: "ladybug.fill")
                        }
                        .buttonStyle(.borderedProminent)
                    }
                    ShareLink(item: res.zipURL) {
                        Label("AirDrop / 分享", systemImage: "square.and.arrow.up")
                    }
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
                        Label("访达定位 .zip", systemImage: "folder")
                    }
                    Spacer()
                }
            } else {
                // Repro capture card (T0 -> reproduce -> T1)
                HStack(spacing: 10) {
                    Image(systemName: reproBaseline != nil ? "record.circle.fill" : "record.circle")
                        .foregroundStyle(reproBaseline != nil ? .red : .secondary)
                        .font(.title3)
                    VStack(alignment: .leading, spacing: 2) {
                        if let base = reproBaseline {
                            Text("复现录制进行中（T0: \(base.startIso)）")
                                .font(.subheadline.weight(.semibold))
                                .foregroundStyle(.red)
                            Text("请切去复现问题（可先关闭本弹窗，再点「导出日志」结束并生成精准增量包）。")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        } else {
                            Text("复现录制模式（T0→T1 精准增量，推荐）")
                                .font(.subheadline.weight(.medium))
                            Text("先打点 T0 → 复现一次异常 → 回来导出，自动截取案发窗口内核增量与新增崩溃。")
                                .font(.caption)
                                .foregroundStyle(.secondary)
                        }
                    }
                    Spacer()
                    if reproBaseline != nil {
                        Button("取消") {
                            OPDLogRecorder.shared.cancelReproCapture()
                            reproBaseline = nil
                        }
                        .controlSize(.small)
                    } else {
                        Button(startingRepro ? "打点中…" : "开始录制") {
                            startRepro()
                        }
                        .disabled(startingRepro || exporting)
                        .controlSize(.small)
                    }
                }
                .padding(10)
                .background(
                    (reproBaseline != nil ? Color.red.opacity(0.08) : Color.secondary.opacity(0.08)),
                    in: RoundedRectangle(cornerRadius: 10)
                )

                Form {
                    Picker("问题分类", selection: $category) {
                        ForEach(OPDDiagCategory.allCases) { c in
                            Text(c.rawValue).tag(c)
                        }
                    }
                    TextField("简短现象（如：打开某 App 白屏 / 切横屏卡顿）", text: $note)
                    TextField("触发步骤（可选，用换行或分号分隔）", text: $triggerSteps, axis: .vertical)
                        .lineLimit(2...4)
                    Toggle("包含上次启动日志（适合刚经历意外重启）", isOn: $includePreviousBoot)
                        .disabled(!telemetry.recorderStatus.hasPreviousBoot)
                    Toggle("附带系统近 5 分钟错误日志与 Metal 日志（log show）", isOn: $includeUnifiedLog)
                }
                .formStyle(.grouped)
                .frame(height: 230)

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
                        Button(reproBaseline != nil ? "结束录制并导出 (.zip)" : "开始导出 (.zip)") {
                            runExport()
                        }
                        .buttonStyle(.borderedProminent)
                        .keyboardShortcut(.defaultAction)
                    }
                }
            }
        }
        .padding(18)
        .frame(width: 540)
        .onAppear {
            reproBaseline = OPDLogRecorder.shared.activeReproBaseline
            telemetry.refreshRecorderStatus()
        }
    }

    private func startRepro() {
        startingRepro = true
        errorMsg = nil
        OPDLogRecorder.shared.startReproCapture(bridge: telemetry.bridge) { base in
            startingRepro = false
            reproBaseline = base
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
            triggerSteps: triggerSteps,
            reproBaseline: reproBaseline,
            includePreviousBoot: includePreviousBoot && telemetry.recorderStatus.hasPreviousBoot,
            includeUnifiedLog: includeUnifiedLog
        ) { outcome in
            exporting = false
            switch outcome {
            case .success(let res):
                reproBaseline = nil
                result = res
                telemetry.refreshRecorderStatus()
            case .failure(let err):
                errorMsg = err.localizedDescription
            }
        }
    }
}
