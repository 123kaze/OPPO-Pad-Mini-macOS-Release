---
name: opd2515-pad-gui
description: >-
  Host-side autonomous macOS GUI operation and reusable E2E UI test foundation for
  OPPO Pad Mini (OPD2515) via `scripts/pad_ui.py` (CLI + importable `PadUI` API).
  Covers opening apps/URLs, kernel HID keyboard/touch input (rotation-aware),
  UTF-8 clipboard paste & `copy-all`, auto-upright `fb snap` PNG screenshots (read
  directly by the multimodal LLM, no OCR), `fb hash` frame-change polling, failure
  evidence bundles, and strict UI acceptance boundaries. Activate when interacting
  with macOS apps/windows on OPD2515 or validating macOS UI/S3 PRs.
---

# OPD2515 Autonomous macOS GUI Operation & Test Foundation (`pad_ui.py`)

This skill standardizes how contributors and agents operate and test the running macOS desktop on OPPO Pad Mini (OPD2515) from the Mac host using `scripts/pad_ui.py` (zero third-party Python dependencies).

Underlying infrastructure reused automatically:
- `scripts/device_lease.py` — cross-worktree FIFO lease (`shared-ro` for read-only SSH, `exclusive-ui` for serial/input/screenshot; never bypass unless explicitly debugging).
- `scripts/ui_harness.py` — USB-C ECM `en1` IPv6 link-local auto-discovery + persistent SSH ControlMaster (override via `--host` or `OPD2515_SSH_HOST`).
- `scripts/usb_console.py` — CDC-ACM serial (`/dev/cu.usbmodemOPD25151`), automatically draining the historical boot ring buffer on open.
- `scripts/fb_snap_decode.py` — `fb snap` RLE16 → RGB888 PNG decoding + host `sips -r <rot>` upright rotation (matching `Opd2515TouchGesture.h`).
- **No OCR:** inspect saved upright PNGs directly using multimodal image viewing rather than OCR.

---

## 1. Autonomy Boundaries & Non-Destructive Rules

### Do it yourself (do NOT ask the user)
Any GUI or diagnostic step that can be executed remotely via `pad_ui.py` / SSH / serial:
- Checking readiness (`status`, `frontmost`, `fb-hash`).
- Opening apps, System Settings URLs (`x-apple.systempreferences:...`), or web/browser pages (`open`, `key cmd+t`).
- Typing ASCII (`type`, `enter`), sending shortcuts (`key`), pasting CJK/long/multiline text (`paste`).
- Tapping, dragging, scrolling in **upright** coordinates (`tap`, `drag`, `scroll`).
- Capturing upright PNG screenshots and waiting for UI changes (`shot`, `wait-app`, `wait-frame-change`).
- Reading back visible logs/text (`copy-all`, `clip get`) and packaging failure evidence (`evidence`).

### Ask the user ONLY when
- A **physical external action** is required (scanning a QR code with a phone, plugging/unplugging USB-C cable, holding Power + VolUp after a hard lockup).
- **Sensitive credentials, biometrics, or destructive confirmation** are required (user password, account login/2FA, Passkey approval, disk flashing/partitioning).

### Window, Hardware & Acceptance Safety
- **Act vs. Assert strict separation (mandatory for UI PRs):** internal debug/probe hooks may ONLY be used for read-only assertions (`Assert`). All test actions (`Act`) must go through real physical/system entry points (`pad_ui.py` HID touch/key, real app launch, real menu/button clicks). Never declare a UI PR passing via serial/IPC backdoor actions.
- **No subjective `0–10` self-scores:** report `PASS / FAIL / BLOCKED` per scenario backed by concrete evidence.
- **Multi-host coverage for input/UI PRs:** cover at least **3 distinct UI hosts** (e.g., `TextEdit` + `Safari` + `Terminal`/`System Settings`) plus protected inputs (`Secure Event Input` / lockscreen) where applicable.
- **Do not close or overwrite the user's active window/dialog.** Prefer `pad_ui.py key cmd+t` or `pad_ui.py open ...`.
- **Restore clipboard** when running temporary clipboard round-trips.
- **Never change `touch mode` (`docs/LESSONS_LEARNED.md` L-07).** `pad_ui.py` strictly queries `touch mode` read-only and never switches between `touch` / `trackpad` / `mouse`.
- **Hold-short lease discipline:** for multi-step scripts, use a single `with PadUI() as pad:` session so you acquire the lease, open serial, and establish SSH ControlMaster **once**.

