// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDUnlockSettingsView — Integrated "触控解锁" Liquid Glass settings module inside OPDTouchControl.app.
// Talks directly to root LaunchDaemon opd-unlockd over /var/run/org.unixnu.opdunlock.sock
// (zero sudo popups, zero plaintext storage, zero extra menu bar icons, 100% native SF Symbols).

import AppKit
import Combine
import Darwin
import Foundation
import SwiftUI

private let kUnlockBlue = Color(red: 0.04, green: 0.52, blue: 1.0)
private let kUnlockGlassTint = Color.black.opacity(0.18)

// MARK: - Unix Domain Socket Client to opd-unlockd + Path 2B Lock Trigger

final class OPDUnlockDaemonClient {
    static let sockPath = "/var/run/org.unixnu.opdunlock.sock"

    static func send(_ payload: [String: Any]) -> [String: Any]? {
        guard let jsonData = try? JSONSerialization.data(withJSONObject: payload),
              var jsonStr = String(data: jsonData, encoding: .utf8) else {
            return nil
        }
        jsonStr.append("\n")

        let fd = Darwin.socket(AF_UNIX, SOCK_STREAM, 0)
        if fd < 0 { return nil }
        defer { Darwin.close(fd) }

        var one: Int32 = 1
        Darwin.setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: 4, tv_usec: 0)
        Darwin.setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        Darwin.setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))

        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let pathBytes = sockPath.utf8CString
        let maxLen = MemoryLayout.size(ofValue: addr.sun_path)
        if pathBytes.count > maxLen { return nil }
        withUnsafeMutablePointer(to: &addr.sun_path) { ptr in
            ptr.withMemoryRebound(to: CChar.self, capacity: maxLen) { dst in
                for i in 0..<pathBytes.count { dst[i] = pathBytes[i] }
            }
        }

        let connectRc = withUnsafePointer(to: &addr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sa in
                Darwin.connect(fd, sa, socklen_t(MemoryLayout<sockaddr_un>.size))
            }
        }
        if connectRc != 0 { return nil }

        let sendBytes = Array(jsonStr.utf8)
        var off = 0
        while off < sendBytes.count {
            let w = sendBytes.withUnsafeBytes { raw in
                Darwin.write(fd, raw.baseAddress!.advanced(by: off), sendBytes.count - off)
            }
            if w <= 0 { return nil }
            off += w
        }

        var respData = Data()
        var buf = [UInt8](repeating: 0, count: 4096)
        while true {
            let n = Darwin.read(fd, &buf, buf.count)
            if n <= 0 { break }
            respData.append(buf, count: n)
            if buf[0..<n].contains(UInt8(ascii: "\n")) || respData.count > 16384 { break }
        }
        guard !respData.isEmpty,
              let obj = try? JSONSerialization.jsonObject(with: respData) as? [String: Any] else {
            return nil
        }
        if let enabled = obj["authdbEnabled"] as? Bool {
            setCachedAuthDBEnabled(enabled)
        }
        return obj
    }

    private static let cacheLock = NSLock()
    private static var cachedAuthDBEnabled: Bool?
    /// Latched `true` once per lock cycle so `SACSwitchToLoginWindow()` can NEVER be
    /// re-entered while a prior 3–5 s Fast User Switching transition is still in flight.
    /// Cleared only on `com.apple.screenIsUnlocked` or `sessionDidBecomeActiveNotification`.
    private static var switchedForCurrentLock: Bool = false

    typealias SACVoidFn = @convention(c) () -> Void
    private static let loginFrameworkHandle: UnsafeMutableRawPointer? =
        dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY)
    private static let sacSwitchToLoginWindowFn: SACVoidFn? = {
        guard let h = loginFrameworkHandle, let ptr = dlsym(h, "SACSwitchToLoginWindow") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()
    private static let sacLockScreenImmediateFn: SACVoidFn? = {
        guard let h = loginFrameworkHandle, let ptr = dlsym(h, "SACLockScreenImmediate") else { return nil }
        return unsafeBitCast(ptr, to: SACVoidFn.self)
    }()

    static func setCachedAuthDBEnabled(_ enabled: Bool) {
        cacheLock.lock()
        cachedAuthDBEnabled = enabled
        cacheLock.unlock()
    }

    static func getCachedAuthDBEnabled() -> Bool? {
        cacheLock.lock()
        let v = cachedAuthDBEnabled
        cacheLock.unlock()
        return v
    }

    static func resetLockSwitchLatch(source: String = "unlock") {
        cacheLock.lock()
        let was = switchedForCurrentLock
        switchedForCurrentLock = false
        cacheLock.unlock()
        if was {
            print(String(format: "[%.3f] [kbd-lock] resetLockSwitchLatch src=%@", CACurrentMediaTime(), source))
            fflush(stdout)
        }
    }

    private static func tryAcquireLockSwitchLatch() -> Bool {
        cacheLock.lock()
        defer { cacheLock.unlock() }
        if switchedForCurrentLock { return false }
        switchedForCurrentLock = true
        return true
    }

    /// Warms `authdbEnabled` cache and `login.framework` symbol off the main thread so
    /// subsequent `com.apple.screenIsLocked` / Power-key lock triggers incur 0 ms I/O.
    static func primeCacheAsync() {
        _ = sacSwitchToLoginWindowFn
        DispatchQueue.global(qos: .utility).async {
            _ = send(["cmd": "status"])
        }
    }

    // Invoked by Power key (kGestKeyLockScreen) or "立即锁屏" button:
    //   - If OPDUnlock AuthDB is active -> Path 2B SACSwitchToLoginWindow() (zero double-lock!)
    //   - Otherwise -> stock SACLockScreenImmediate()
    static func triggerLockScreen() {
        // Guard: NEVER call SACSwitchToLoginWindow() if session is already off-console (prevents stacked loginwindows)
        if let dict = CGSessionCopyCurrentDictionary() as? [String: Any],
           let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool,
           !onConsole {
            return
        }
        let useSwitch: Bool
        if let cached = getCachedAuthDBEnabled() {
            useSwitch = cached
        } else {
            let status = send(["cmd": "status"])
            useSwitch = (status?["authdbEnabled"] as? Bool) ?? false
        }
        if useSwitch {
            guard tryAcquireLockSwitchLatch() else { return }
            OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
            sacSwitchToLoginWindowFn?()
        } else {
            OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
            sacLockScreenImmediateFn?()
        }
    }

    // Invoked on `com.apple.screenIsLocked` (`.deliverImmediately`), `Ctrl+Cmd+Q`, or
    // `CGSSessionScreenIsLocked` rising edge:
    // macOS's native LockScreen shield blocks all Aqua-session virtual keyboard windows.
    // Strictly latched ONCE per lock cycle (`tryAcquireLockSwitchLatch`) so we never
    // re-enter `SACSwitchToLoginWindow()` and cause SecurityAgent respawn storms.
    static func switchToLoginWindowIfAuthDBEnabled(source: String = "unknown") {
        if let dict = CGSessionCopyCurrentDictionary() as? [String: Any],
           let onConsole = dict[kCGSessionOnConsoleKey as String] as? Bool,
           !onConsole {
            return
        }
        let wasCached = getCachedAuthDBEnabled() != nil
        let enabled: Bool
        if let cached = getCachedAuthDBEnabled() {
            enabled = cached
        } else {
            let status = send(["cmd": "status"])
            enabled = (status?["authdbEnabled"] as? Bool) ?? false
        }
        guard enabled else { return }
        guard tryAcquireLockSwitchLatch() else { return }
        OPDKeySoundAudioCore.suspendAllSync(timeout: 0.5)
        let now = CACurrentMediaTime()
        let wallMs = Int64(Date().timeIntervalSince1970 * 1000.0)
        print(String(format: "[%.3f] [kbd-lock] switchToLoginWindow src=%@ wall_ms=%lld cached=%d",
                     now, source, wallMs, wasCached ? 1 : 0))
        fflush(stdout)
        sacSwitchToLoginWindowFn?()
    }
}

