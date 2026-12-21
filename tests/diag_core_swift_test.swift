// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side Gate C unit tests for OPDDiagCore (crash/panic scene preservation,
// per-process .ips deduplication, ARM64 threadState/ASI/lastExceptionBacktrace/UUID,
// multi-process .spin/.hang/.diag stack extraction, process snapshot, and predicates).

import Foundation

var passed = 0
var failed = 0

func check(_ cond: Bool, _ msg: String, line: Int = #line) {
    if cond {
        passed += 1
    } else {
        failed += 1
        fputs("FAIL (line \(line)): \(msg)\n", stderr)
    }
}

func makeIps(
    proc: String,
    excType: String,
    signal: String,
    subtype: String = "",
    codes: String = "",
    img: String,
    uuid: String = "11111111-2222-3333-4444-555555555555",
    version: String = "3.0.4",
    path: String = "/System/Library/Frameworks/ImageIO.framework/ImageIO",
    sym: String,
    asiMsg: String? = nil,
    includeLastExc: Bool = false,
    includeRegs: Bool = false
) -> String {
    var excObj: [String: Any] = ["type": excType, "signal": signal]
    if !subtype.isEmpty { excObj["subtype"] = subtype }
    if !codes.isEmpty { excObj["codes"] = codes }

    var trigThread: [String: Any] = [
        "triggered": true,
        "queue": "com.apple.main-thread",
        "frames": [
            ["imageIndex": 0, "imageOffset": 0x7c3ac, "symbol": sym, "symbolLocation": 384]
        ]
    ]
    if includeRegs {
        trigThread["threadState"] = [
            "pc": ["value": 0x19a07c3ac],
            "lr": ["value": 0x19a07c300],
            "sp": ["value": 0x16f000100],
            "fp": ["value": 0x16f000180],
            "esr": ["value": 0x92000046],
            "far": ["value": 0x20],
            "x": [
                ["value": 0x0],
                ["value": 0x105500000],
            ]
        ]
    }

    var payload: [String: Any] = [
        "procName": proc,
        "pid": 4242,
        "captureTime": "2026-12-21 06:05:00.1234 -0800",
        "procPath": "/Applications/\(proc).app/Contents/MacOS/\(proc)",
        "exception": excObj,
        "termination": [
            "namespace": "SIGNAL",
            "code": 11,
            "indicator": "Segmentation fault: 11",
            "reasons": ["Namespace SIGNAL, Code 11 Segmentation fault: 11"]
        ],
        "vmRegionInfo": "0x20 is not in any region.\nREGION TYPE START - END",
        "usedImages": [
            ["name": img, "uuid": uuid, "CFBundleShortVersionString": version, "path": path],
            ["name": "Foundation", "uuid": "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE", "CFBundleShortVersionString": "6.9", "path": "/System/Library/Frameworks/Foundation.framework/Foundation"]
        ],
        "threads": [trigThread]
    ]
    if let asiMsg {
        payload["asi"] = ["libsystem_c.dylib": [asiMsg]]
    }
    if includeLastExc {
        payload["lastExceptionBacktrace"] = [
            ["imageIndex": 1, "imageOffset": 0x1234, "symbol": "-[NSAssertionHandler handleFailureInMethod:]", "symbolLocation": 16]
        ]
    }
    let data = try! JSONSerialization.data(withJSONObject: payload, options: [])
    return "{\"app_name\":\"\(proc)\"}\n" + String(data: data, encoding: .utf8)!
}

