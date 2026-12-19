// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark — Non-activating visual stage window for live 120 Hz Metal & WKWebView benchmarks.

import Foundation
import AppKit

public final class BenchmarkStageWindow {
    private var panel: NSPanel?

    public init() {}

    public static func isWindowServerAvailable() -> Bool {
        var available = false
        let check = {
            available = !(NSScreen.screens.isEmpty)
        }
        if Thread.isMainThread {
            check()
        } else {
            DispatchQueue.main.sync(execute: check)
        }
        return available
    }

    public func showContentView(_ view: NSView, title: String) {
        assert(Thread.isMainThread)
        let size = view.frame.size
        let screen = NSScreen.main ?? NSScreen.screens.first
        let screenFrame = screen?.visibleFrame ?? NSRect(x: 0, y: 0, width: 1280, height: 800)
        let origin = NSPoint(
            x: screenFrame.midX - size.width * 0.5,
            y: screenFrame.midY - size.height * 0.5
        )
        let rect = NSRect(origin: origin, size: size)

        if panel == nil {
            let p = NSPanel(
                contentRect: rect,
                styleMask: [.titled, .nonactivatingPanel, .utilityWindow],
                backing: .buffered,
                defer: false
            )
            p.isFloatingPanel = true
            p.level = .floating
            p.hidesOnDeactivate = false
            p.isReleasedWhenClosed = false
            p.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary]
            p.backgroundColor = NSColor(calibratedRed: 0.04, green: 0.06, blue: 0.11, alpha: 1.0)
            panel = p
        }

        if let p = panel {
            p.title = title
            p.setContentSize(size)
            p.setFrameOrigin(origin)
            p.contentView = view
            p.orderFrontRegardless()
        }
    }

    public func clearContentView() {
        assert(Thread.isMainThread)
        panel?.contentView = nil
        panel?.orderOut(nil)
    }

    public func close() {
        let tearDown = {
            self.panel?.contentView = nil
            self.panel?.orderOut(nil)
            self.panel?.close()
            self.panel = nil
        }
        if Thread.isMainThread {
            tearDown()
        } else {
            DispatchQueue.main.sync(execute: tearDown)
        }
    }
}
