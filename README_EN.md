# OPPO Pad Mini (OPD2515) · Native macOS 27.3 Pocket Productivity Release

<div align="center">

[简体中文](README.md) | **English**

### **"The ultimate machine Apple refused to build for a decade — we built it ourselves."**

**iPadOS-grade touch ergonomics, fused straight into full desktop native macOS 27.3**  
**Running bare-metal on an 8.8-inch · 2.5K (1680×2520) · 144Hz OLED · 5.39mm flagship mini tablet.**

<table>
  <tr>
    <td align="center" width="57%">
      <img src="assets/screenshots/hero-handheld-landscape.png" alt="Landscape Handheld Productivity Mode (2.99mm bezel, Snapdragon 8 Gen 5, native macOS 27.3 live capture)" width="100%" /><br/>
      <b>Landscape Productivity Mode (90° · 2520×1680 · 144Hz OLED)</b><br/>
      <sub>Lossless real-device PNG inlay · <a href="assets/screenshots/01-hero-about-this-mac.png">Raw capture</a></sub>
    </td>
    <td align="center" width="43%">
      <img src="assets/screenshots/hero-handheld-portrait.png" alt="Portrait Handheld Mode (Safari + Liquid Glass virtual keyboard live capture)" width="100%" /><br/>
      <b>Portrait Handheld Mode (0° · 1680×2520 · No Peripherals)</b><br/>
      <sub>Lossless real-device PNG inlay · <a href="assets/screenshots/08b-portrait-productivity-keyboard.png">Raw capture</a></sub>
    </td>
  </tr>
</table>

<p>
  <img src="assets/screenshots/auto-rotate-demo.gif" alt="iPadOS-style 4-way IMU auto-rotation and Portrait Liquid Glass keyboard demo" width="680" /><br/>
  <sub><b>Live 6-Axis IMU Auto-Rotation Demo</b> (Real device framebuffers: Landscape 90° ↔ Portrait 0° zero-copy hardware scanout + Portrait Liquid Glass virtual keyboard)</sub>
</p>

> **Not remote desktop, VNC, or an emulator.**  
> This is **native ARM64e macOS 27.3 (Golden Gate `26C5035r`)** running bare-metal on **Qualcomm Snapdragon 8 Gen 5 (SM8845P / 8-core Oryon) + Adreno 829 Metal GPU + 306 GiB UFS 4.0** — featuring **60/90/120/144Hz OLED with native brightness slider**, **native AirDrop**, **AV1 10-bit hardware decode**, **SuperVOOC 67W + 3rd-party USB-PD PPS fast charging**, **OPPO Pencil 3**, a full **iPadOS-style Liquid Glass touch/keyboard/auto-rotate/lockscreen suite**, and **untethered lossless Android ↔ macOS dual-boot**.

