#!/usr/bin/env python3
"""
Offline L1 Host-Side Virtual Keyboard Verification Suite (PASS / FAIL).
Runs real-source Swift engine tests, real AppKit offscreen render/layout/IPC tests,
real librime + rime-ice (雾凇拼音) tests, and static/packaging audits.

NOTE: Strictly offline L1 only — does NOT emit subjective 0-10 scores (per AGENTS.md).
Real-device L3 acceptance is executed separately via `scripts/verify_kbd_hi_rime_l3.py`
and `docs/kbd-uat-scenarios.md` (U1-U16).
"""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

RELEASE_ROOT = Path(__file__).resolve().parent.parent
WORKSPACE_ROOT = RELEASE_ROOT.parent
KBD_DIR = RELEASE_ROOT / "tools/tablet/OPDTouchControl/Keyboard"
IM_DIR = RELEASE_ROOT / "tools/tablet/OPDInputMethod"
OUT_VERIFY = WORKSPACE_ROOT / "out/kbd-verify"
OUT_VERIFY.mkdir(parents=True, exist_ok=True)


def run(cmd, cwd=None, check=False):
    r = subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)
    if check and r.returncode != 0:
        raise RuntimeError(f"Command failed: {' '.join(map(str, cmd))}\n{r.stdout}\n{r.stderr}")
    return r


