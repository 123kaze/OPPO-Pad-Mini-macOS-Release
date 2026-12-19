// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPDMark Module 5 — Browser Engine (WKWebView WebGPU + WebGL2) & JavaScriptCore/WASM.

import Foundation
import WebKit
import JavaScriptCore
import AppKit

public enum WebModule {

    private final class WebBenchCoordinator: NSObject, WKScriptMessageHandler, WKNavigationDelegate {
        var onComplete: (([String: Any]) -> Void)?
        private var finished = false

        func userContentController(_ userContentController: WKUserContentController, didReceive message: WKScriptMessage) {
            guard !finished else { return }
            finished = true
            if let str = message.body as? String,
               let data = str.data(using: .utf8),
               let dict = try? JSONSerialization.jsonObject(with: data) as? [String: Any] {
                onComplete?(dict)
            } else {
                onComplete?([:])
            }
        }

        func webView(_ webView: WKWebView, didFail navigation: WKNavigation!, withError error: Error) {
            guard !finished else { return }
            finished = true
            onComplete?(["error": error.localizedDescription])
        }
    }

    public static func run(stageHost: BenchmarkStageWindow?, resourceBundle: Bundle) -> [BenchmarkItemResult] {
        var results: [BenchmarkItemResult] = []

        // Try running full WKWebView suite (WebGL2 + WebGPU + WebKit JS/WASM) with 18s hard timeout
        let webPayload = runWKWebViewSuite(stageHost: stageHost, resourceBundle: resourceBundle, timeoutSeconds: 18.0)

        // 1. WebGPU
        if let wgpu = webPayload?["webgpu"] as? [String: Any] {
            let statusStr = (wgpu["status"] as? String) ?? "SKIP"
            let status = BenchmarkStatus(rawValue: statusStr) ?? .skip
            let gflops = (wgpu["gflops"] as? NSNumber)?.doubleValue ?? 0.0
            let fps = (wgpu["fps"] as? NSNumber)?.doubleValue ?? 0.0
            let dur = (wgpu["duration_s"] as? NSNumber)?.doubleValue ?? 0.0
            let cs = (wgpu["checksum"] as? String) ?? ""
            let notes = (wgpu["notes"] as? String) ?? ""
            let score = status == .pass ? ScoringEngine.scoreHigherIsBetter(measured: max(gflops, 1.0), reference: 180.0) : 0.0
            results.append(BenchmarkItemResult(
                id: "web.webgpu",
                name: "WKWebView WebGPU Compute & Render",
                category: .web,
                status: status,
                score: score,
                metrics: [
                    "gflops": .number(gflops),
                    "render_fps": .number(fps),
                    "primary_value": .number(gflops),
                    "primary_unit": .text("GFLOPS")
                ],
                checksum: cs,
                duration_s: dur,
                notes: notes
            ))
        } else {
            results.append(BenchmarkItemResult(
                id: "web.webgpu",
                name: "WKWebView WebGPU Compute & Render",
                category: .web,
                status: .skip,
                score: 0,
                duration_s: 0,
                notes: "WKWebView stage unavailable or timed out"
            ))
        }

        // 2. WebGL2
        if let wgl = webPayload?["webgl2"] as? [String: Any] {
            let statusStr = (wgl["status"] as? String) ?? "SKIP"
            let status = BenchmarkStatus(rawValue: statusStr) ?? .skip
            let fps = (wgl["fps"] as? NSNumber)?.doubleValue ?? 0.0
            let msPerFrame = (wgl["ms_per_frame"] as? NSNumber)?.doubleValue ?? 0.0
            let dur = (wgl["duration_s"] as? NSNumber)?.doubleValue ?? 0.0
            let cs = (wgl["checksum"] as? String) ?? ""
            let notes = (wgl["notes"] as? String) ?? ""
            let score = status == .pass ? ScoringEngine.scoreHigherIsBetter(measured: fps, reference: 450.0) : 0.0
            results.append(BenchmarkItemResult(
                id: "web.webgl2",
                name: "WKWebView WebGL2 Shader & Readback",
                category: .web,
                status: status,
                score: score,
                metrics: [
                    "fps": .number(fps),
                    "ms_per_frame": .number(msPerFrame),
                    "primary_value": .number(fps),
                    "primary_unit": .text("FPS")
                ],
                checksum: cs,
                duration_s: dur,
                notes: notes
            ))
        } else {
            results.append(BenchmarkItemResult(
                id: "web.webgl2",
                name: "WKWebView WebGL2 Shader & Readback",
                category: .web,
                status: .skip,
                score: 0,
                duration_s: 0,
                notes: "WKWebView stage unavailable or timed out"
            ))
        }

        // 3. JavaScriptCore + WASM (prefers WebKit result; always verifies direct JavaScriptCore too)
        results.append(runJSCAndWasm(webKitSubResult: webPayload?["jswasm"] as? [String: Any]))
        return results
    }