---

## 2. Standard Loop: Act → Observe → Assert

Always pair an action with an explicit observation/assertion rather than blind `sleep`:

1. **Check status first:**
   ```bash
   python3 scripts/pad_ui.py status --json
   ```
2. **Act** (key / paste / open / tap / drag / scroll):
   - Prefer `open <url_or_app>` and keyboard shortcuts (`cmd+t`, `cmd+l`, `cmd+w`, `esc`, `enter`) over blind coordinate clicks.
   - Use `paste` (not `type`) for Chinese/Unicode, quotes, newlines, or long strings (passes UTF-8 via SSH `pbcopy` + `Cmd+V`).
   - Prefer `--norm` coordinates estimated from the upright `shot` PNG over hardcoded pixel offsets.
3. **Observe & Wait:**
   - Fast UI change check: `wait-frame-change` (uses kernel `fb hash`, much faster than repeated PNG snapshots).
   - App switch check: `wait-app "Safari"`.
   - Visual inspection: `shot out/screen.png` (default `scale=2`, upright PNG) and inspect the image directly (crop target regions for icon/layout/contrast checks and describe literally what is rendered).
   - Text extraction from focused view: `copy-all --wait 0.3`.
4. **Assert & Capture Evidence on Failure:**
   - Check `frontmost`, `copy-all` text, or inspect the saved PNG directly.
   - On failure, run `evidence <dir>` to capture `screen.png`, `frontmost.json`, `agent_snap.json` (daemon PIDs + `.ips` count), and `meta.json`.

---

## 3. Common CLI Recipes