// MARK: - Observable Store for Unlock Settings

@MainActor
final class OPDUnlockSettingsStore: ObservableObject {
    @Published var daemonReachable: Bool = false
    @Published var authdbEnabled: Bool = false
    @Published var autoLoginEnabled: Bool = false
    @Published var username: String = NSUserName()
    @Published var pinEnabled: Bool = false
    @Published var pinLength: Int = 4
    @Published var patternEnabled: Bool = false
    @Published var defaultMode: String = "pin"     // "pin" | "pattern"
    @Published var handedness: String = "center"   // "left" | "center" | "right"
    @Published var hidePattern: Bool = false
    @Published var failCount: Int = 0
    @Published var cooldownRemaining: Int = 0
    @Published var forceNativePassword: Bool = false
    @Published var feedbackText: String = ""
    @Published var feedbackIsError: Bool = false
    @Published var busy: Bool = false

    func refresh() {
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(["cmd": "status"])
            await MainActor.run {
                self.apply(resp)
            }
        }
    }

    private func apply(_ resp: [String: Any]?) {
        guard let resp, (resp["ok"] as? Bool) == true else {
            daemonReachable = false
            return
        }
        daemonReachable = true
        authdbEnabled = (resp["authdbEnabled"] as? Bool) ?? false
        autoLoginEnabled = (resp["autoLoginEnabled"] as? Bool) ?? false
        if let u = resp["username"] as? String, !u.isEmpty { username = u }
        pinEnabled = (resp["pinEnabled"] as? Bool) ?? false
        pinLength = (resp["pinLength"] as? Int) ?? 4
        patternEnabled = (resp["patternEnabled"] as? Bool) ?? false
        defaultMode = (resp["defaultMode"] as? String) ?? "pin"
        handedness = (resp["handedness"] as? String) ?? "center"
        hidePattern = (resp["hidePattern"] as? Bool) ?? false
        failCount = (resp["failCount"] as? Int) ?? 0
        cooldownRemaining = (resp["cooldownRemaining"] as? Int) ?? 0
        forceNativePassword = (resp["forceNativePassword"] as? Bool) ?? false
    }

    func updatePrefs(defaultMode: String? = nil, handedness: String? = nil, hidePattern: Bool? = nil) {
        var req: [String: Any] = ["cmd": "set_prefs"]
        if let dm = defaultMode { req["defaultMode"] = dm; self.defaultMode = dm }
        if let h = handedness { req["handedness"] = h; self.handedness = h }
        if let hp = hidePattern { req["hidePattern"] = hp; self.hidePattern = hp }
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send(req)
            await MainActor.run { self.apply(resp) }
        }
    }

    func disableUnlock(reenableAutoLogin: Bool = false) {
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "disable_authdb",
                "reenableAutoLogin": reenableAutoLogin,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已安全还原原生登录界面"
                } else {
                    self.feedbackIsError = true
                    self.feedbackText = "停用失败：\((resp?["error"] as? String) ?? "服务未响应")"
                }
            }
        }
    }

    func enableUnlock(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "enable_authdb",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已启用触控 PIN / 手势锁屏"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password") ? "系统登录密码不正确" : "启用失败：\(err)"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func savePin(pin: String, password: String, autoEnable: Bool, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_pin",
                "username": user,
                "password": password,
                "secret": pin,
            ])
            if (resp?["ok"] as? Bool) == true && autoEnable {
                let enResp = OPDUnlockDaemonClient.send([
                    "cmd": "enable_authdb",
                    "username": user,
                    "password": password,
                ])
                await MainActor.run {
                    self.busy = false
                    self.apply(enResp ?? resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已保存 \(pin.count) 位 PIN 并启用触控解锁"
                    completion(true, self.feedbackText)
                }
                return
            }
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已更新 \(pin.count) 位 PIN 密码"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password") ? "系统登录密码错误" : "保存失败：\(err)"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func savePattern(nodes: [Int], password: String, autoEnable: Bool, completion: @escaping (Bool, String) -> Void) {
        let user = username
        let patStr = nodes.map(String.init).joined(separator: "-")
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "setup_pattern",
                "username": user,
                "password": password,
                "secret": patStr,
            ])
            if (resp?["ok"] as? Bool) == true && autoEnable {
                let enResp = OPDUnlockDaemonClient.send([
                    "cmd": "enable_authdb",
                    "username": user,
                    "password": password,
                ])
                await MainActor.run {
                    self.busy = false
                    self.apply(enResp ?? resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已保存手势并启用触控解锁"
                    completion(true, self.feedbackText)
                }
                return
            }
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已更新 3×3 九宫格手势"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "daemon_unreachable"
                    let msg = (err == "invalid_macos_password") ? "系统登录密码错误" : "保存失败：\(err)"
                    self.feedbackIsError = true
                    self.feedbackText = msg
                    completion(false, msg)
                }
            }
        }
    }

    func resetLockout(password: String, completion: @escaping (Bool, String) -> Void) {
        let user = username
        busy = true
        Task.detached(priority: .userInitiated) {
            let resp = OPDUnlockDaemonClient.send([
                "cmd": "reset_lockout",
                "username": user,
                "password": password,
            ])
            await MainActor.run {
                self.busy = false
                if (resp?["ok"] as? Bool) == true {
                    self.apply(resp)
                    self.feedbackIsError = false
                    self.feedbackText = "已重置错误计数"
                    completion(true, self.feedbackText)
                } else {
                    let err = (resp?["error"] as? String) ?? "failed"
                    self.feedbackIsError = true
                    self.feedbackText = (err == "invalid_macos_password") ? "系统登录密码错误" : "重置失败"
                    completion(false, self.feedbackText)
                }
            }
        }
    }
}