[Latest (v0.3.2)](#recent-releases) · [AI One-Sentence Boot](#ai-agent-one-sentence-auto-boot) · [Unlock & Root](docs/UNLOCK_AND_ROOT_GUIDE.md) · [First-Time Setup (0→1)](docs/FIRST_TIME_INSTALL.md) · [Safe Upgrade (→v0.3.2)](docs/UPGRADE_GUIDE.md) · [Daily Boot](docs/BOOT_GUIDE.md) · [Dual-Boot](docs/DUALBOOT_GUIDE.md) · [Build from Source](docs/BUILD_FROM_SOURCE.md) · [Risk Warning](#risk-warning-and-disclaimer) · [SHA-256](releases/SHA256SUMS.txt)

</div>

---

## Recent Releases

Full changelogs and binaries are on [GitHub Releases](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases); upgrading from any older build preserves all data ([docs/UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md)):

- **`v0.3.2` (Latest)**:
  - **Stock-Aligned USB-C OTG Controls & Onboarding**: Cold boot keeps OTG OFF (zero boot-time writes; computer links stay in serial/`en1` device mode), while `OPDTouchControl` adds one-tap **USB-C OTG** controls in the menu bar popover, Power & System settings, and onboarding (USB 2.0 stable mode + guarded 5V boost, unlimited active peripheral runtime, 10-min idle auto-off, optional login auto-restore & experimental USB 3.x).
  - **Untethered Dual-Boot & 12+256 GB UX Overhaul (Issue #5)**: Added `[ui] scale = 4` to `unixnu.toml.template` so all 4 portrait boot menu entries fit cleanly on one screen; added **`0x3e` 0-button one-shot switch back to Android** (`OPDTouchControl`, serial `reboot android`, and `kern.opd2515_reboot_gbl=2`, preserving saved BDS default when paired with updated `BDS.efi`); added **Dual-Slot Boot Guard** backed by PMK8550 `sdam@7100@0xb8` (auto-fallback from `macos-next` to `macos-stable` after 2 consecutive pre-`WindowServer` failures, plus `--set-ui-scale 4` & `--enable-boot-guard` in `prepare_esp_upgrade.py`); updated install/upgrade/dual-boot guides with first-class **12+256 GB** support alongside 512 GB and aligned `docs/FAQ_AND_RECOVERY.md` to current hardware truth.
- **`v0.3.1`**:
  - **Virtual Trackpad Jitter & Hover Drift Eliminated**: Replaced GT9966 HBP hard-threshold centroid jumps with continuous 5×5 soft-floor weighting, tuned 1-Euro rest cutoff (`alpha_d=0.25`, `minAlpha=72/256`), and added a pure-integer Q8 2D speed-adaptive sliding-anchor stabilizer — live E3 A/B confirmed `-100%` 1-finger/3-finger hover drift with zero fast-swipe lag.
  - **OPD Suite First-Run Onboarding & Unified Liquid Glass Icons**: Added an Apple Setup Assistant-style Liquid Glass onboarding flow (cursive `hello / 你好` stroke animation, 7-screen portrait/landscape borderless layout, real suite icon medallions, and Settings replay entry), plus unified macOS HIG Liquid Glass `AppIcon.icns` across `OPDTouchControl`, `OPDMark`, `OPDPenBridge`, and `OPDInputMethod`.
  - **`OPDTouchControl` Tab-Switch Smoothness & Keyboard Ergonomics**: Refactored the main window to native AppKit `NSSplitViewController` + static `NSToolbar`, eliminated the `OPDFocusMonitor` background-thread in-process AX self-PID race (`_MovableLock` deadlock & `SIGSEGV`, 95 rapid taps with 0 hangs/crashes), and removed docked virtual keyboard active-window resize/lift avoidance.
- **`v0.3.0`**:
  - **Apple ID / iCloud / Mac App Store Sign-In & Per-Device Hardware Identity** (#16 + `DarwinBoot#1`): `DarwinBoot.efi` derives & persists unique per-tablet ECID / Serial / MLB / `ROM` / `mac-address-wifi0` (`EFI\UniXNU\IDENTITY.BIN`), paired with kernel built-in 16-daemon `vmm-hide` (`PE_builtin_boot_args`), `appstoreagent` cross-container fixup, `en0` `IOPrimaryInterface`, and per-device Bluetooth MAC.
  - **Full-Stack Performance & Efficiency Leap (Waves 1–4B)**: Mesa `ir3` loop `fmad` fusion fix (**7× FP32 / 12× FP16** GPU compute), `AdrenoMetal` 4-slot concurrent `MTLCodeGen` pool & Apple-sandbox-native shader cache, **4.5 MiB CPUSS + GPU/HTW LLCC v6 activation**, **ARM64 AMP Edge scheduler** (Prime 3.80 GHz vs Perf 3.32 GHz), physical NTC shell-temp two-stage thermal profiles, decoupled CPU/DDR auto-scaling with UFS 4.0 Gear 5 DDR QoS data-integrity guard, Wi-Fi STA PS, and lazy keyboard audio teardown.
  - **Remote Desktop & HW Video Encoding Fixes** (#15 + `AdrenoMetal#1`): `4 MiB` `VtParavirt` queue with deadlock-free backpressure, Iris 4 encoder bitrate/GOP/FPS/ForceKeyframe controls, and `MTLViewport` `[0, 1]` depth clamping (fixing NetEase UU Remote black screens & `-12894` IDR drops); plus `tools/tablet/OPDMark` unattended full-stack benchmark app.
- **`v0.2.5`**: Native macOS Control Center / System Settings OLED brightness slider (#8); true panel sleep (`0x28/0x10` + 5-lane DSI ULPS) + lock-screen pacing with responsive zero-flash power-key wake (#9); 3rd-party **USB-PD PPS dual-CP direct charging + Fixed 9V/12V fallback** (#14).
- **`v0.2.4`**: **120 Hz thermal & graphics overhaul** (AGX RT-NC zero `dc civac`, 0.3 ms GMU IFPC, touch SPI smart sleep, `AdrenoMetal` `IOSurface` cache & Display P3 LaunchDaemon); Wi-Fi upgrades (WPSS self-recovery #10, WPA3 SAE H2E #7, CoreLocation positioning #13, RX Block Ack REO & HE80 #12); **ROSV shared space + `/Library/Apple` auto-migration** (#4, enabling `xcode-select --install` / `.pkg`); `512 KiB klog` black-box recorder & `scripts/collect_logs.py`; USB-C Host/OTG 5V & PSCI CL5 sleep foundations (default OFF).
- **`v0.2.0` – `v0.2.3`**: **SuperVOOC v5 fast charging** (up to 67W) & 80% battery limit; **OPPO Pencil 3** (active stylus HID + magnetic wireless charging + Dynamic Island HUD); self-contained **Rime `rime-ice` Chinese IME** (`OPDInputMethod.app`); `OPDTouchControl` v3.0 (iPadOS 27 virtual keyboard / 6 ControlWidgets / 13-subsystem Hardware Monitor); `DarwinBoot.efi` pure-UFS cold-boot UEFI USB init.

---

## AI Agent One-Sentence Auto-Boot

This repo includes a safety-first runbook for AI agents in **[AGENTS.md](AGENTS.md)** (read-only preflight first, hard bans on flashing critical partitions or `EF00` misuse, automatic SHA-256/model checks). Open this folder in **Claude Code / Codex / Cursor / Antigravity / T3 Code** and paste any prompt below:

- **1. Brand-New First-Time Install (0→1: Build 16.4 GiB Root + Extract Firmware + First `--init-data` Boot)**:
  > Strictly follow `AGENTS.md` and `docs/FIRST_TIME_INSTALL.md`. First run `scripts/check_prereqs.sh` to audit what my OPPO Pad Mini (`OPD2515`) still needs, then guide me through `scripts/build_shngroot.py` and `scripts/extract_vendor_fw.sh` (backing up and asking for my explicit confirmation before any disk write), finish the one-time `--init-data` boot, and deploy firmware and companion apps.

- **2. Daily Zero-Write RAM-Only Boot**:
  > Strictly follow `AGENTS.md`. Run `scripts/check_prereqs.sh` to verify my host, partitions, and GBL (`product=canoe`), then run `scripts/boot_macos.sh` to RAM-boot native macOS 27.3 with zero disk writes.

- **3. Deploy Untethered Lossless Dual-Boot**:
  > Strictly follow `AGENTS.md` and `docs/DUALBOOT_GUIDE.md`. Run the read-only check and full offline GPT/`efisp` backup, show me the exact partition plan and 1-minute rollback procedure for my confirmation, then deploy the `0700` FAT32 dual-boot setup.

- **4. Safely Upgrade `v0.1.0`–`v0.3.1` → `v0.3.2` (Keeps All Personal Data, 512 GB & 256 GB)**:
  > Strictly follow `AGENTS.md` and `docs/UPGRADE_GUIDE.md`, and NEVER pass `--init-data`. Verify/decompress `v0.3.2` and run a RAM-only canary boot; if I have `p17 unixnu_esp`, back it up and use `scripts/prepare_esp_upgrade.py --existing-toml ... --set-ui-scale 4 --enable-boot-guard` to stage the `next` slot (optionally also update `UniXNU.efi` to enable Dual-Slot Boot Guard auto-fallback; when upgrading from `v0.2.5` or earlier, **make sure to update BOTH `EFI/UniXNU/Drivers/DarwinBoot.efi` and `unixnu.toml` boot args**, leaving `stable` untouched), asking my confirmation before writing or promoting; then update companion apps (`OPDTouchControl.app`, optional `OPDPenBridge-kit`, `opd-colorspace`, and `OPDInputMethod.app`).

- **5. One-Command Redacted Diagnostics for Troubleshooting (100% Read-Only)**:
  > Strictly follow `AGENTS.md` (read-only only, never write disks). Run `python3 scripts/collect_logs.py` to auto-detect the tablet mode and capture `opd2515-diag-*.zip` (or inspect the desktop bundle I share: `SUMMARY.md`, `hardware.json`, `sysctls.txt`, `klog-current.log`) and tell me the most likely root cause and safest next step.

---

## Highlights

1. **Pure-Touch & Stylus Pocket macOS (No External Keyboard/Mouse Needed)**: Native 5-point direct touch + unlocked macOS Trackpad Settings (all 11 multi-touch gestures, 4-finger double-tap hot-switch); Liquid Glass virtual keyboard (6KRO / Floating Mini / Portrait / Terminal shortcut bar / long-press 2D cursor trackpad) + Rime Chinese IME + **OPPO Pencil 3 active stylus & magnetic wireless charging** + large-button PIN/3×3 pattern lockscreen + 4-way IMU zero-copy auto-rotation.
2. **8.8" 2.5K 144Hz OLED + True Panel Sleep**: Live `60/90/120/144 Hz` switching, native Control Center OLED brightness slider, persistent Display P3 + True Tone + HBM, and 5-lane DSI PHY v7.2 ULPS true panel sleep (`539 mW` screen-off) with zero-flash power-key wake.
3. **Full Flagship Silicon & Apple Ecosystem**: Snapdragon 8 Gen 5 (8-core Oryon + ARMv8 crypto ISA), Adreno 829 Metal (locked 120 Hz with deep thermal optimizations), Iris 4 HW decode/encode incl. AV1 10-bit at `480–630 fps`, UFS 4.0 (`73,648 IOPS` / `1,079 MB/s`, 306 GiB persistent Data + ROSV Xcode CLT support), WCN7750 Wi-Fi (WPA3 H2E / HE80 / CoreLocation / WPSS self-recovery) + **native AirDrop** + native Bluetooth + **SuperVOOC 67W & 3rd-party USB-PD PPS fast charging**.
4. **Zero-Write RAM Boot + Untethered Lossless Dual-Boot**: Try risk-free via `fastboot boot`, or deploy an independent `512 MiB` dual-slot ESP on LUN0 to switch between macOS 27.3 and stock Android anywhere by holding **Volume Up**.

---

## Real-Device Screenshot Gallery (100% Live Framebuffer Captures)

> All **21 screenshots** below were captured directly from the live OPPO Pad Mini BOE 2.5K 144Hz OLED framebuffer — zero mockups, zero editing.

### 1. Native System Identity & Flagship Compute (Snapdragon 8 Gen 5 · 8-Core Oryon · 10.31 GB LPDDR5X)

| Native About This Mac & Clean Desktop | System Settings · General → About (`OPPO Pad Mini 8.8-inch, 2026` & `PROLED XDR`) |
| :---: | :---: |
| ![About This Mac](assets/screenshots/01-hero-about-this-mac.png) | ![General About](assets/screenshots/01b-general-about-proled-xdr.png) |
| **OPPO Pad Mini · Qualcomm Snapdragon 8 Gen 5 · 10.31 GB · macOS Golden Gate 27.3** | Recognizes `OPPO Pad Mini (8.8-inch, 2026)` and `Built-in PROLED XDR Display (2520 × 1680)` |

| System Information · Full Hardware Identity | Live Hardware Telemetry Terminal (Adreno 829 / ARMv8 Crypto / Iris 4 / UFS 4.0 / `smmu_err=0`) |
| :---: | :---: |
| ![System Information](assets/screenshots/03-system-info-hardware.png) | ![Hardware Telemetry Dashboard](assets/screenshots/13-hardware-telemetry-dashboard.png) |
| Reports `OPD2515_16.0.8.310(CN01)` firmware and `DarwinBoot-OPD2515` OS loader | Verifies 8-core Oryon crypto ISA, Adreno 829 Metal, 144Hz modes, Iris 4, and `smmu_err=0` |

---

### 2. BOE 8.8" 2.5K 144Hz OLED Retina Display + Native macOS 27.3 Control Center

| System Settings · Native `144 / 120 / 90 / 60 Hertz` + Retina HiDPI | Native macOS 27.3 Liquid Glass Control Center (Full Hardware Sync) |
| :---: | :---: |
| ![144Hz OLED Display Settings](assets/screenshots/02-display-144hz-oled-hidpi.png) | ![Native macOS Control Center](assets/screenshots/09-macos-control-center-live.png) |
| **`OPPO Pad Mini 8.8 Retina` · `2520×1680` · True Tone · Native 144Hz selector** | Live Wi-Fi, Bluetooth, AirDrop Everyone, BOE OLED brightness slider, and dual-speaker volume |

---

### 3. iPadOS Soul on macOS: Liquid Glass Multi-Touch Virtual Keyboard (Landscape Docked / Floating Mini / Portrait)

| Landscape Docked Liquid Glass Keyboard + Safari / Terminal Multitasking | Floating Dark Mini Virtual Keyboard (Terminal Shortcut Bar `^C/^D/^L/^R/Home/End`) |
| :---: | :---: |
| ![Docked Virtual Keyboard](assets/screenshots/04-ipados-keyboard-docked.png) | ![Floating Mini Virtual Keyboard](assets/screenshots/05-ipados-keyboard-floating.png) |
| 0ms direct touch, 6KRO, Key Flicks, and full daily editing shortcut bar | Drag freely anywhere on screen for effortless thumb typing in Terminal & browsers |

| Portrait Handheld Mode · Safari + Full-Width Liquid Glass Keyboard | 4-Way IMU Auto-Rotation Live Demo (Landscape 90° ↔ Portrait 0°) |
| :---: | :---: |
| ![Portrait Virtual Keyboard](assets/screenshots/08b-portrait-productivity-keyboard.png) | ![Auto-Rotation Demo GIF](assets/screenshots/auto-rotate-demo.gif) |
| Automatically adapts full-width touch keyboard in vertical portrait orientation | Zero-copy hardware scanout rotation keeping touch, volume keys & keyboard in sync |

---

### 4. Goodix GT9966 Native 5-Point Touch + Unlocked Trackpad Settings + Liquid Glass Control Center

| Unlocked Native System Settings → Trackpad (11 Multi-Touch Gestures) | 1:1 Translucent Liquid Glass Control Center (`OPDTouchControl.app`) |
| :---: | :---: |
| ![Native Trackpad Settings](assets/screenshots/06-native-trackpad-11-gestures.png) | ![OPDTouchControl Liquid Glass Panel](assets/screenshots/07-opd-liquid-glass-control-center.png) |
| Full MacBook Trackpad gesture suite unlocked natively; 4-finger double-tap toggles Touch ↔ Trackpad | Borderless floating Liquid Glass controls for touch, keyboard, lockscreen, rotation, and 11 gestures |

---

### 5. Custom 8.8" Liquid Glass Lockscreen (PIN + 3×3 Pattern) + 4-Way Auto-Rotate + Dual-Boot Switch

| Custom Liquid Glass Large-Button PIN Lockscreen (Landscape 2-Column) | Custom Liquid Glass 3×3 Gesture Pattern Lockscreen |
| :---: | :---: |
| ![Custom Liquid Glass PIN Lockscreen](assets/screenshots/14a-lockscreen-pin.png) | ![Custom Liquid Glass Pattern Lockscreen](assets/screenshots/14b-lockscreen-pattern.png) |
| Covers cold boot & power-button lock; one-handed alignment + auto Login Keychain unlock | Dedicated 3×3 Liquid Glass pattern grid with one-tap switching between PIN, Pattern, and Password |

| 4-Way Hardware Auto-Rotation (6-Axis IMU + Dynamic Volume Keys + HUD) | `OPDTouchControl` Bottom Dual-Boot Quick-Switch Pills |
| :---: | :---: |
| ![4-Way Auto-Rotation HUD](assets/screenshots/08-auto-rotate-portrait.png) | ![Dual-Boot Controls](assets/screenshots/07b-opd-dualboot-controls.png) |
| Live translucent rotation HUD toast (`0°/90°/180°/270°`) with aligned touch & volume keys | Tap "Reboot / Switch OS" or "GBL Fastboot" directly from the desktop (with confirmation dialog) |

---

### 6. WCN7750 Full-Stack Wi-Fi (38-Ch DFS / 802.11ax / WPA3) + Native AirDrop

| Native System Settings → Wi-Fi (WCN7750 2.4/5 GHz) | Native Finder AirDrop (`OPPO Pad Mini · Everyone`) |
| :---: | :---: |
| ![Wi-Fi Settings](assets/screenshots/10a-wifi-settings.png) | ![Finder AirDrop](assets/screenshots/10b-airdrop-finder.png) |
| 802.11 a/b/g/n/ac/ax, all 38 channels incl. 16 DFS channels, WPA3-SAE/PMF | Live bidirectional `awdl0` transfers with Macs/iPhones (105 MiB SHA-256 verified) |

---

### 7. Native Bluetooth (A2DP AAC + HFP 16kHz mSBC Mic) + Dual TFA9866 Speakers + Built-In Mic

| Native System Settings → Sound (Dual Speakers + `OPPO Pad Mini Microphone`) | Native System Settings → Bluetooth (Discoverable as `OPPO Pad Mini`) |
| :---: | :---: |
| ![Sound Settings](assets/screenshots/11a-audio-speakers-mic.png) | ![Bluetooth Settings](assets/screenshots/11b-bluetooth.png) |
| Dual TFA9866 stereo speakers + WCD9378 built-in mic with live input level meter | Native `bluetoothd`: verified TWS A2DP AAC playback + HFP 16kHz mSBC voice recording |

---

### 8. PMIC-GLINK Battery Telemetry (80% Charge Limit) + 306 GiB Persistent UFS 4.0 Storage

| Native System Settings → Battery (24h Charge/Discharge & Screen-On Charts) | Native System Settings → Storage (306 GiB / 328.56 GB Persistent APFS Data) |
| :---: | :---: |
| ![Battery Settings](assets/screenshots/12a-battery.png) | ![Storage Settings](assets/screenshots/12b-storage-ufs4.png) |
| SOCCP PMIC-GLINK telemetry with `OUTPUT_SUSPEND` 80% hysteresis charge limit | UFS 4.0 Legacy SDB `QD=16` + SPI 265 IRQ concurrency (`73,648 IOPS` / `1,079 MB/s`) |

---

## Hardware Compatibility Matrix

| Subsystem | Hardware | Status | Verified Capabilities |
|---|---|:-:|---|
| **CPU & Crypto** | Qualcomm SM8845P (8-core Oryon, up to `3.80 GHz`) | Complete | 8-core SMP, SCMI DVFS, PSCI C4 (+ CL5 sleep foundation, default OFF), ARMv8 `AES/PMULL/SHA1/SHA256`, 49-ch TSENS |
| **Memory** | 12 GB LPDDR5X | Complete | **`10.31 GiB`** usable in macOS, recognized as `LPDDR5X` |
| **GPU** | Qualcomm Adreno 829 (`gen80900`) | Complete | Native Metal desktop, `NativeAdrenoMetal` (500 ms `IOSurface` cache + inline encode + 231-entry shared shader cache), AGX RT-NC zero `dc civac`, 0.3 ms GMU IFPC, cool locked **120 Hz** |
| **Display & Brightness** | BOE XN254 8.8" `1680×2520` OLED | Complete | **`60/90/120/144 Hz` live switching**, **native Control Center / System Settings OLED brightness slider (#8)**, persistent Display P3 + True Tone + HBM, 4-way zero-copy rotation, **true panel sleep `0x28/0x10` + 5-lane DSI ULPS (`539 mW`) & zero-flash wake (#9)** |
| **Video Engine** | Qualcomm Iris 4 (`vpu40_1v`) | Complete | H.264 / HEVC / VP9 / **AV1 8&10-bit P010 HW decode (`480–630 fps`)** + H.264/HEVC HW encode + **HDR10 PQ / HLG BT.2020** passthrough |
| **Touch, Stylus & UX** | Goodix GT9966 + OPPO Pencil 3 + `OPDTouchControl` v3 | Complete | 10 MHz SPI smart sleep + 5-point touch + unlocked Trackpad Settings (11 gestures); **OPPO Pencil 3 HID + MT5806 magnetic wireless charging + Dynamic Island HUD**; Liquid Glass keyboard, Rime Chinese IME, 6 ControlWidgets, PIN/3×3 pattern lockscreen |
| **Wi-Fi & AirDrop** | Qualcomm WCN7750 | Complete | 2.4/5 GHz 38 channels (all DFS), 802.11ax HE80/HE160 + **RX Block Ack REO (#12)**, **WPA3-SAE H2E/PMF (#7)**, **CoreLocation (#13)**, **WPSS self-recovery (#10)** + **native AirDrop (`awdl0`)** |
| **Bluetooth & Audio** | WCN7750 BT + Dual TFA9866 + WCD9378 | Complete | Native `bluetoothd` (A2DP AAC + HFP 16 kHz mSBC call mic), stereo speakers, built-in mic, physical power/dynamic volume keys |
| **Sensor Hub** | ADSP SSC (IMU / ALS / Hall / Mag) | Complete | 4-way auto-rotation + under-display ALS auto-brightness + Hall magnetic cover sleep/wake + magnetometer |
| **Battery, Fast Charge & RTC** | PMIC-GLINK + Dual `SC8547D` + PMK8550 RTC | Complete | **SuperVOOC v5 (up to 67W) + 3rd-party USB-PD PPS dual-CP direct charge / Fixed 9V/12V fallback (#14)** + 80% charge limit + persistent hardware RTC |
| **Storage, OS & Diagnostics** | 512 GB UFS 4.0 (LUN0) | Complete | `QD=16` GIC concurrency (**`73,648 IOPS` / `1,079 MB/s`**), 306 GiB persistent Data, **ROSV shared space + `/Library/Apple` auto-migration (#4, Xcode CLT / `.pkg`)**, untethered dual-boot, `512 KiB klog` black-box & `collect_logs.py` |
| **USB-C Host / OTG** | DWC3 xHCI + UCSI 2.1 + 5V Boost | Opt-in UI | Follows stock ColorOS behavior: zero boot-time writes (default OFF) with a one-tap **USB-C OTG** toggle in **OPPO Pad Control Center** (menu bar popover & Power/System settings; USB 2.0 stable mode + guarded 5V VBUS boost, unlimited active peripheral runtime, 10-min idle auto-off when unplugged, optional login auto-restore & experimental USB 3.x; connecting to a computer automatically stays in serial/`en1` device mode) |
| **Experimental / Roadmap** | PSCI CL5, DP AltMode, Cameras | Evolving | PSCI CL5 sleep foundation shipped (default OFF); DP AltMode video out, full SS3 deep sleep & cameras planned — see [FAQ & Roadmap](docs/FAQ_AND_RECOVERY.md) |

---

## Release Artifacts

All release binaries are covered by SHA-256 verification ([releases/SHA256SUMS.txt](releases/SHA256SUMS.txt)):

| Path | Size | Description |
|---|---:|---|
| [`releases/opd2515-macos-27.3-boot.img.zst`](releases/opd2515-macos-27.3-boot.img.zst) | ~45 MiB | **Full Header v0 RAMDisk boot image (`v0.3.2`, `184 MiB` raw)**: complete driver stack, USB-C OTG runtime toggle, `0x3e` one-shot Android reboot, Boot Guard watchdog & all updates |
| [`releases/efi/UniXNU.efi`](releases/efi/UniXNU.efi) / [`DarwinBoot.efi`](releases/efi/DarwinBoot.efi) / [`unixnu.toml.template`](releases/efi/unixnu.toml.template) | 113K / 60K / 1.7K | Untethered dual-boot EFI kit (`v0.3.2` `UniXNU.efi` adds Dual-Slot Boot Guard auto-fallback; `unixnu.toml.template` sets `[ui] scale = 4`; `DarwinBoot.efi` unchanged from `v0.3.0`) |
| [`releases/companion/OPDTouchControl.app.tar.zst`](releases/companion/OPDTouchControl.app.tar.zst) | 2.7 MiB | **v0.3.2** Native AppKit Liquid Glass Control Center + USB-C OTG toggle + First-Run Onboarding + 6 ControlWidgets + Hardware Monitor + virtual keyboard + `0x3e`/`0x3d` dual-boot switch |
| [`releases/companion/OPDUnlock-kit.tar.zst`](releases/companion/OPDUnlock-kit.tar.zst) | 203 KiB | 8.8" large-button Liquid Glass PIN & 3×3 pattern lockscreen plugin (with `#+=` layer & 1-second recovery script) |
| [`releases/companion/OPDPenBridge-kit.tar.zst`](releases/companion/OPDPenBridge-kit.tar.zst) | 1.3 MiB | **v0.3.1** OPPO Pencil 3 companion kit: new Liquid Glass icon, Dynamic Island HUD, BLE battery/dock state & double-tap bridge |
| [`releases/companion/opd-hw-check.tar.zst`](releases/companion/opd-hw-check.tar.zst) | 7.3 KiB | Zero-dependency hardware health CLI (`opd-hw-check --doctor` / `--json`) |
| `OPDInputMethod.app.tar.zst` (GitHub Release Assets) | 40.4 MiB | **v0.3.1** Self-contained `InputMethodKit` + `librime` + precompiled `rime-ice` Chinese IME (with Liquid Glass icon) |
| [`scripts/check_prereqs.sh`](scripts/check_prereqs.sh) · [`boot_macos.sh`](scripts/boot_macos.sh) | — | 100% read-only prerequisite checker; one-command verify, decompress & RAM-only `fastboot boot` (`--init-data` for first boot) |
| [`scripts/build_shngroot.py`](scripts/build_shngroot.py) · [`extract_vendor_fw.sh`](scripts/extract_vendor_fw.sh) | — | 0→1 setup tools: build & pin-verify `SHNGROOT v2` from Apple `26C5035r` IPSW; extract device VPU/sensor firmware |
| [`scripts/extract_esp_kit.py`](scripts/extract_esp_kit.py) · [`prepare_esp_upgrade.py`](scripts/prepare_esp_upgrade.py) | — | Untethered dual-boot EFI unpacker & host-only zero-write dual-slot ESP upgrade stager |
| [`scripts/collect_logs.py`](scripts/collect_logs.py) · [`usb_console.py`](scripts/usb_console.py) · [`AGENTS.md`](AGENTS.md) | — | One-command multi-transport redacted diagnostics collector, USB-C serial console, and AI agent safety runbook |

---

## Verified Device and Boot Prerequisites

### 1. Exact Hardware Verified (Check Carefully)

| Dimension | Verified Ground Truth | Compatibility Note |
|---|---|---|
| **Device / Model** | **OPPO Pad Mini (`OPD2515` / internal codename `OP6548L1` / `ivy`)** | **Only full-stack hardware-verified model.** Do NOT attempt to boot on other brands or non-SM8845P tablets |
| **SoC Platform** | Qualcomm Snapdragon 8 Gen 5 (`SM8845P` / `alor` / `canoe`, 8-core Oryon) | Relies on `canoe` device tree & SMMU context bank layout |
| **RAM & Storage** | **12 GB LPDDR5X + 512 GB / 256 GB UFS 4.0** | `12+512 GB` uses the built-in `306 GiB` Data seed out of the box; **`12+256 GB` is community-verified `HEALTHY`** with `--seed data-128g.dbr.zst` / `data-96g.dbr.zst` (no kernel rebuild needed; see [FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)); inspect `8 GB / 16 GB` SKUs read-only first |
| **Display Panel** | BOE XN254 8.8" `1680×2520 @ 60–144 Hz` OLED | 144Hz DCS switching, DCI-P3, and DSI PHY v7.2 ULPS are verified on this panel |
| **Baseline Firmware** | `OPD2515_16.0.8.310(CN01)` | **Official downgrade-eligible build via ColorOS Assistant** — our unit downgraded from ColorOS 17 (`17.0.1.201`) to `.310` to deploy GBL, unlock BL, and install permanent KernelSU 3.3.0 LKM root (see [docs/UNLOCK_AND_ROOT_GUIDE.md](docs/UNLOCK_AND_ROOT_GUIDE.md)) |

> **IMPORTANT: The `184 MiB` boot image alone cannot boot macOS!**  
> `opd2515-macos-27.3-boot.img` (`184 MiB`) contains the EFI loaders, XNU kernel, OPD2515 hardware drivers, Turnip Metal plugin, and a blank `306 GiB` sparse Data seed — it does **not** bundle Apple's copyrighted `16.395 GiB` macOS 27.3 OS volume.  
> **For a brand-new OPPO Pad Mini, first complete the 7-step reproducible setup in [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)** (unlock + Root → deploy GBL → create `328 GiB` `p16 unixnu` → build & verify the `16.395 GiB SHNGROOT v2` image from Apple's official `26C5035r` IPSW with `scripts/build_shngroot.py` → extract your own `vpu40_1v.mbn` + `sensors_registry.bin` with `scripts/extract_vendor_fw.sh` → boot ONCE with `bash scripts/boot_macos.sh --init-data` to initialize `306 GiB SHNGDATA`).

### 2. Prerequisites Checklist

| # | Prerequisite | First-Time Setup (0→1) | Daily RAM Boot (`fastboot boot`) | Untethered Dual-Boot (`unixnu_esp`) |
|:-:|---|:-:|:-:|:-:|
| 1 | Host PC has `zstd`, `fastboot`, `python3` (`adb` also needed for setup/dual-boot; `blacktop/tap/ipsw` on macOS for IPSW AEA) | Required | Required | Required |
| 2 | Confirmed **OPPO Pad Mini (`OPD2515` 512 GB / 256 GB)** with **Unlocked Bootloader** & Root (KernelSU/Magisk) | Required | Unlocked only | Required |
| 3 | **GBL Fastboot** deployed (**ONLY GBL Fastboot is supported; stock Android ABL Fastboot is NOT supported**; `fastboot getvar product` must return `canoe`) | Required | Required | Required |
| 4 | LUN0 `p16 unixnu` (`328 GiB` recommended for 512 GB; `150` or `118 GiB` for 256 GB) flashed with the `16.395 GiB` macOS 27.3 (`26C5035r`) `SHNGROOT v2` root image built via `scripts/build_shngroot.py` | Required | Required | Required |
| 5 | Persistent `SHNGDATA` initialized once via `bash scripts/boot_macos.sh --init-data` (add `--seed ./data-128g.dbr.zst` on 256 GB models) | Required (once) | Done | Done |
| 6 | Local `vpu40_1v.mbn` + `sensors_registry.bin` extracted via `scripts/extract_vendor_fw.sh` and copied to `/Users/macos/Library/Firmware/` | Required (VPU/IMU) | Done | Done |
| 7 | Complete offline read-only backup of LUN0 primary/backup GPT and `efisp` | Mandatory | Recommended | Mandatory |

### 3. One-Command Read-Only Prerequisite Check (Zero Writes)

```bash
# 100% read-only audit: host tools + SHA-256 + OPD2515 model + unlock status + GBL(canoe) + partitions
bash scripts/check_prereqs.sh
```

> Or verify manually:
> - **Stock Android (USB Debugging enabled)**:
>   ```bash
>   adb shell getprop ro.product.model          # Must contain OPD2515
>   adb shell getprop ro.boot.flash.locked      # 0 = unlocked
>   adb shell su -c "ls -l /dev/block/by-name/unixnu /mnt/vendor/persist/efisp/BOOTENTRIES"
>   ```
> - **GBL Fastboot (ONLY GBL Fastboot is supported; see steps below)**:
>   ```bash
>   fastboot devices                            # Must list device serial
>   fastboot getvar product                     # MUST return canoe (confirms GBL Fastboot, not stock ABL)
>   ```

### 4. How to Enter GBL Fastboot (Step-by-Step)

> **CRITICAL**: We **ONLY support GBL Fastboot**. **Stock Android ABL Fastboot is NOT supported** (do NOT use `adb reboot bootloader` and do NOT use Power + Volume Down).

1. **Power off or reboot the tablet**: Shut down completely (or select Reboot; if frozen, hold Power for 10 seconds to force power-off).
2. **Hold Volume Up to enter Boot Menu**:
   - From power-off, **press and hold Volume Up (Vol+) first, then press Power** to turn on (on reboot, hold Volume Up the moment the screen goes black/lights up).
   - Keep holding Volume Up until white-on-black text **`Entering Boot Menu`** appears, then **immediately release all buttons** and wait ~3 seconds (safety delay clears buffered key events).
3. **Select `Enter Fastboot` in Boot Menu**:
   - When **`Boot Menu`** appears, use **Volume Up / Down** to highlight **`Enter Fastboot`**, then press **Power** to confirm.
   - When the screen displays **`FASTBOOT MODE`**, connect the tablet to your computer with a data-capable USB-C cable.
4. **Verify GBL Fastboot on Host**:
   - Run `fastboot devices` and `fastboot getvar product` and confirm **`product: canoe`** before booting.

> If your tablet is already running this macOS build: no physical buttons required — open `OPDTouchControl.app` in the menu bar and tap **GBL Fastboot** at the bottom (or run `reboot gbl` over USB-C serial / `sysctl -w kern.opd2515_reboot_gbl=1` over SSH) to reboot straight into **`FASTBOOT MODE`** in ~7 seconds.

---

## Quick Start Workflow

### Stage 0: Brand-New OPPO Pad Mini Setup (One-Time Prerequisite)

If your tablet does not yet have GBL, the `328 GiB` `p16 unixnu` partition, and the `16.395 GiB` macOS 27.3 `SHNGROOT v2` root image, follow the complete 7-step reproducible guide first:  
**[docs/FIRST_TIME_INSTALL.md · Complete 0→1 Reproducible Installation Guide](docs/FIRST_TIME_INSTALL.md)**

### Stage 1: Daily Zero-Write RAM-Only Boot (After Stage 0)

```bash
# 1. Clone this public release repository
git clone https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release.git
cd OPPO-Pad-Mini-macOS-Release

# 2. Follow "How to Enter GBL Fastboot" above until screen shows FASTBOOT MODE and connect USB-C
# 3. Run the 100% read-only prerequisite check (verifies product=canoe & SHA-256)
bash scripts/check_prereqs.sh

# 4a. [FIRST BOOT ONLY on a fresh install] Initialize the 306 GiB persistent SHNGDATA volume:
bash scripts/boot_macos.sh --init-data

# 4b. [ALL NORMAL DAILY BOOTS] Verify, decompress, and RAM-boot macOS 27.3 (preserves all data):
bash scripts/boot_macos.sh
```

> **Default Account Credentials**: Both the initial macOS admin username and password in this image are **`macos`** (Username: `macos`, Password: `macos` — also used for initial SSH and `sudo`; we recommend changing the password in **System Settings → Users & Groups** after your first login).

### Stage 2: Untethered Lossless Dual-Boot (Leave Every Cable Behind)

For exact partition boundaries, the critical **`0700` GPT type rule** (never `EF00`), dual-kernel fallback layout, and the **1-minute lossless rollback procedure**, see:  
**[docs/DUALBOOT_GUIDE.md · Complete Untethered Dual-Boot Guide](docs/DUALBOOT_GUIDE.md)**

---

## Risk Warning and Disclaimer

Please read and understand all risks below before downloading, booting, or modifying partitions. **You proceed entirely at your own risk**:

1. **Bootloader Unlock, Warranty & Security Features**:
   - Unlocking the bootloader wipes device data and may void manufacturer warranty, degrade TEE / Play Integrity / Widevine L1 DRM, or trigger environment checks in banking/enterprise apps.
2. **Hardware Mismatch & Bricking Risk**:
   - This release is **hardware-verified ONLY on OPPO Pad Mini (`OPD2515`, 12 GB / 512 GB)**. Never attempt to boot or flash on unverified hardware.
   - **NEVER** run `fastboot flash`, `erase`, or `format` on `boot_a`, `abl_*`, `xbl_*`, `efisp` (`sde88`), or `persist`. When setting up untethered dual-boot, setting `p17 unixnu_esp` to `EF00` instead of **`0700`** will hijack stock `efisp` — strictly follow the guide.
3. **Data Loss Risk (Always Back Up First)**:
   - Partitioning LUN0 for untethered dual-boot carries inherent data-loss risk if interrupted or misconfigured. Always back up personal data plus raw LUN0 GPT & `efisp` images to an external computer first.
4. **Research-Grade Port Limitations**:
   - This is a community bare-metal bring-up project with no commercial SLA. Although stress-tested with `smmu_err=0`, edge-case crashes, app quirks, or elevated power draw can occur (DP AltMode video out, full SS3 deep sleep, cameras, and USB-C Host are still evolving; monitor thermals under sustained heavy load and do not rely on this as your sole irreplaceable data store).
5. **Trademarks & Legal Notice**:
   - Independent community research project, not affiliated with, endorsed by, or sponsored by **Apple Inc.**, **OPPO**, or **Qualcomm**. All scripts, docs, and binaries are provided **"AS IS"**, without warranty of any kind.