    private static func runWKWebViewSuite(stageHost: BenchmarkStageWindow?, resourceBundle: Bundle, timeoutSeconds: Double) -> [String: Any]? {
        guard let htmlURL = findWebBenchHTML(resourceBundle: resourceBundle),
              let html = try? String(contentsOf: htmlURL, encoding: .utf8) else {
            return nil
        }

        let sem = DispatchSemaphore(value: 0)
        var captured: [String: Any]? = nil
        var webView: WKWebView?
        var coordinator: WebBenchCoordinator?

        DispatchQueue.main.async {
            let cfg = WKWebViewConfiguration()
            let ucc = WKUserContentController()
            let coord = WebBenchCoordinator()
            coord.onComplete = { dict in
                captured = dict
                sem.signal()
            }
            ucc.add(coord, name: "opdmark")
            cfg.userContentController = ucc
            cfg.preferences.setValue(true, forKey: "developerExtrasEnabled")

            let wv = WKWebView(frame: NSRect(x: 0, y: 0, width: 640, height: 560), configuration: cfg)
            wv.navigationDelegate = coord
            coordinator = coord
            webView = wv

            if let stage = stageHost {
                stage.showContentView(wv, title: "OPDMark — WebGL2 / WebGPU / WASM")
            }
            wv.loadHTMLString(html, baseURL: htmlURL.deletingLastPathComponent())
        }

        _ = sem.wait(timeout: .now() + timeoutSeconds)

        DispatchQueue.main.sync {
            _ = coordinator
            webView?.configuration.userContentController.removeScriptMessageHandler(forName: "opdmark")
            webView?.stopLoading()
            stageHost?.clearContentView()
            webView = nil
            coordinator = nil
        }

        return captured
    }

    private static func findWebBenchHTML(resourceBundle: Bundle) -> URL? {
        if let u = resourceBundle.url(forResource: "web_bench", withExtension: "html") {
            return u
        }
        // Fallback: look alongside executable's Resources
        if let resURL = Bundle.main.resourceURL {
            let candidate = resURL.appendingPathComponent("web_bench.html")
            if FileManager.default.fileExists(atPath: candidate.path) { return candidate }
        }
        return nil
    }

    private static func runJSCAndWasm(webKitSubResult: [String: Any]?) -> BenchmarkItemResult {
        let t0 = CFAbsoluteTimeGetCurrent()
        // Always run deterministic JavaScriptCore benchmark directly (zero GUI dependency!)
        guard let ctx = JSContext() else {
            return BenchmarkItemResult(id: "web.jsc_wasm", name: "JavaScriptCore & WASM", category: .web, status: .fail, score: 0, duration_s: 0, notes: "JSContext init failed")
        }

        let script = """
        (function() {
            var acc = 0x12345678 >>> 0;
            var n = 20000000;
            var t0 = Date.now();
            for (var i = 0; i < n; i++) {
                acc = (Math.imul(acc, 1664525) + 1013904223) >>> 0;
                acc ^= i;
            }
            var dt = Math.max(1, Date.now() - t0);
            var obj = { list: [] };
            for (var j = 0; j < 400; j++) obj.list.push({ k: j, v: (acc ^ j) >>> 0 });
            for (var r = 0; r < 60; r++) {
                var p = JSON.parse(JSON.stringify(obj));
                acc ^= p.list.length;
            }
            return { mops: (n / (dt / 1000.0)) / 1e6, digest: ((acc >>> 0).toString(16)).padStart(8, '0') };
        })();
        """
        let jscStart = CFAbsoluteTimeGetCurrent()
        let val = ctx.evaluateScript(script)
        let jscElapsed = max(1e-6, CFAbsoluteTimeGetCurrent() - jscStart)
        let innerMops = val?.forProperty("mops")?.toDouble() ?? 0.0
        let jscMops = (innerMops.isFinite && innerMops > 0) ? innerMops : ((20_000_000.0 / jscElapsed) / 1e6)
        let jscDigest = val?.forProperty("digest")?.toString() ?? "00000000"

        let wkJsMops = (webKitSubResult?["js_mops"] as? NSNumber)?.doubleValue ?? 0.0
        let wkWasmMops = (webKitSubResult?["wasm_mops"] as? NSNumber)?.doubleValue ?? 0.0
        let wkDigest = (webKitSubResult?["checksum"] as? String) ?? ""

        let combinedMops: Double
        if wkJsMops > 0 && wkWasmMops > 0 {
            combinedMops = ScoringEngine.geometricMean([wkJsMops, wkWasmMops])
        } else if wkWasmMops > 0 {
            combinedMops = ScoringEngine.geometricMean([jscMops, wkWasmMops])
        } else {
            combinedMops = jscMops
        }
        let score = ScoringEngine.scoreHigherIsBetter(measured: combinedMops, reference: 750.0)
        let finalDigest = wkDigest.isEmpty ? jscDigest : "\(jscDigest)_\(wkDigest)"

        return BenchmarkItemResult(
            id: "web.jsc_wasm",
            name: "JavaScriptCore & WebAssembly Compute",
            category: .web,
            status: .pass,
            score: score,
            metrics: [
                "jsc_mops": .number(jscMops),
                "webkit_js_mops": .number(wkJsMops),
                "wasm_mops": .number(wkWasmMops),
                "primary_value": .number(combinedMops),
                "primary_unit": .text("Mops/s")
            ],
            checksum: finalDigest,
            duration_s: CFAbsoluteTimeGetCurrent() - t0,
            notes: String(format: "JSC=%.1f Mops/s, WebKit JS=%.1f Mops/s, WASM=%.1f Mops/s", jscMops, wkJsMops, wkWasmMops)
        )
    }
}