// MARK: - Interactive 3x3 Pattern Recorder (for OPDTouchControl Settings)

@available(macOS 26.0, *)
struct OPDMiniPatternRecorder: View {
    @Binding var recordedNodes: [Int]
    @State private var currentPoint: CGPoint? = nil
    @State private var dragging = false

    private let size: CGFloat = 192
    private var spacing: CGFloat { size / 3.0 }

    private func center(for i: Int) -> CGPoint {
        CGPoint(x: spacing * (CGFloat(i % 3) + 0.5), y: spacing * (CGFloat(i / 3) + 0.5))
    }

    private func midpoint(_ a: Int, _ b: Int) -> Int? {
        let ar = a / 3, ac = a % 3, br = b / 3, bc = b % 3
        let dr = ar - br, dc = ac - bc
        if (dr == 0 && abs(dc) == 2) || (dc == 0 && abs(dr) == 2) || (abs(dr) == 2 && abs(dc) == 2) {
            return ((ar + br) / 2) * 3 + ((ac + bc) / 2)
        }
        return nil
    }

    private func hit(_ pt: CGPoint) -> Int? {
        for i in 0..<9 {
            let c = center(for: i)
            let dx = pt.x - c.x, dy = pt.y - c.y
            if dx * dx + dy * dy <= 24 * 24 { return i }
        }
        return nil
    }

