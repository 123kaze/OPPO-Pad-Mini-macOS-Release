// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 26/27 Liquid Glass "系统更新" page inside OPDTouchControl.app.
// Pure grouped SwiftUI Form hosted in a single top-level NSHostingController (zero nesting).

import AppKit
import SwiftUI
import UniformTypeIdentifiers

@available(macOS 26.0, *)
struct OPDUpdateView: View {
    @ObservedObject var updateStore: OPDUpdateStore
    @ObservedObject var telemetry: OPDTelemetryStore

    @State private var isDropTargeted = false
    @State private var showDiffDetails = false

    var body: some View {
        let snap = updateStore.uiSnapshot
        Form {
            // 1. Top Priority Status Banners (Auto-Rollback / Canary Promote / Awaiting Reboot)
            if !snap.banners.isEmpty {
                Section {
                    ForEach(snap.banners) { banner in
                        bannerView(banner)
                    }
                }
            }

            // 2. Current System, Dual-Slot & Boot Guard Overview
            Section("当前系统与双槽位状态") {
                LabeledContent("当前版本") {
                    Text("\(updateStore.status.buildInfo.release) (\(updateStore.status.buildInfo.git))")
                        .font(.body.monospaced())
                }
                LabeledContent("启动方式") {
                    HStack(spacing: 6) {
                        Circle()
                            .fill(updateStore.status.buildInfo.boot == "esp" ? Color.green : Color.orange)
                            .frame(width: 8, height: 8)
                        Text(snap.bootModeText)
                    }
                }
                LabeledContent("运行槽位") {
                    Text(snap.slotBadgeText)
                        .foregroundStyle(updateStore.status.currentSlot == "next" ? .blue : .primary)
                }
                LabeledContent("Boot Guard 保护") {
                    let bg = updateStore.status.bootGuard
                    let txt = !bg.sdamOk
                        ? "未激活 (RAMDisk / 无 SDAM)"
                        : (bg.tripped ? "已触发自动回退 (\(bg.fails) 次失败)" : (bg.confirmed ? "健康已确认 (fallback=\(updateStore.status.fallbackEntry))" : "待命 (max_failures=\(max(updateStore.status.maxFailures, 2)))"))
                    Text(txt)
                        .foregroundStyle(bg.tripped ? .orange : (bg.confirmed ? .green : .secondary))
                }
                LabeledContent("后台更新守护") {
                    Text(updateStore.status.daemonReachable ? "opd-updaterd 在线（免密签名校验）" : "未连接（仅可只读检查）")
                        .foregroundStyle(updateStore.status.daemonReachable ? .green : .secondary)
                }

                HStack {
                    Button {
                        updateStore.checkForUpdates()
                    } label: {
                        Label("检查更新", systemImage: "arrow.clockwise")
                    }
                    .buttonStyle(.borderedProminent)
                    .disabled(updateStore.phase.isBusy)

                    if let ts = updateStore.lastCheckedAt {
                        Text("上次检查：\(ts.formatted(date: .omitted, time: .shortened))")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }
            }

            // 3. Channel Selector (GitHub Releases exclusive)
            Section("更新通道（GitHub Releases）") {
                Picker("发布通道", selection: $updateStore.channel) {
                    Text("稳定版 (Stable)").tag(OPDOtaChannel.stable)
                    Text("尝鲜版 (Prerelease)").tag(OPDOtaChannel.prerelease)
                }
                .pickerStyle(.segmented)
                .disabled(updateStore.phase.isBusy)
                .onChange(of: updateStore.channel) { _, _ in
                    updateStore.checkResult = nil
                    updateStore.phase = .idle
                }
                Text("在线分发源：github.com/\(OPDUpdaterConstants.githubRepo) · 全量 Ed25519 验签与组件级 SHA-256 差分。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
            }

            // 4. Progress / Error / Info Feedback
            if case .staging(_, let msg, let frac, let done, let total) = updateStore.phase {
                Section("正在写入 next 槽位") {
                    VStack(alignment: .leading, spacing: 6) {
                        HStack {
                            Text(msg).font(.subheadline.weight(.medium))
                            Spacer()
                            Text("\(Int(frac * 100))%").monospacedDigit().foregroundStyle(.secondary)
                        }
                        ProgressView(value: frac)
                        if total > 0 {
                            Text("\(OPDUpdateUIStateMachine.formatBytes(done)) / \(OPDUpdateUIStateMachine.formatBytes(total))")
                                .font(.caption.monospacedDigit())
                                .foregroundStyle(.secondary)
                        }
                    }
                    .padding(.vertical, 4)
                }
            } else if case .error(let errMsg) = updateStore.phase {
                Section {
                    HStack(alignment: .top, spacing: 10) {
                        Image(systemName: "xmark.octagon.fill")
                            .foregroundStyle(.red)
                            .font(.title3)
                        VStack(alignment: .leading, spacing: 4) {
                            Text("操作失败").font(.subheadline.weight(.semibold))
                            Text(errMsg).font(.caption).foregroundStyle(.secondary)
                        }
                        Spacer()
                        Button("导出诊断日志") {
                            telemetry.requestExportSheet = true
                        }
                    }
                }
            }

            if let info = updateStore.infoMessage {
                Section {
                    Label(info, systemImage: "checkmark.circle.fill")
                        .foregroundStyle(.green)
                }
            }

            // 5. Discovered Release / Local Package Card & Differential Breakdown
            if let res = updateStore.checkResult {
                Section(res.source == "github_releases" ? "发现版本：\(res.manifest.release)" : "本地离线包：\(res.manifest.release)") {
                    HStack(spacing: 8) {
                        Label(
                            res.signatureVerified ? "Ed25519 签名验证通过" : "本地裸镜像（无在线签名）",
                            systemImage: res.signatureVerified ? "checkmark.seal.fill" : "exclamationmark.shield.fill"
                        )
                        .font(.caption.weight(.semibold))
                        .foregroundStyle(res.signatureVerified ? .green : .orange)
                        Spacer()
                        if !res.manifest.gitSha.isEmpty {
                            Text("git \(res.manifest.gitSha)")
                                .font(.caption.monospaced())
                                .foregroundStyle(.secondary)
                        }
                    }

                    Text(snap.diffSummary)
                        .font(.callout)

                    DisclosureGroup("查看组件差分明细（\(res.diffPlan.items.count) 项）", isExpanded: $showDiffDetails) {
                        ForEach(res.diffPlan.items) { item in
                            HStack {
                                VStack(alignment: .leading, spacing: 2) {
                                    Text(item.id).font(.caption.monospaced())
                                    Text(item.espRelpath).font(.caption2).foregroundStyle(.secondary)
                                }
                                Spacer()
                                Text(OPDUpdateUIStateMachine.formatBytes(item.size))
                                    .font(.caption.monospacedDigit())
                                    .foregroundStyle(.secondary)
                                Text(actionBadge(item.action))
                                    .font(.caption2.weight(.semibold))
                                    .padding(.horizontal, 6)
                                    .padding(.vertical, 2)
                                    .background(actionColor(item.action).opacity(0.16), in: Capsule())
                                    .foregroundStyle(actionColor(item.action))
                            }
                        }
                    }

                    if !res.manifest.changelogMd.isEmpty {
                        VStack(alignment: .leading, spacing: 4) {
                            Text("更新日志").font(.caption.weight(.semibold)).foregroundStyle(.secondary)
                            Text(res.manifest.changelogMd)
                                .font(.callout)
                                .textSelection(.enabled)
                                .frame(maxWidth: .infinity, alignment: .leading)
                                .padding(10)
                                .background(Color.secondary.opacity(0.08), in: RoundedRectangle(cornerRadius: 8))
                        }
                    }

                    HStack {
                        if case .installUpdate(let rel, let dlBytes, let isLocal) = snap.primaryAction {
                            Button {
                                updateStore.stageUpdate()
                            } label: {
                                let isSourceBuild = (res.manifest.sourceBuild != nil)
                                let isOssOnly = (res.manifest.otaMode == "oss_only" && !isSourceBuild)
                                let label: String = {
                                    if isLocal {
                                        return "写入 \(rel) 到 next 槽位"
                                    } else if isSourceBuild {
                                        return "下载源码并在本机编译写入 \(rel) 到 next 槽位（\(OPDUpdateUIStateMachine.formatBytes(dlBytes))）"
                                    } else if isOssOnly {
                                        return "更新开源组件 \(rel)（\(OPDUpdateUIStateMachine.formatBytes(dlBytes))）"
                                    } else {
                                        return "下载并写入 \(rel) 到 next 槽位（\(OPDUpdateUIStateMachine.formatBytes(dlBytes))）"
                                    }
                                }()
                                Label(label, systemImage: isSourceBuild ? "hammer.circle.fill" : "arrow.down.circle.fill")
                            }
                            .buttonStyle(.borderedProminent)
                            .disabled(updateStore.phase.isBusy)
                        } else if case .rebootToTryCanary = snap.primaryAction {
                            Button {
                                updateStore.rebootNow()
                            } label: {
                                Label("立即重启试飞新版本", systemImage: "restart.circle.fill")
                            }
                            .buttonStyle(.borderedProminent)
                        } else if case .upToDate = updateStore.phase {
                            Label("当前已是最新稳定版本", systemImage: "checkmark.circle.fill")
                                .foregroundStyle(.green)
                        } else if snap.canInstallOssOnly {
                            Button {
                                updateStore.stageUpdate(ossOnly: true)
                            } label: {
                                Label(
                                    "仅更新开源随行套件 \(res.manifest.release)（\(OPDUpdateUIStateMachine.formatBytes(snap.ossOnlyBytes))）",
                                    systemImage: "arrow.down.app.fill"
                                )
                            }
                            .buttonStyle(.borderedProminent)
                            .disabled(updateStore.phase.isBusy || snap.daemonNeedsUpgrade)
                        }
                        Spacer()
                    }
                }
            }

            // 6. Hard Gate Blockers & Clear Remediation Guidance
            if !snap.blockerCards.isEmpty {
                Section("更新已由安全门禁拦截（\(snap.blockerCards.count) 项）") {
                    ForEach(snap.blockerCards) { card in
                        HStack(alignment: .top, spacing: 10) {
                            Image(systemName: card.icon)
                                .font(.title3)
                                .foregroundStyle(.orange)
                                .frame(width: 24)
                            VStack(alignment: .leading, spacing: 3) {
                                Text(card.title).font(.subheadline.weight(.semibold))
                                Text(card.detail).font(.caption).foregroundStyle(.secondary)
                                Text("处理建议：\(card.remediation)")
                                    .font(.caption)
                                    .foregroundStyle(.primary)
                            }
                            Spacer()
                            if card.suggestsDiagExport {
                                Button("导出诊断") {
                                    telemetry.requestExportSheet = true
                                }
                                .controlSize(.small)
                            }
                        }
                        .padding(.vertical, 2)
                    }
                }
            }

            // 7. Local Offline Package Drop Zone (.opdpkg / boot.img.zst)
            Section("本地离线包导入（无网 / 群文件）") {
                VStack(spacing: 10) {
                    Image(systemName: isDropTargeted ? "tray.and.arrow.down.fill" : "shippingbox")
                        .font(.system(size: 26))
                        .foregroundStyle(isDropTargeted ? Color.accentColor : Color.secondary)
                    Text("将 .opdpkg 或 boot.img.zst 拖入此处")
                        .font(.subheadline.weight(.medium))
                    Text("支持已签名的离线增量包 (.opdpkg) 与完整启动镜像 (boot.img.zst)，同样受双槽位与破坏性门禁保护。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .multilineTextAlignment(.center)
                    Button("选择本地离线包…") {
                        pickLocalFile()
                    }
                    .disabled(updateStore.phase.isBusy)
                }
                .frame(maxWidth: .infinity)
                .padding(.vertical, 14)
                .background(
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .strokeBorder(
                            isDropTargeted ? Color.accentColor : Color.secondary.opacity(0.35),
                            style: StrokeStyle(lineWidth: 1.5, dash: [6, 4])
                        )
                        .background(
                            RoundedRectangle(cornerRadius: 12, style: .continuous)
                                .fill(isDropTargeted ? Color.accentColor.opacity(0.08) : Color.clear)
                        )
                )
                .onDrop(of: [UTType.fileURL], isTargeted: $isDropTargeted) { providers in
                    guard let first = providers.first else { return false }
                    _ = first.loadObject(ofClass: URL.self) { url, _ in
                        guard let url else { return }
                        Task { @MainActor in
                            updateStore.inspectLocalPackage(url: url)
                        }
                    }
                    return true
                }
            }
        }
        .formStyle(.grouped)
        .onAppear {
            updateStore.refreshStatus()
        }
    }

    @ViewBuilder
    private func bannerView(_ banner: OPDUpdateBanner) -> some View {
        switch banner {
        case .autoRollbackDetected(let rec):
            VStack(alignment: .leading, spacing: 8) {
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "exclamationmark.triangle.fill")
                        .font(.title2)
                        .foregroundStyle(.orange)
                    VStack(alignment: .leading, spacing: 3) {
                        Text("上次更新 (\(rec.failedRelease)) 已自动回滚至稳定版")
                            .font(.headline)
                        Text(rec.reason)
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }
                HStack {
                    Button {
                        telemetry.requestExportSheet = true
                    } label: {
                        Label("一键导出诊断日志 (.zip)", systemImage: "doc.zipper")
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.orange)
                    Spacer()
                }
            }
            .padding(6)

        case .daemonNeedsUpgrade(let cur, let tgt, _):
            HStack(spacing: 10) {
                Image(systemName: "wrench.and.screwdriver.fill")
                    .font(.title2)
                    .foregroundStyle(.orange)
                VStack(alignment: .leading, spacing: 2) {
                    Text("后台更新服务版本过旧（当前 v\(cur)，需 v\(tgt)）")
                        .font(.subheadline.weight(.semibold))
                    Text("更新 OPDTouchControl.app 后需同步升级系统守护进程 opd-updaterd，方可写入 p17 或执行在线升级。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Button("一键升级守护进程") {
                    updateStore.upgradeDaemon()
                }
                .buttonStyle(.borderedProminent)
                .tint(.orange)
                .disabled(updateStore.phase.isBusy)
            }
            .padding(4)

        case .canaryReadyToPromote(let rel, let sha):
            VStack(alignment: .leading, spacing: 8) {
                HStack(alignment: .top, spacing: 10) {
                    Image(systemName: "checkmark.shield.fill")
                        .font(.title2)
                        .foregroundStyle(.green)
                    VStack(alignment: .leading, spacing: 3) {
                        Text("新版本 \(rel) (\(sha)) 试飞健康，可升格为稳定版")
                            .font(.headline)
                        Text("当前正在 next 槽位运行且已通过 Boot Guard 桌面健康确认。升格后会同步更新 stable 备份槽位。")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                    }
                    Spacer()
                }
                HStack(spacing: 10) {
                    Button {
                        updateStore.promoteToStable()
                    } label: {
                        Label("升格为稳定版", systemImage: "checkmark.circle.fill")
                    }
                    .buttonStyle(.borderedProminent)
                    .tint(.green)
                    .disabled(updateStore.phase.isBusy)

                    Button(role: .destructive) {
                        updateStore.rollbackToStable()
                    } label: {
                        Label("回退旧版", systemImage: "arrow.uturn.backward")
                    }
                    .disabled(updateStore.phase.isBusy)
                    Spacer()
                }
            }
            .padding(6)

        case .stagedAwaitingReboot(let rel):
            HStack(spacing: 10) {
                Image(systemName: "restart.circle.fill")
                    .font(.title2)
                    .foregroundStyle(.blue)
                VStack(alignment: .leading, spacing: 2) {
                    Text("已就绪：\(rel) 已写入 next 槽位")
                        .font(.subheadline.weight(.semibold))
                    Text("重启后将自动试飞新内核并由早期守护完成随行套件原子切换；若异常则自动回退 stable。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
                Spacer()
                Button("立即重启") {
                    updateStore.rebootNow()
                }
                .buttonStyle(.borderedProminent)
            }
            .padding(4)
        }
    }

    private func actionBadge(_ action: String) -> String {
        switch action {
        case "reuse_local":    return "本地复用"
        case "skip_installed": return "已最新"
        default:               return "需下载"
        }
    }

    private func actionColor(_ action: String) -> Color {
        switch action {
        case "reuse_local", "skip_installed": return .green
        default: return .blue
        }
    }

    private func pickLocalFile() {
        let panel = NSOpenPanel()
        panel.title = "选择本地离线更新包 (.opdpkg / boot.img.zst)"
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        if panel.runModal() == .OK, let url = panel.url {
            updateStore.inspectLocalPackage(url: url)
        }
    }
}