def main():
    scores = {}
    notes = {}

    with tempfile.TemporaryDirectory() as td:
        td = Path(td)

        # 1. Real-source Swift Engine Test (D1, D2, D3, D4, D7, D8 math)
        eng_bin = td / "kbd_engine_swift_test"
        r_comp = run([
            "swiftc", "-O", "-parse-as-library",
            str(KBD_DIR / "OPDKeyboardEngine.swift"),
            str(RELEASE_ROOT / "tests/kbd_engine_swift_test.swift"),
            "-o", str(eng_bin),
        ])
        eng_ok = (r_comp.returncode == 0)
        eng_out = ""
        if eng_ok:
            r_run = run([str(eng_bin)])
            eng_ok = (r_run.returncode == 0)
            eng_out = (r_run.stdout + r_run.stderr).strip()
        else:
            eng_out = (r_comp.stdout + r_comp.stderr).strip()

        # 2. Real AppKit Offscreen Render + Layout + TopBar + IPC Test (D5, D6, D8 render, D9 IPC)
        sdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"], check=True).stdout.strip()
        ui_bin = td / "kbd_ui_render_test"
        r_ucomp = run([
            "swiftc", "-O", "-parse-as-library",
            "-target", "arm64-apple-macos26.0", "-sdk", sdk,
            str(KBD_DIR / "OPDKeyboardEngine.swift"),
            str(KBD_DIR / "OPDKeyboardIPC.swift"),
            str(KBD_DIR / "OPDKeyboardLayout.swift"),
            str(KBD_DIR / "OPDQuickTypeEngine.swift"),
            str(KBD_DIR / "OPDTopBarView.swift"),
            str(KBD_DIR / "OPDMultiTouchKeyView.swift"),
            str(RELEASE_ROOT / "tests/kbd_ui_render_test.swift"),
            "-framework", "AppKit", "-framework", "QuartzCore",
            "-framework", "AVFoundation", "-framework", "CoreText",
            "-o", str(ui_bin),
        ])
        ui_ok = (r_ucomp.returncode == 0)
        ui_out = ""
        if ui_ok:
            r_urun = run([str(ui_bin), str(OUT_VERIFY)])
            ui_ok = (r_urun.returncode == 0)
            ui_out = (r_urun.stdout + r_urun.stderr).strip()
        else:
            ui_out = (r_ucomp.stdout + r_ucomp.stderr).strip()

        # 3. Real librime + rime-ice Host Test (D9)
        im_app = RELEASE_ROOT / "out/OPDInputMethod/OPDInputMethod.app"
        rp_env = os.environ.get("RIME_PREFIX", "").strip()
        rime_prefix = rp_env or run(["brew", "--prefix", "librime"], check=False).stdout.strip()
        if rime_prefix and (Path(rime_prefix) / "include/rime_api.h").is_file():
            rime_bin = td / "kbd_rime_host_test"
            r_rcomp = run([
                "clang++", "-std=c++17", "-fobjc-arc", "-O2",
                f"-I{rime_prefix}/include",
                f"-I{IM_DIR}",
                str(IM_DIR / "OPDRimeBridge.mm"),
                str(RELEASE_ROOT / "tests/kbd_rime_host_test.mm"),
                f"-L{rime_prefix}/lib", "-lrime",
                f"-Wl,-rpath,{rime_prefix}/lib",
                "-framework", "Foundation",
                "-o", str(rime_bin),
            ])
            rime_ok = (r_rcomp.returncode == 0)
            rime_skipped = False
            rime_out = ""
            if rime_ok:
                r_rrun = run([str(rime_bin), str(im_app / "Contents/SharedSupport")])
                rime_ok = (r_rrun.returncode == 0)
                rime_out = (r_rrun.stdout + r_rrun.stderr).strip()
            else:
                rime_out = (r_rcomp.stdout + r_rcomp.stderr).strip()
        else:
            rime_ok = True
            rime_skipped = True
            rime_out = f"SKIPPED: rime_api.h not found at {rime_prefix or '(unset)'} (set RIME_PREFIX or install librime)"

    # 4. Static audits & anti-regression checks (docs/36 K5.2)
    mt_src = (KBD_DIR / "OPDMultiTouchKeyView.swift").read_text()
    panel_src = (KBD_DIR / "OPDKeyboardPanel.swift").read_text()
    qt_src = (KBD_DIR / "OPDQuickTypeEngine.swift").read_text()
    tb_src = (KBD_DIR / "OPDTopBarView.swift").read_text()
    uses_sm = "OPDKeyStrokeStateMachine" in mt_src and "stateMachine.handleTouchDown" in mt_src
    uses_composer = "OPDHidStateComposer" in mt_src and "hidComposer.beginPulse" in mt_src
    no_flick_bs = "enqueueQuickTap(mods: 0, usage: OPDHidKey.backspace)" not in mt_src.split("case .emitDoubleSpacePeriod")[0]
    serial_replace = "isLast = (i == n - 1)" in mt_src
    non_activating = "canBecomeKey: Bool { false }" in panel_src and "canBecomeMain: Bool { false }" in panel_src

    # RC1 anti-regression: show() must NEVER synchronously call resumeAudio()/AVAudioEngine.start()
    # before panel.orderFrontRegardless(), and AVAudioEngine must stay off @MainActor with backoff.
    import re as _re
    show_idx = panel_src.find("func show(animated:")
    hide_idx = panel_src.find("func hide(animated:", show_idx if show_idx >= 0 else 0)
    show_raw = panel_src[show_idx:hide_idx] if (show_idx >= 0 and hide_idx > show_idx) else ""
    show_body = "\n".join(_re.sub(r"//.*$", "", ln) for ln in show_raw.splitlines())
    panel_code = "\n".join(_re.sub(r"//.*$", "", ln) for ln in panel_src.splitlines())
    mt_code = "\n".join(_re.sub(r"//.*$", "", ln) for ln in mt_src.splitlines())
    order_pos = show_body.find("panel.orderFrontRegardless()")
    resume_pos = show_body.find("resumeAudio()")
    audio_non_blocking = (
        order_pos > 0
        and (resume_pos == -1 or resume_pos > order_pos)
        and "AVAudioEngine" not in show_body
        and "OPDKeySoundAudioCore" in qt_src
        and "DispatchQueue(label:" in qt_src
        and "nextRetryMonotonic" in qt_src
    )

    # RC2/RC3 anti-regression: no full-width keyboard .glassEffect, GPU callout layer (no NSShadow / per-tap setFrameOrigin),
    # wantsUpdateLayer CALayer highlights in OPDMultiTouchKeyView, CoreText + symbol cache in OPDTopBarView.
    no_fullwidth_glass = "OPDKeyboardGlassBackdrop" not in panel_code and "OPDKeyboardBackdropView" in panel_code
    gpu_callout_ok = (
        "OPDKeyCalloutOverlayView" in panel_code
        and "NSShadow(" not in panel_code
        and "calloutPanel.setFrameOrigin" not in panel_code
    )
    calayer_keys_ok = (
        "wantsUpdateLayer: Bool { true }" in mt_code
        and "highlightLayers" in mt_code
        and "setNeedsDisplay(" not in mt_code
    )
    gesture_overlay_ok = (
        "isGeometryFlipped = true" not in mt_code
        and "cursorHudImageCache" in mt_code
        and "syncOverlayLayers()" in mt_code
    )
    topbar_cache_ok = (
        "CTLineDraw(" in tb_src
        and "symbolCache" in tb_src
        and "textMetricsCache" in tb_src
    )

    # Check OPDInputMethod.app has ZERO /opt/homebrew or /usr/local links
    im_bin = RELEASE_ROOT / "out/OPDInputMethod/OPDInputMethod.app/Contents/MacOS/OPDInputMethod"
    tc_bin = RELEASE_ROOT / "out/OPDTouchControl/OPDTouchControl.app/Contents/MacOS/OPDTouchControl"
    leaked_deps = []
    if im_bin.exists():
        for target in [im_bin] + list((im_bin.parent.parent / "Frameworks").rglob("*.dylib")):
            ot = run(["otool", "-L", str(target)]).stdout
            for line in ot.splitlines()[1:]:
                dep = line.strip().split(" (")[0]
                if dep.startswith("/opt/homebrew/") or dep.startswith("/usr/local/"):
                    leaked_deps.append(f"{target.name} -> {dep}")
    bins_exist = im_bin.exists() and tc_bin.exists()

    pngs = list(OUT_VERIFY.glob("*.png"))
    pngs_ok = len(pngs) >= 5 and all(p.stat().st_size > 2000 for p in pngs)

    # Build strict PASS/FAIL L1 checks (no 0-10 subjective self-scoring)
    checks = {
        "L1_Engine_Swift": {
            "pass": bool(eng_ok),
            "note": "Swift engine tests (rollover, HID composer, ZH guards, gestures, avoidance)" if eng_ok else eng_out,
        },
        "L1_UI_Render_Layout_IPC": {
            "pass": bool(ui_ok),
            "note": ui_out,
        },
        "L1_Rime_Host_Bridge": {
            "pass": bool(rime_ok),
            "skipped": bool(rime_skipped),
            "note": rime_out,
        },
        "L1_Static_Architecture": {
            "pass": bool(
                uses_sm and uses_composer and no_flick_bs and serial_replace and non_activating
                and audio_non_blocking and no_fullwidth_glass and gpu_callout_ok
                and calayer_keys_ok and gesture_overlay_ok and topbar_cache_ok
            ),
            "note": (
                f"uses_sm={uses_sm} uses_composer={uses_composer} no_flick_bs={no_flick_bs} "
                f"serial_replace={serial_replace} non_activating={non_activating} "
                f"audio_non_blocking={audio_non_blocking} no_fullwidth_glass={no_fullwidth_glass} "
                f"gpu_callout_ok={gpu_callout_ok} calayer_keys_ok={calayer_keys_ok} "
                f"gesture_overlay_ok={gesture_overlay_ok} topbar_cache_ok={topbar_cache_ok}"
            ),
        },
        "L1_Gestures_Wiring": {
            "pass": bool("chordSlideTargetID" in mt_src and "didBulkSwipeDelete" in mt_src),
            "note": "chordSlideTargetID + didBulkSwipeDelete wired in OPDMultiTouchKeyView.swift",
        },
        "L1_Packaging_No_Leaked_Dylibs": {
            "pass": bool(bins_exist and not leaked_deps),
            "note": "OPDTouchControl + self-contained OPDInputMethod (0 leaked Homebrew deps)"
            if (bins_exist and not leaked_deps)
            else f"bins_exist={bins_exist} leaked_deps={leaked_deps}",
        },
        "L1_Offscreen_PNGs": {
            "pass": bool(pngs_ok),
            "note": f"{len(pngs)} offscreen PNGs rendered under {OUT_VERIFY}",
        },
    }

    import argparse
    ap = argparse.ArgumentParser(description="OPD2515 Virtual Keyboard Offline L1 Verification Suite")
    ap.add_argument("--l1-only", action="store_true", help="Kept for CLI compatibility (always L1-only)")
    ap.add_argument("--l3-report", default="", help="Deprecated; run scripts/verify_kbd_hi_rime_l3.py for L3 UAT")
    ap.add_argument("--strict-rime", action="store_true", help="Fail instead of skipping when librime headers are absent")
    args = ap.parse_args()

    skipped_count = sum(1 for c in checks.values() if c.get("skipped"))
    all_pass = all(c["pass"] and (not args.strict_rime or not c.get("skipped")) for c in checks.values())
    report = {
        "suite": "L1_offline_host_only",
        "all_pass": all_pass,
        "skipped_count": skipped_count,
        "checks": checks,
        "pngs": sorted(str(p) for p in pngs),
    }
    (OUT_VERIFY / "l1-report.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")

    print("\n=== OPD2515 Virtual Keyboard Offline L1 Suite (PASS / SKIP / FAIL) ===")
    for k, c in checks.items():
        if c.get("skipped"):
            flag = "FAIL" if args.strict_rime else "SKIP"
        else:
            flag = "PASS" if c["pass"] else "FAIL"
        first_line = c["note"].splitlines()[0] if c["note"] else ""
        print(f"  [{flag:^4}] {k:<32} {first_line}")
    overall = "PASS" if all_pass else "FAIL"
    if all_pass and skipped_count:
        overall = f"PASS ({skipped_count} skipped)"
    print(f"\n  OVERALL L1: {overall}")
    print("  NOTE: L3 real-device UAT (U1-U16) must be run via `scripts/verify_kbd_hi_rime_l3.py`.\n")

    if not all_pass:
        print("RAW DIAGNOSTICS:")
        if not eng_ok: print("--- ENGINE ---\n" + eng_out)
        if not ui_ok: print("--- UI ---\n" + ui_out)
        if not rime_ok: print("--- RIME ---\n" + rime_out)
        if leaked_deps: print(f"--- LEAKED DYLIBS ---\n{leaked_deps}")
        sys.exit(1)


if __name__ == "__main__":
    main()