    var body: some View {
        ZStack {
            Canvas { ctx, _ in
                guard !recordedNodes.isEmpty else { return }
                var p = Path()
                p.move(to: center(for: recordedNodes[0]))
                for n in recordedNodes.dropFirst() { p.addLine(to: center(for: n)) }
                if dragging, let cp = currentPoint { p.addLine(to: cp) }
                ctx.stroke(p, with: .color(kUnlockBlue.opacity(0.9)),
                           style: StrokeStyle(lineWidth: 3.5, lineCap: .round, lineJoin: .round))
            }
            ForEach(0..<9, id: \.self) { i in
                let on = recordedNodes.contains(i)
                Circle()
                    .fill(on ? Color.white : Color.white.opacity(0.18))
                    .frame(width: 34, height: 34)
                    .overlay(
                        Circle()
                            .fill(on ? kUnlockBlue : Color.white.opacity(0.75))
                            .frame(width: on ? 12 : 8, height: on ? 12 : 8)
                    )
                    .position(center(for: i))
            }
        }
        .frame(width: size, height: size)
        .background(Color.white.opacity(0.06), in: RoundedRectangle(cornerRadius: 18, style: .continuous))
        .contentShape(Rectangle())
        .gesture(
            DragGesture(minimumDistance: 0)
                .onChanged { v in
                    if !dragging {
                        dragging = true
                        recordedNodes = []
                    }
                    currentPoint = v.location
                    if let h = hit(v.location), !recordedNodes.contains(h) {
                        if let prev = recordedNodes.last, let m = midpoint(prev, h), !recordedNodes.contains(m) {
                            recordedNodes.append(m)
                        }
                        recordedNodes.append(h)
                    }
                }
                .onEnded { _ in
                    dragging = false
                    currentPoint = nil
                }
        )
    }
}