```bash
# 1. Inspect serial, en1 SSH, device_lease, rotation (0/90/180/270), touch mode
python3 scripts/pad_ui.py status
python3 scripts/pad_ui.py status --json

# 2. Wake display & capture upright PNG screenshot
python3 scripts/pad_ui.py wake
python3 scripts/pad_ui.py shot out/screen.png                  # default scale=2 (1260x840, crisp)
python3 scripts/pad_ui.py shot out/fast.png --scale 4          # faster preview (630x420)
python3 scripts/pad_ui.py shot out/raw.png --raw --scale 4     # keep native portrait framebuffer

# 3. Inspect frontmost app & read/write clipboard
python3 scripts/pad_ui.py frontmost --json
python3 scripts/pad_ui.py clip get
printf '你好世界\n第二行' | python3 scripts/pad_ui.py paste -

# 4. Rotation-aware touch, multi-touch & gesture primitives (always upright, top-left origin)
python3 scripts/pad_ui.py tap 0.5 0.85 --norm                  # single tap (normalized 0..1)
python3 scripts/pad_ui.py tap 1260 840                         # single tap (pixels; 2520x1680 when rotated 90/270)
python3 scripts/pad_ui.py move 0.5 0.5 --norm                  # hover pointer
python3 scripts/pad_ui.py dblclick 0.5 0.5 --norm              # double-click
python3 scripts/pad_ui.py rclick 0.5 0.5 --norm                # right-click
python3 scripts/pad_ui.py hold 0.5 0.5 --ms 600 --norm         # long-press
python3 scripts/pad_ui.py drag 0.5 0.8 0.5 0.3 --ms 300 --norm # 1-finger drag
python3 scripts/pad_ui.py drag2 0.5 0.8 0.5 0.3 --ms 300 --norm # 2-finger synchronous drag (direct digitizer HID)
python3 scripts/pad_ui.py pinch 0.5 0.5 0.08 0.28 --ms 320 --norm # 2-finger pinch/zoom
python3 scripts/pad_ui.py swipe up --fingers 2 --distance 0.4 --ms 220 # 1..5-finger directional swipe
python3 scripts/pad_ui.py swipe left --fingers 3 --route gest --ms 260 # 3-finger swipe via gesture recognizer
python3 scripts/pad_ui.py rotate 0.5 0.5 0.2 0 90 --ms 360 --norm      # 2-finger circular rotation
python3 scripts/pad_ui.py multi-drag hid 0.2,0.5:0.2,0.5 0.6,0.8:0.6,0.2 --ms 300 --norm
python3 scripts/pad_ui.py frame hid 0:0.3,0.5 1:0.7,0.5 --norm
python3 scripts/pad_ui.py release --route hid
python3 scripts/pad_ui.py scroll 0.5 0.5 -5 --steps 10 --norm
python3 scripts/pad_ui.py sim 3f_up                            # move_tap/rclick/scroll/3f_up/drag
python3 scripts/pad_ui.py kbd-toggle                           # toggle virtual keyboard
python3 scripts/pad_ui.py cons vol+                            # vol+/vol-/mute/br+/br-/play_pause/pwr
python3 scripts/pad_ui.py raw-key 08 2c                        # raw HID modifier + usage hex (e.g. Cmd+Space)

# 5. Touch & keyboard telemetry + declarative JSON action sequence (single lease/serial session)
python3 scripts/pad_ui.py touch-perf --json
python3 scripts/pad_ui.py kbd-status --json
python3 scripts/pad_ui.py run - --json <<'EOF'
[
  {"op": "touch_perf"},
  {"op": "swipe", "direction": "up", "fingers": 2, "distance": 0.4, "ms": 220},
  {"op": "sleep", "ms": 250},
  {"op": "pinch", "cx": 0.5, "cy": 0.5, "r1": 0.1, "r2": 0.25, "ms": 280, "norm": true},
  {"op": "shot", "out": "out/after-gesture.png", "scale": 2}
]
EOF

# 6. Passthrough SSH, evidence bundle & overrides
python3 scripts/pad_ui.py ssh uname -a
python3 scripts/pad_ui.py evidence out/fail-case --name ui-timeout --error "expected view not shown"
python3 scripts/pad_ui.py --host macos@<pad-ip> frontmost
python3 scripts/pad_ui.py --lease-wait 60 --lease-try status
```

### Exit Codes
| Code | Meaning |
|---:|---|
| `0` | Success |
| `1` | Runtime / remote command failure |
| `2` | Invalid CLI usage / argument / lease strength error |
| `3` | Connection error (serial missing or SSH unreachable) |
| `4` | Assertion / wait / serial timeout |
| `75` | `device_lease` busy (`EX_TEMPFAIL`) |

---

## 4. Coordinate & Rotation Contract

Native panel coordinates are `1680 × 2520` portrait (`0..1679`, `0..2519`).
`pad_ui.py` matches `opd2515_touch::logicalToPhysPx` / `physToLogicalPx` (`board/opd2515/package/Opd2515TouchGesture.h`):

| Rotation | `sips -r` | Upright Size | `logical (lx, ly) → sensor (px, py)` |
|---:|---:|---|---|
| `0°` | `0` | `1680 × 2520` | `(lx, ly)` |
| `90°` | `90` | `2520 × 1680` | `(ly, 2519 - lx)` |
| `180°` | `180` | `1680 × 2520` | `(1679 - lx, 2519 - ly)` |
| `270°` | `270` | `2520 × 1680` | `(1679 - ly, lx)` |

Use normalized `[0, 1]` coordinates with top-left origin (`--norm`) when reading upright PNG screenshots so taps stay resolution- and scale-independent.