@main
struct DiagCoreSwiftTest {
static func main() {
// 1. Unified log & GPU/Metal predicates use valid eventMessage key & filter spam
do {
    let pred = OPDDiagCore.unifiedLogPredicate()
    check(pred.contains("eventMessage CONTAINS"), "uses valid eventMessage key")
    check(!pred.contains("composedMessage"), "never uses invalid composedMessage key")
    check(pred.contains("hid_event_callback: Invalid event type"), "suppresses SkyLight digitizer spam")
    check(pred.contains("batteryHealth"), "suppresses powerd batteryHealth spam")
    check(pred.contains("com.apple.xnu.net.tcp"), "suppresses default-level tcp flow spam")
    check(pred.contains("native-metal:"), "captures native-metal logs")
    check(pred.contains("spindump"), "captures spindump notices")

    let gpuPred = OPDDiagCore.gpuMetalLogPredicate()
    check(gpuPred.contains("NativeAdrenoMetal"), "gpu predicate captures NativeAdrenoMetal")
    check(gpuPred.contains("spindump"), "gpu predicate captures spindump")
}

// 2. Per-process .ips deduplication + full crash scene preservation (faultingAddress, regs, ASI, lastExceptionBacktrace, UUID, raw selection)
do {
    var entries: [OPDDiagReportInput] = []
    for i in 1...16 {
        entries.append(OPDDiagReportInput(
            fileName: "photolibraryd-2026-12-21-060\(i).ips",
            content: makeIps(
                proc: "photolibraryd",
                excType: "EXC_BAD_ACCESS",
                signal: "SIGSEGV",
                subtype: "KERN_INVALID_ADDRESS at 0x0000000000000020",
                codes: "KERN_INVALID_ADDRESS at 0x0000000000000020",
                img: "ImageIO",
                sym: "-[HDRImageConverter_Metal encodeInputImage:]",
                includeRegs: true
            )
        ))
    }
    entries.append(OPDDiagReportInput(
        fileName: "WeChat-2026-12-21-0609.ips",
        content: makeIps(
            proc: "WeChat",
            excType: "EXC_CRASH",
            signal: "SIGABRT",
            img: "WeChat",
            uuid: "99999999-8888-7777-6666-555555555555",
            version: "4.0.1",
            path: "/Applications/WeChat.app/Contents/MacOS/WeChat",
            sym: "abort",
            asiMsg: "Fatal assertion: texture format unsupported",
            includeLastExc: true
        )
    ))
    let panicIps = "{\"bug_type\":\"210\"}\n" + #"{"build":"macOS 27.3","date":"2026-12-21 05:59:00","panicString":"panic(cpu 0 caller 0xfffffe0012345678): SMMU fault on CB0\nBacktrace: 0xfffffe001111"}"#
    entries.append(OPDDiagReportInput(fileName: "panic-full-2026-12-21-0559.ips", content: panicIps))

    let bundle = OPDDiagCore.summarizeIpsReports(entries)
    check(bundle.totalReports == 18, "total reports counted")
    check(bundle.panicCount == 1, "kernel panic counted separately")
    check(bundle.distinctGroups == 3, "panic + 2 distinct user processes")
    check(bundle.selectedRawFiles.first == "panic-full-2026-12-21-0559.ips", "panic prioritized first for raw crashes/")
    check(bundle.selectedRawFiles.contains("photolibraryd-2026-12-21-0601.ips"), "latest photolibraryd selected for raw crashes/")
    check(bundle.selectedRawFiles.contains("WeChat-2026-12-21-0609.ips"), "WeChat selected for raw crashes/")
    check(bundle.headlines.count == 3, "3 deduplicated headlines")
    check(bundle.summaryText.contains("KERNEL_PANIC") && bundle.summaryText.contains("SMMU fault on CB0"), "panicString preserved")
    check(bundle.summaryText.contains("KERN_INVALID_ADDRESS at 0x0000000000000020"), "faulting address/codes preserved")
    check(bundle.summaryText.contains("pc=0x19a07c3ac") && bundle.summaryText.contains("far=0x20") && bundle.summaryText.contains("x0=0x0"), "ARM64 threadState registers preserved")
    check(bundle.summaryText.contains("Fatal assertion: texture format unsupported"), "ASI message preserved")
    check(bundle.summaryText.contains("lastExceptionBacktrace") && bundle.summaryText.contains("handleFailureInMethod:"), "lastExceptionBacktrace preserved")
    check(bundle.summaryText.contains("uuid=11111111-2222-3333-4444-555555555555"), "ImageIO UUID preserved for symbolication")
    check(bundle.summaryText.contains("uuid=99999999-8888-7777-6666-555555555555") && bundle.summaryText.contains("v4.0.1"), "WeChat UUID and version preserved")
    check(bundle.summaryText.contains("vmRegionInfo: 0x20 is not in any region."), "vmRegionInfo preserved")
}

// 3. Multi-process .spin/.hang/.diag summarizer preserves cross-process heaviest stacks & raw selection
do {
    let spinSample = """
    Date/Time:        2026-12-21 06:06:10.000 -0800
    Command:          LocalSend
    Path:             /Applications/LocalSend.app/Contents/MacOS/LocalSend
    PID:              3821
    Event:            unresponsive
    Reason:           unresponsive to user input
    Duration:         10.02s
    Steps:            100

    Process:          LocalSend [3821]
    Heaviest stack for the main thread of the target process:
      100  start + 2840 (dyld)
      100  -[NSOpenPanel runModal] + 180 (AppKit)
      100  __psynch_cvwait + 8 (libsystem_kernel.dylib)

    Process:          OpenAndSavePanelService [3890]
    Heaviest stack for the main thread of the target process:
      100  -[NSXPCConnection _sendInvocation:] + 400 (Foundation)
      100  mach_msg2_trap + 8 (libsystem_kernel.dylib)

    Process:          WindowServer [140]
    Heaviest stack for the main thread of the target process:
      100  WS::Displays::commit + 64 (SkyLight)

    Binary Images:
      0x100000000 - 0x100010000 LocalSend
    """
    let res = OPDDiagCore.summarizeHangReports([
        OPDDiagReportInput(fileName: "LocalSend_2026-12-21-060610.hang", content: spinSample),
        OPDDiagReportInput(fileName: "LocalSend_2026-12-21-060625.hang", content: spinSample),
    ])
    check(res.totalReports == 2 && res.distinctGroups == 1, "deduplicated duplicate hang reports")
    check(res.selectedRawFiles == ["LocalSend_2026-12-21-060610.hang"], "raw hang selected once")
    check(res.summaryText.contains("-[NSOpenPanel runModal]"), "target process stack captured")
    check(res.summaryText.contains("Process:          OpenAndSavePanelService [3890]"), "2nd involved process header captured")
    check(res.summaryText.contains("-[NSXPCConnection _sendInvocation:]"), "2nd involved process stack captured")
    check(res.summaryText.contains("WS::Displays::commit"), "3rd involved process stack captured")
    check(!res.summaryText.contains("0x100000000 - 0x100010000"), "stops before Binary Images")
}

// 4. Process snapshot highlights blocked (U/Z/T) processes and preserves sanitized comm only
do {
    let psSample = """
      PID  PPID STAT  %CPU %MEM    RSS      ELAPSED COMM
      100     1 Ss    22.5  3.2 102400     01:02:03 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer
     3760     1 Us     0.1  5.0 512000        05:12 /Applications/WeChat.app/Contents/MacOS/WeChat
     3821     1 Z      0.0  0.1   4096        00:30 /Applications/LocalSend.app/Contents/MacOS/LocalSend
    """
    let snap = OPDDiagCore.formatProcessSnapshot(psOutput: psSample, vmStatOutput: "Pages free: 12345.\n")
    check(snap.contains("total=3"), "parsed 3 processes")
    check(snap.contains("Uninterruptible / Stopped / Zombie Processes (2)"), "flagged U and Z processes")
    check(snap.contains("WeChat") && snap.contains("LocalSend") && snap.contains("Pages free: 12345."), "process & vm_stat preserved")
}

// 5. Integration check with PR #39 OPDLogSanitizer (MAC, IPv6, paths, timestamps)
do {
    let raw = "time=12:34:56.789 mac=aa-bb-cc-dd-ee-ff ip6=2001:db8::1234 ll=fe80::1%en0. path=/Users/alice/Desktop"
    let clean = OPDLogSanitizer.sanitize(raw)
    check(clean.contains("time=12:34:56.789"), "timestamp untouched")
    check(clean.contains("mac=<MAC>"), "hyphen MAC redacted (PR #39 ICU fix)")
    check(clean.contains("ip6=<IPV6>"), "compressed IPv6 redacted")
    check(clean.contains("ll=<LINK_LOCAL_V6%en0>."), "link-local IPv6 redacted with trailing dot preserved")
    check(clean.contains("/Users/<user>/Desktop"), "username redacted")
}

// 6. Klog T0->T1 delta computation (cursor delta, no-op, ring wraparound)
do {
    let before = "line1\nline2\nline3\n"
    let after = "line1\nline2\nline3\nline4\nline5\n"
    check(OPDDiagCore.computeKlogDelta(before: before, after: after, beforeHead: 18, afterHead: 30) == "line4\nline5\n", "head delta extracts exact suffix")
    check(OPDDiagCore.computeKlogDelta(before: before, after: before, beforeHead: 18, afterHead: 18) == "", "equal head produces empty delta")
    let wrapBefore = "old0\nline1\nline2\nline3"
    let wrapAfter = "line1\nline2\nline3\nnewA\nnewB"
    check(OPDDiagCore.computeKlogDelta(before: wrapBefore, after: wrapAfter, beforeHead: 0, afterHead: 0) == "newA\nnewB", "wraparound anchor matching extracts delta")
}

// 7. GitHub Issue Form prefill URL generation (sanitization + URL length cap)
do {
    let hugeSummary = String(repeating: "user=/Users/alice/app ip=192.168.1.42 mac=aa:bb:cc:dd:ee:ff\n", count: 200)
    let url = OPDDiagCore.buildGitHubIssueURL(
        title: "FlClash 白屏 /Users/alice",
        category: "画面 / 掉帧 / 旋屏",
        buildInfo: "release=v0.5.0 git=64cf0770",
        summary: hugeSummary,
        triggerSteps: "1. 打开 FlClash\n2. 连接 10.0.0.5"
    )
    check(url != nil, "builds valid GitHub prefill URL")
    if let s = url?.absoluteString {
        check(s.count <= 6500, "prefill URL stays within 6500-char safety bound (got \(s.count))")
        check(s.contains("template=bug_report.yml"), "targets bug_report.yml template")
        check(!s.contains("alice") && !s.contains("192.168.1.42") && !s.contains("10.0.0.5") && !s.contains("aa:bb:cc"), "prefill URL redacts private paths, IPs, and MACs")
    }
}

print("diag_core_swift_test: passed=\(passed) failed=\(failed)")
exit(failed == 0 ? 0 : 1)
}
}