// MARK: - Inline Liquid Glass "触控解锁" Card inside OPDControlCenterPanelView

enum OPDUnlockEditorMode {
    case none
    case pin
    case pattern
    case enableAuth
    case syncPassword
}

@available(macOS 26.0, *)
struct OPDUnlockControlCard: View {
    @ObservedObject var unlockStore: OPDUnlockSettingsStore
    @Binding var expanded: Bool
    let onDismissPanel: () -> Void

    @State private var editor: OPDUnlockEditorMode = .none
    @State private var macosPassword: String = ""
    @State private var newPin: String = ""
    @State private var recordedPattern: [Int] = []
    @State private var localMsg: String = ""
    @State private var localErr: Bool = false

    private var subtitleText: String {
        if !unlockStore.daemonReachable { return "后台服务未连接" }
        if !unlockStore.authdbEnabled {
            if unlockStore.pinEnabled || unlockStore.patternEnabled { return "已配置 · 未启用" }
            return "未配置"
        }
        let modeName = unlockStore.defaultMode == "pattern" ? "九宫格手势" : "\(unlockStore.pinLength) 位 PIN"
        return "已启用 · \(modeName)"
    }

    var body: some View {
        VStack(spacing: 0) {
            HStack(spacing: 8) {
                Button {
                    withAnimation(.snappy(duration: 0.22)) {
                        expanded.toggle()
                        if expanded { unlockStore.refresh() }
                    }
                } label: {
                    HStack(spacing: 10) {
                        ZStack {
                            Circle()
                                .fill(unlockStore.authdbEnabled ? Color.white : Color.white.opacity(0.18))
                                .frame(width: 32, height: 32)
                            Image(systemName: unlockStore.authdbEnabled ? "lock.shield.fill" : "lock.fill")
                                .font(.system(size: 14.5, weight: .semibold))
                                .foregroundStyle(unlockStore.authdbEnabled ? kUnlockBlue : Color.white.opacity(0.92))
                        }
                        VStack(alignment: .leading, spacing: 1) {
                            Text("触控解锁")
                                .font(.system(size: 12.5, weight: .semibold))
                                .foregroundStyle(.white)
                                .shadow(color: .black.opacity(0.28), radius: 2, y: 0.5)
                            Text(subtitleText)
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(unlockStore.authdbEnabled ? 0.92 : 0.72))
                                .lineLimit(1)
                        }
                        Spacer(minLength: 0)
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)

                // Quick Lock Screen button
                Button {
                    onDismissPanel()
                    DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) {
                        OPDUnlockDaemonClient.triggerLockScreen()
                    }
                } label: {
                    Image(systemName: "lock.fill")
                        .font(.system(size: 12, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.92))
                        .frame(width: 28, height: 28)
                        .background(Color.white.opacity(0.16), in: Circle())
                }
                .buttonStyle(.plain)
                .help("立即锁屏")

                Button {
                    withAnimation(.snappy(duration: 0.22)) {
                        expanded.toggle()
                        if expanded { unlockStore.refresh() }
                    }
                } label: {
                    Image(systemName: "chevron.right")
                        .font(.system(size: 10.5, weight: .semibold))
                        .foregroundStyle(.white.opacity(0.82))
                        .rotationEffect(.degrees(expanded ? 90 : 0))
                        .frame(width: 24, height: 28)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
            }
            .padding(.horizontal, 12)
            .padding(.vertical, 9)

            if expanded {
                Rectangle()
                    .fill(Color.white.opacity(0.18))
                    .frame(height: 0.75)
                    .padding(.horizontal, 12)

                VStack(alignment: .leading, spacing: 9) {
                    // Master Enable / Disable switch
                    HStack {
                        Text("启用大按钮 PIN / 手势锁屏")
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.95))
                        Spacer()
                        Toggle("", isOn: Binding(
                            get: { unlockStore.authdbEnabled },
                            set: { wantOn in
                                if !wantOn {
                                    unlockStore.disableUnlock(reenableAutoLogin: false)
                                } else if unlockStore.pinEnabled || unlockStore.patternEnabled {
                                    editor = .enableAuth
                                    macosPassword = ""
                                    localMsg = ""
                                } else {
                                    editor = .pin
                                    macosPassword = ""
                                    newPin = ""
                                    localMsg = ""
                                }
                            }
                        ))
                        .labelsHidden()
                        .toggleStyle(.switch)
                        .controlSize(.mini)
                    }

                    // Default Unlock Method picker
                    HStack {
                        Text("默认方式")
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        HStack(spacing: 4) {
                            modeChoiceChip("PIN 密码", icon: "circle.grid.3x3.fill",
                                           active: unlockStore.defaultMode == "pin",
                                           enabled: unlockStore.pinEnabled) {
                                unlockStore.updatePrefs(defaultMode: "pin")
                            }
                            modeChoiceChip("九宫格手势", icon: "point.3.connected.trianglepath.dotted",
                                           active: unlockStore.defaultMode == "pattern",
                                           enabled: unlockStore.patternEnabled) {
                                unlockStore.updatePrefs(defaultMode: "pattern")
                            }
                        }
                    }

                    // One-handed bias picker
                    HStack {
                        Text("单手偏置")
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        HStack(spacing: 4) {
                            handChoiceChip("偏左", icon: "arrow.left.to.line", key: "left")
                            handChoiceChip("居中", icon: "align.horizontal.center.fill", key: "center")
                            handChoiceChip("偏右", icon: "arrow.right.to.line", key: "right")
                        }
                    }

                    // Hide pattern trail toggle
                    HStack {
                        Text("手势隐私模式（隐藏连线）")
                            .font(.system(size: 11.5, weight: .medium))
                            .foregroundStyle(.white.opacity(0.92))
                        Spacer()
                        Toggle("", isOn: Binding(
                            get: { unlockStore.hidePattern },
                            set: { unlockStore.updatePrefs(hidePattern: $0) }
                        ))
                        .labelsHidden()
                        .toggleStyle(.switch)
                        .controlSize(.mini)
                    }

                    // Lockout status indicator if non-zero
                    if unlockStore.failCount > 0 || unlockStore.forceNativePassword {
                        HStack(spacing: 6) {
                            Image(systemName: "exclamationmark.triangle.fill")
                                .font(.system(size: 11))
                                .foregroundStyle(.orange)
                            Text(unlockStore.forceNativePassword
                                 ? "已锁定：需使用系统密码解锁"
                                 : "累计错误 \(unlockStore.failCount) 次")
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(0.88))
                            Spacer()
                        }
                    }

                    // Action buttons: Set PIN / Record Pattern / Sync Password
                    HStack(spacing: 6) {
                        actionPill(icon: "circle.grid.3x3.fill",
                                   label: unlockStore.pinEnabled ? "改 PIN" : "设 PIN") {
                            editor = (editor == .pin) ? .none : .pin
                            macosPassword = ""
                            newPin = ""
                            localMsg = ""
                        }
                        actionPill(icon: "point.3.connected.trianglepath.dotted",
                                   label: unlockStore.patternEnabled ? "改手势" : "录手势") {
                            editor = (editor == .pattern) ? .none : .pattern
                            macosPassword = ""
                            recordedPattern = []
                            localMsg = ""
                        }
                        actionPill(icon: "arrow.triangle.2.circlepath", label: "同步密码") {
                            editor = (editor == .syncPassword) ? .none : .syncPassword
                            macosPassword = ""
                            newPin = ""
                            localMsg = ""
                        }
                    }

                    // Inline editor drawer
                    if editor != .none {
                        editorDrawer
                    }

                    if !unlockStore.feedbackText.isEmpty && editor == .none {
                        HStack(spacing: 5) {
                            Image(systemName: unlockStore.feedbackIsError ? "xmark.circle.fill" : "checkmark.circle.fill")
                                .font(.system(size: 11))
                                .foregroundStyle(unlockStore.feedbackIsError ? .red : .green)
                            Text(unlockStore.feedbackText)
                                .font(.system(size: 10.5, weight: .medium))
                                .foregroundStyle(.white.opacity(0.88))
                        }
                    }
                }
                .padding(.horizontal, 12)
                .padding(.vertical, 10)
            }
        }
        .glassEffect(.clear.tint(kUnlockGlassTint), in: RoundedRectangle(cornerRadius: 22, style: .continuous))
        .onAppear {
            unlockStore.refresh()
        }
    }

    @ViewBuilder
    private var editorDrawer: some View {
        VStack(alignment: .leading, spacing: 8) {
            Text(editorTitle)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(.white.opacity(0.9))

            SecureField("输入当前 macOS 登录密码校验", text: $macosPassword)
                .textFieldStyle(.plain)
                .font(.system(size: 12))
                .foregroundStyle(.white)
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
                .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 8))

            if editor == .pin || editor == .syncPassword {
                SecureField("输入 4 或 6 位数字 PIN", text: $newPin)
                    .textFieldStyle(.plain)
                    .font(.system(size: 12))
                    .foregroundStyle(.white)
                    .padding(.horizontal, 10)
                    .padding(.vertical, 6)
                    .background(Color.white.opacity(0.14), in: RoundedRectangle(cornerRadius: 8))
            }

            if editor == .pattern {
                HStack {
                    Spacer()
                    OPDMiniPatternRecorder(recordedNodes: $recordedPattern)
                    Spacer()
                }
                Text(recordedPattern.count >= 4 ? "已录制 \(recordedPattern.count) 个节点" : "请至少连接 4 个节点")
                    .font(.system(size: 10.5))
                    .foregroundStyle(.white.opacity(0.75))
            }

            if !localMsg.isEmpty {
                Text(localMsg)
                    .font(.system(size: 10.5, weight: .medium))
                    .foregroundStyle(localErr ? Color.red.opacity(0.95) : Color.green)
            }

            HStack(spacing: 8) {
                Button("取消") {
                    editor = .none
                    macosPassword = ""
                    newPin = ""
                    recordedPattern = []
                }
                .buttonStyle(.plain)
                .font(.system(size: 11, weight: .medium))
                .foregroundStyle(.white.opacity(0.82))
                .padding(.horizontal, 10)
                .padding(.vertical, 5)
                .background(Color.white.opacity(0.14), in: Capsule())

                Spacer()

                Button(unlockStore.busy ? "校验中..." : "确认保存") {
                    commitEditor()
                }
                .buttonStyle(.plain)
                .disabled(unlockStore.busy)
                .font(.system(size: 11, weight: .semibold))
                .foregroundStyle(kUnlockBlue)
                .padding(.horizontal, 12)
                .padding(.vertical, 5)
                .background(Color.white, in: Capsule())
            }
        }
        .padding(10)
        .background(Color.black.opacity(0.24), in: RoundedRectangle(cornerRadius: 14, style: .continuous))
    }

    private var editorTitle: String {
        switch editor {
        case .pin:          return "设置 / 修改数字 PIN（4–8 位）"
        case .pattern:      return "录制 3×3 九宫格解锁手势"
        case .enableAuth:   return "校验系统密码以启用触控锁屏"
        case .syncPassword: return "系统改密后重新加密同步 Vault"
        case .none:         return ""
        }
    }

    private func commitEditor() {
        localMsg = ""
        localErr = false
        guard !macosPassword.isEmpty else {
            localErr = true; localMsg = "请先输入当前 macOS 登录密码"; return
        }
        let pw = macosPassword
        switch editor {
        case .pin, .syncPassword:
            let digits = newPin.filter(\.isNumber)
            guard digits.count >= 4 && digits.count <= 8 && digits == newPin else {
                localErr = true; localMsg = "PIN 需为 4–8 位纯数字"; return
            }
            unlockStore.savePin(pin: digits, password: pw, autoEnable: !unlockStore.authdbEnabled) { ok, msg in
                if ok { editor = .none; macosPassword = ""; newPin = "" }
                else { localErr = true; localMsg = msg }
            }
        case .pattern:
            guard recordedPattern.count >= 4 else {
                localErr = true; localMsg = "手势至少需连接 4 个节点"; return
            }
            unlockStore.savePattern(nodes: recordedPattern, password: pw, autoEnable: !unlockStore.authdbEnabled) { ok, msg in
                if ok { editor = .none; macosPassword = ""; recordedPattern = [] }
                else { localErr = true; localMsg = msg }
            }
        case .enableAuth:
            unlockStore.enableUnlock(password: pw) { ok, msg in
                if ok { editor = .none; macosPassword = "" }
                else { localErr = true; localMsg = msg }
            }
        case .none:
            break
        }
    }

    @ViewBuilder
    private func modeChoiceChip(_ title: String, icon: String, active: Bool, enabled: Bool, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 9.5, weight: .semibold))
                Text(title).font(.system(size: 10.5, weight: .semibold))
            }
            .foregroundStyle(active ? kUnlockBlue : .white.opacity(enabled ? 0.90 : 0.40))
            .padding(.horizontal, 7)
            .padding(.vertical, 3)
            .background(active ? Color.white : Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
        .disabled(!enabled)
    }

    @ViewBuilder
    private func handChoiceChip(_ title: String, icon: String, key: String) -> some View {
        let on = (unlockStore.handedness == key)
        Button {
            unlockStore.updatePrefs(handedness: key)
        } label: {
            HStack(spacing: 3) {
                Image(systemName: icon).font(.system(size: 9, weight: .semibold))
                Text(title).font(.system(size: 10, weight: .semibold))
            }
            .foregroundStyle(on ? kUnlockBlue : .white.opacity(0.88))
            .padding(.horizontal, 7)
            .padding(.vertical, 3)
            .background(on ? Color.white : Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
    }

    @ViewBuilder
    private func actionPill(icon: String, label: String, action: @escaping () -> Void) -> some View {
        Button(action: action) {
            HStack(spacing: 4) {
                Image(systemName: icon).font(.system(size: 10, weight: .semibold))
                Text(label).font(.system(size: 10.5, weight: .semibold))
            }
            .foregroundStyle(.white)
            .padding(.horizontal, 8)
            .padding(.vertical, 5)
            .frame(maxWidth: .infinity)
            .background(Color.white.opacity(0.16), in: Capsule())
        }
        .buttonStyle(.plain)
    }
}