> **Multi-touch & gesture routing note:** `drag2`, `pinch`, and `hold` emit direct 5-contact digitizer HID frames (`sendTouchFrame`), bypassing the kernel gesture recognizer. For arbitrary **1–5 finger** trajectories, use `frame`, `multi-drag`, `rotate`, or `swipe --fingers 3..5` with explicit `route=hid` or `route=gest` (production `dispatchTouchFrameInternal()` recognizer); every underlying `usbcon` line stays `<= 78` bytes (safely inside `cmdline[128]`). `sim 4f_toggle` requires `--allow-mode-change` (L-07 guard) and must be reverted afterwards if used.

---

## 5. Reusable E2E `scripts/verify_*.py` Template

Use `PadUI` as a single context manager so the script holds **one** `device_lease`, reuses **one** serial fd and **one** SSH ControlMaster, and captures automatic evidence on failure:

```python
#!/usr/bin/env python3
"""E2E macOS GUI regression test for <feature> (built on PadUI)."""
from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

from pad_ui import EXIT_OK, PadUI, PadUIError  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--tag", default="run")
    ap.add_argument("--lease-wait", type=float, default=120.0)
    args = ap.parse_args()

    out_dir = ROOT / "out" / f"verify-feature-{args.tag}"
    out_dir.mkdir(parents=True, exist_ok=True)

    with PadUI(lease_owner=f"verify-feature:{args.tag}", lease_wait=args.lease_wait) as pad:
        touch_mode_before = pad.get_touch_mode()
        snap_before = pad.agent_snap()

        try:
            before_hash = pad.fb_hash()["hash"]
            pad.open_target("x-apple.systempreferences:com.apple.BluetoothSettings")
            pad.wait_app("System Settings", timeout=10.0)
            pad.wait_frame_change(timeout=10.0, baseline_hash=before_hash)
            pad.shot(out_dir / "pass.png", scale=2)
        except Exception as exc:
            pad.capture_evidence(out_dir / "failure", name="verify-feature", error=str(exc))
            print(f"FAIL: {exc} (evidence -> {out_dir / 'failure'})", file=sys.stderr)
            return exc.exit_code if isinstance(exc, PadUIError) else 1

        snap_after = pad.agent_snap()
        touch_mode_after = pad.get_touch_mode()

        pid_drift = {
            k: (v, snap_after.get("pids", {}).get(k))
            for k, v in snap_before.get("pids", {}).items()
            if v and snap_after.get("pids", {}).get(k) != v
        }
        new_ips = max(0, int(snap_after.get("ips_count", 0)) - int(snap_before.get("ips_count", 0)))

        report = {
            "ok": not pid_drift and new_ips == 0 and touch_mode_before == touch_mode_after,
            "screenshot": str((out_dir / "pass.png").resolve()),
            "touch_mode": [touch_mode_before, touch_mode_after],
            "pid_drift": pid_drift,
            "new_ips": new_ips,
        }
        (out_dir / "report.json").write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n")
        print(json.dumps(report, ensure_ascii=False))
        return EXIT_OK if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
```

### S3 / macOS UI Acceptance Checklist
When declaring an S3 / macOS UI PR validated on hardware:
1. **Visual proof:** retain at least one upright `screen.png` under gitignored `out/` (inspect directly; never commit `out/`).
2. **3-way consistency:** assert UI state (`frontmost` / upright screenshot / `copy-all`) == CLI ground truth (`pad.ssh_exec(...)`) == kernel driver state (`pad.serial_exec(...)`).
3. **Stability invariants:** assert `pid_drift == {}`, `new_ips == 0` via `pad.agent_snap()`, and `smmu_err=0` via `pad.serial_exec("sys snap", r"smmu_err=")`.
4. **Clean handoff:** leave `touch_mode` unchanged (L-07), restore any temporary clipboard/app state, and close only temporary tabs/windows opened by the test itself.
5. **Parallel worktree safety:** keep all artifacts under `out/<tag>/` and pass a descriptive `lease_owner`.
