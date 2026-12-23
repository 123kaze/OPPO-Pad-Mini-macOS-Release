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

[Changelog (v0.5.2)](CHANGELOG.md) · [AI One-Sentence Boot](#ai-agent-one-sentence-auto-boot) · [Unlock & Root](docs/UNLOCK_AND_ROOT_GUIDE.md) · [New User Setup (0→1)](docs/FIRST_TIME_INSTALL.md) · [Existing User Upgrade (→v0.5.2)](docs/UPGRADE_GUIDE.md) · [Build from Source](docs/BUILD_FROM_SOURCE.md) · [Daily Boot](docs/BOOT_GUIDE.md) · [Dual-Boot](docs/DUALBOOT_GUIDE.md) · [Risk Warning](#risk-warning-and-disclaimer) · [SHA-256](releases/SHA256SUMS.txt)

</div>

---

> **Latest Release [`v0.5.2`](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.5.2)**: Fixes Go app crashes & third-party installer blocks ([#51](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/51) / [`UniXNU#1`](https://github.com/GuangYiDing/UniXNU/pull/1) / [#66](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/66)), improves Flutter/ANGLE graphics & screen capture reliability and marks UFS storage as internal ([`AdrenoMetal#7`](https://github.com/GuangYiDing/AdrenoMetal/pull/7)/[`#8`](https://github.com/GuangYiDing/AdrenoMetal/pull/8)/[`#9`](https://github.com/GuangYiDing/AdrenoMetal/pull/9), [`RamBlock#1`](https://github.com/GuangYiDing/RamBlock/pull/1)); fixes Lock Screen settings ([#46](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/46)), lock-screen background drain & HiDPI unlock reliability ([#69](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/69) / [#48](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/48)), and indoor auto-brightness spikes ([#49](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/49)); strengthens Wi-Fi selection & 5 GHz Instant Hotspot, adds full **ColorOS `16.0.10.500` & Android A/B slot** support ([#42](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/42)/[#47](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/47)), and fixes OTA upgrades for self-built users (Closes [#64](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/issues/64), shipping `OPDTouchControl` v2.0.1 & updated `OPDUnlock`).  
> See **[CHANGELOG.md](CHANGELOG.md)** for full history · New users: **[docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)** · Existing users (`v0.1.0`–`v0.5.1`): **[docs/UPGRADE_GUIDE.md](docs/UPGRADE_GUIDE.md)**.

---

## AI Agent One-Sentence Auto-Boot

This repo includes a safety-first runbook for AI agents in **[AGENTS.md](AGENTS.md)** (read-only preflight first, hard bans on flashing critical partitions or `EF00` misuse, automatic SHA-256/model checks). Open this folder in **Claude Code / Codex / Cursor / Antigravity / T3 Code** and paste any prompt below:

- **1. Brand-New User First-Time Install (0→1: `SHNGROOT v2` + Device Firmware + Local Source Build + First `--init-data`)**:
  > Strictly follow `AGENTS.md`, `docs/BUILD_FROM_SOURCE.md`, and `docs/FIRST_TIME_INSTALL.md`. First run `scripts/check_prereqs.sh` to audit what my OPPO Pad Mini (`OPD2515`) still needs, then guide me through `scripts/build_shngroot.py`, `scripts/extract_vendor_fw.sh --for-build`, `scripts/setup_build.sh`, `scripts/prepare_runtime_inputs.py` (to generate my Data seed and GPU/TrustCache payloads), and `scripts/build_and_audit.sh` (backing up and asking for my explicit confirmation before any disk write), finish the one-time `--init-data` boot, and deploy firmware and open-source companion apps.

- **2. Daily Zero-Write RAM-Only Boot**:
  > Strictly follow `AGENTS.md`. Run `scripts/check_prereqs.sh` to verify my host, partitions, and GBL (`product=canoe`), then run `scripts/boot_macos.sh` (which boots my locally built `out/opd2515-stage6b.img`, or pass `--image <path>`) to RAM-boot native macOS 27.3 with zero disk writes.

- **3. Deploy Untethered Lossless Dual-Boot**:
  > Strictly follow `AGENTS.md` and `docs/DUALBOOT_GUIDE.md`. Run the read-only check and full offline GPT/`efisp` backup, show me the exact partition plan and 1-minute rollback procedure for my confirmation, then deploy the `0700` FAT32 dual-boot setup.

- **4. Existing User Safe Upgrade (`v0.1.0`–`v0.4.0` → Latest, Keeps All Personal Data, 512 GB & 256 GB)**:
  > Strictly follow `AGENTS.md`, `docs/BUILD_FROM_SOURCE.md`, and `docs/UPGRADE_GUIDE.md`, and NEVER pass `--init-data`. First sync my repo with `git fetch origin && git reset --hard origin/main`; back up my `p17 unixnu_esp`, import my existing `.gpuaddon`/`.trustcache`/`scratch-data.img` in 3 seconds via `scripts/prepare_runtime_inputs.py import-from-esp` (skipping Mesa/Rust rebuilds), run `scripts/build_and_audit.sh` to build `out/opd2515-stage6b.img`, then stage into `macos-next` via `OPDTouchControl → System Update` or `scripts/prepare_esp_upgrade.py` (or initialize zero-PC on-device OTA with `sudo opd-updater init-builder`), asking my confirmation before writing or promoting; finally update open-source companion apps.

- **5. One-Command On-Scene Diagnostics & Guided GitHub Issue Reporting (100% Read-Only)**:
  > Strictly follow `AGENTS.md` and `.agents/skills/opd2515-report-issue/SKILL.md` (read-only only; never write disks or post without my explicit confirmation). Run `python3 scripts/report_issue.py --json` to capture redacted on-scene diagnostics (use `--repro` for a T0→T1 differential capture if reproducible, or `--build-env` for build failures), ask me only for missing trigger steps, run local self-triage and GitHub duplicate search, show me the redacted draft preview, and submit via `gh` or prefilled GitHub Issue Form only after I confirm.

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
| **USB-C Display, Docks & Audio** | DWC3 xHCI + QMP DP Alt-Mode + UCSI 2.1 | Complete | **Native USB-C DisplayPort dual display (with DP audio)** + **`AppleUSBAudio` USB-C digital audio** + **self-powered PD/DP dock auto-Host without 5V boost**; bus-powered OTG stays opt-in via **OPPO Pad Control Center** (10-min idle auto-off; computer connection keeps serial & `en1` ECM) |
| **Dual Cameras & Torch** | SC1320CS 13MP + SC820CS 8MP + PM8550 Torch | Complete | Firmware-free kernel RAW10 30 fps streaming + native macOS 27.3 `CMIOExtension` front/rear cameras (QuickTime / WebRTC) + 4-level rear torch |
| **Experimental / Roadmap** | PSCI CL5 / Full SS3 Deep Sleep | Evolving | PSCI CL5 sleep foundation shipped (default OFF); full SS3 deep sleep in progress — see [FAQ & Roadmap](docs/FAQ_AND_RECOVERY.md) |

---

## Release Artifacts (100% Open-Source Compliant)

> **License & Binary Distribution Policy**: This repository and its GitHub Releases do **not** distribute prebuilt `boot.img.zst`, `kernel.macho`, `.opdpkg`, `.trustcache`, `.gpuaddon`, APFS `Data` seeds (`*.dbr`), Qualcomm/OPPO proprietary firmware (`gen80900_*`, `bdwlan.elf`, `regdb.bin`, `vpu40_1v.mbn`, `sensors_registry.bin`), or Apple `26C5035r` IPSW binaries. Follow **[docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md)** to build `out/opd2515-stage6b.img` locally from source using firmware extracted from your own device and Apple software obtained directly from Apple.

`releases/` distributes **only** open-source UEFI loaders and original open-source companion apps, accompanied by full licenses and notices ([`releases/LICENSE`](releases/LICENSE), [`releases/THIRD_PARTY_NOTICES.md`](releases/THIRD_PARTY_NOTICES.md), [`releases/efi/LICENSE`](releases/efi/LICENSE)) and SHA-256 verification ([releases/SHA256SUMS.txt](releases/SHA256SUMS.txt)):

| Path | Size | Description |
|---|---:|---|
| [`releases/efi/UniXNU.efi`](releases/efi/UniXNU.efi) / [`DarwinBoot.efi`](releases/efi/DarwinBoot.efi) / [`unixnu.toml.template`](releases/efi/unixnu.toml.template) | 113K / 60K / 1.7K | Open-source UEFI boot kit (`BSD-2-Clause-Patent` / `BSD-2-Clause`, see [`releases/efi/LICENSE`](releases/efi/LICENSE); `UniXNU.efi` adds FDT-less Boot Guard fallback; `unixnu.toml.template` sets `[ui] scale = 4`) |
| [`releases/companion/OPDTouchControl.app.tar.zst`](releases/companion/OPDTouchControl.app.tar.zst) | ~3.0 MiB | Native AppKit Liquid Glass Control Center + **K1–K5 keyboard lag fixes** + **Compliant Dual-Slot OTA v2.0 (`oss_only` online / zero-PC on-device `source_build` / offline local `boot.img` drop)** + Rear Torch + USB-C OTG + Onboarding + 6 ControlWidgets + Hardware Monitor |
| [`releases/companion/OPDCamera-kit.tar.zst`](releases/companion/OPDCamera-kit.tar.zst) | 30 KiB | Native macOS 27.3 `CMIOExtension` front/rear dual-camera provider (zero-sudo `install.sh`) |
| [`releases/companion/OPDUnlock-kit.tar.zst`](releases/companion/OPDUnlock-kit.tar.zst) | 203 KiB | 8.8" large-button Liquid Glass PIN & 3×3 pattern lockscreen plugin (with `#+=` layer & 1-second recovery script) |
| [`releases/companion/OPDPenBridge-kit.tar.zst`](releases/companion/OPDPenBridge-kit.tar.zst) | 1.3 MiB | OPPO Pencil 3 companion kit: Liquid Glass icon, Dynamic Island HUD, BLE battery/dock state & double-tap bridge |
| [`releases/companion/opd-hw-check.tar.zst`](releases/companion/opd-hw-check.tar.zst) | 7.3 KiB | Zero-dependency hardware health CLI (`opd-hw-check --doctor` / `--json`) |
| [`tools/tablet/OPDInputMethod/`](tools/tablet/OPDInputMethod/) | Source | Optional Rime Chinese IME build script (build locally with Homebrew `librime` + `rime-ice`) |
| [`scripts/setup_build.sh`](scripts/setup_build.sh) · [`prepare_runtime_inputs.py`](scripts/prepare_runtime_inputs.py) · [`build_and_audit.sh`](scripts/build_and_audit.sh) | — | One-command local `UniXNU` fork setup, runtime payload staging (3-sec existing-user import / 0→1 builder), kernel build, and 4-gate preflight audit (`out/opd2515-stage6b.img`) |
| [`scripts/ota_local_build.py`](scripts/ota_local_build.py) · [`build_ota_manifest.py`](scripts/build_ota_manifest.py) | — | Compliant dual-slot OTA v2.0 builder (zero-PC on-device incremental kernel builds + maintainer `oss-only`/`source-build` Ed25519 manifest publisher) |
| [`scripts/check_prereqs.sh`](scripts/check_prereqs.sh) · [`boot_macos.sh`](scripts/boot_macos.sh) | — | 100% read-only prerequisite checker; one-command RAM-only `fastboot boot` of your locally built boot image (`--init-data` for first boot) |
| [`scripts/build_shngroot.py`](scripts/build_shngroot.py) · [`extract_vendor_fw.sh`](scripts/extract_vendor_fw.sh) | — | 0→1 setup tools: build & pin-verify `SHNGROOT v2` from Apple `26C5035r` IPSW; extract device build-time & runtime firmware |
| [`scripts/extract_esp_kit.py`](scripts/extract_esp_kit.py) · [`prepare_esp_upgrade.py`](scripts/prepare_esp_upgrade.py) | — | Untethered dual-boot EFI unpacker & host-only zero-write dual-slot ESP upgrade stager |
| [`scripts/report_issue.py`](scripts/report_issue.py) · [`collect_logs.py`](scripts/collect_logs.py) · [`usb_console.py`](scripts/usb_console.py) · [`AGENTS.md`](AGENTS.md) | — | AI Agent one-command on-scene issue reporter (with `T0→T1` repro delta capture, self-triage, dedup & privacy leak gate), USB-C serial console, and AI runbooks/skills |

---

## Verified Device and Boot Prerequisites

### 1. Exact Hardware Verified (Check Carefully)

| Dimension | Verified Ground Truth | Compatibility Note |
|---|---|---|
| **Device / Model** | **OPPO Pad Mini (`OPD2515` / internal codename `OP6548L1` / `ivy`)** | **Only full-stack hardware-verified model.** Do NOT attempt to boot on other brands or non-SM8845P tablets |
| **SoC Platform** | Qualcomm Snapdragon 8 Gen 5 (`SM8845P` / `alor` / `canoe`, 8-core Oryon) | Relies on `canoe` device tree & SMMU context bank layout |
| **RAM & Storage** | **12 GB LPDDR5X + 512 GB / 256 GB UFS 4.0** | `12+512 GB` uses a `306 GiB` Data seed; **`12+256 GB` is community-verified `HEALTHY`** (generate `128`/`96 GiB` locally via `prepare_runtime_inputs.py build-data-seed --gib 128`, see [FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)); inspect `8 GB / 16 GB` SKUs read-only first |
| **Display Panel** | BOE XN254 8.8" `1680×2520 @ 60–144 Hz` OLED | 144Hz DCS switching, DCI-P3, and DSI PHY v7.2 ULPS are verified on this panel |
| **Baseline Firmware** | **`OPD2515_16.0.8.310(CN01)`** (primary hardware baseline)<br>Also maintained: `16.0.10.500(CN01)` | Different ColorOS full packages / OTAs overwrite Qualcomm subsystem firmware (WPSS Wi-Fi, Bluetooth, ADSP, GPU, VPU, etc.). Local offline firmware snapshots for both `.310` and `.500` are retained for ongoing maintenance, while **live full-stack hardware regression remains centered on `16.0.8.310(CN01)` (slot `_a`)**. Please always include your ColorOS build version and Android A/B slot in Issues and PRs (see [CONTRIBUTING.md](CONTRIBUTING.md); downgrade/unlock status in [docs/UNLOCK_AND_ROOT_GUIDE.md](docs/UNLOCK_AND_ROOT_GUIDE.md)) |

> **IMPORTANT: Prebuilt boot images are NOT distributed — build locally from source first!**  
> This repository does not distribute prebuilt `boot.img` / `kernel.macho` binaries containing Apple `26C5035r` closed-source kexts or Qualcomm/OPPO proprietary firmware.  
> **For a brand-new OPPO Pad Mini, first build `out/opd2515-stage6b.img` locally per [docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md), then complete the 7-step setup in [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)** (unlock + Root → deploy GBL → create `328 GiB` `p16 unixnu` → build & verify the `16.395 GiB SHNGROOT v2` image from Apple's official `26C5035r` IPSW with `scripts/build_shngroot.py` → extract your device firmware with `scripts/extract_vendor_fw.sh --for-build` → boot ONCE with `bash scripts/boot_macos.sh --init-data` to initialize `SHNGDATA`).

### 2. Prerequisites Checklist

| # | Prerequisite | First-Time Setup (0→1) | Daily RAM Boot (`fastboot boot`) | Untethered Dual-Boot (`unixnu_esp`) |
|:-:|---|:-:|:-:|:-:|
| 1 | Host PC has `zstd`, `fastboot`, `python3` (`adb` also needed for setup/dual-boot; `blacktop/tap/ipsw` on macOS for IPSW AEA) | Required | Required | Required |
| 2 | Confirmed **OPPO Pad Mini (`OPD2515` 512 GB / 256 GB)** with **Unlocked Bootloader** & Root (KernelSU/Magisk) | Required | Unlocked only | Required |
| 3 | **GBL Fastboot** deployed (**ONLY GBL Fastboot is supported; stock Android ABL Fastboot is NOT supported**; `fastboot getvar product` must return `canoe`) | Required | Required | Required |
| 4 | LUN0 `p16 unixnu` (`328 GiB` recommended for 512 GB; `150` or `118 GiB` for 256 GB) flashed with the `16.395 GiB` macOS 27.3 (`26C5035r`) `SHNGROOT v2` root image built via `scripts/build_shngroot.py` | Required | Required | Required |
| 5 | Persistent `SHNGDATA` initialized once via `bash scripts/boot_macos.sh --init-data` (with your locally generated `306`/`128`/`96 GiB` seed) | Required (once) | Done | Done |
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

## Quick Start Workflow (New Users vs Existing Users)

### Path 0: Brand-New User First-Time Setup (0→1, One-Time Prerequisite)

If your tablet has never run macOS 27.3 before, follow the complete 7-step reproducible guide (downgrade & unlock → partition → build `SHNGROOT v2` → extract device firmware → local source build → one-time `--init-data` → companion apps):  
- **[docs/FIRST_TIME_INSTALL.md · New User 0→1 Reproducible Installation Guide](docs/FIRST_TIME_INSTALL.md)**  
- **[docs/BUILD_FROM_SOURCE.md · Build from Source Handbook (3-Source Architecture & Dependencies)](docs/BUILD_FROM_SOURCE.md)**

### Path U: Existing User Safe Upgrade (`v0.1.0`–`v0.4.0` → Latest, 100% Data Preserved)

If your tablet is already running an earlier release (512 GB or 256 GB), **NEVER pass `--init-data`**! Choose from 3 lossless upgrade paths (3-second `p17` import + Mac rebuild, zero-PC on-device dual-slot OTA, or 3-second open-source companion/EFI update):  
- **[docs/UPGRADE_GUIDE.md · Existing User Safe Upgrade Guide](docs/UPGRADE_GUIDE.md)**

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

## Contributing & Open Engineering Workflow (Contributors & AI Agents)

PRs for bug fixes, driver work, companion apps, and tests are welcome! To keep PR quality high, **all contributors (human and AI-assisted) must follow our open engineering workflow and gates**:
- **Mandatory Rules & References**: [CONTRIBUTING.md](CONTRIBUTING.md) · [AGENTS.md](AGENTS.md) · [docs/DEV_WORKFLOW.md](docs/DEV_WORKFLOW.md) · [docs/HARDWARE_REFERENCE.md](docs/HARDWARE_REFERENCE.md) · [docs/LESSONS_LEARNED.md](docs/LESSONS_LEARNED.md)
- **Built-in Agent Skills (`.agents/skills/`)**: [`opd2515-rca`](.agents/skills/opd2515-rca/SKILL.md) (E0–E3 evidence gate & Skeptic review) · [`opd2515-pad-gui`](.agents/skills/opd2515-pad-gui/SKILL.md) (autonomous GUI & screenshot verification) · [`opd2515-fast-bringup`](.agents/skills/opd2515-fast-bringup/SKILL.md) (0-button probe loops & local-cache RE)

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
   - This is a community bare-metal bring-up project with no commercial SLA. Although stress-tested with `smmu_err=0`, edge-case crashes, app quirks, or elevated power draw can occur (full SS3 deep sleep is still evolving; monitor thermals under sustained heavy load and do not rely on this as your sole irreplaceable data store).
5. **Licenses, Attribution & Special Thanks to UniXNU**:
   - **Deepest gratitude to [UniXNU](https://github.com/UniXNU/UniXNU)**: Our UEFI boot chain (`UniXNU.efi`, `DarwinBoot.efi`), `XnuPrelink`, graphics stack (`AdrenoMetal`, `Adreno740`, `ArmSmmu4K`, `AdrenoPM4`, `AirNir`), and core hardware kits stand directly on the shoulders of **[UniXNU](https://github.com/UniXNU/UniXNU)**, `UniXNU-sheng`, `UniXNU-iceland`, and all upstream contributors — **without UniXNU, this project would not exist**.
   - Default license: **`BSD-2-Clause-Patent`** (verbatim text with original copyright notices, patent grant, and uppercase `DISCLAIMER` in [`LICENSE`](LICENSE)). All third-party notices and full license texts (`BSD-2-Clause-Patent`, `MIT`, `BSD-2-Clause`, `GPL-2.0-only`, `APSL-2.0`, `GPL-3.0-only`) are documented in [`NOTICE`](NOTICE), [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md), and [`LICENSES/`](LICENSES/).
   - The 25 `GPL-2.0-only` files under `board/opd2515/package/qcom_iris/` (derived from `UniXNU/QcomIris` / Linux `iris`) are provided **in source form only** for personal local builds; combined kernel binaries linking them with APSL-2.0 XNU / Apple kernelcache must **not** be publicly redistributed.
   - Independent community research project, not affiliated with, endorsed by, or sponsored by **Apple Inc.**, **OPPO**, **Qualcomm**, or upstream **UniXNU**. All scripts, docs, and open-source binaries are provided **"AS IS"**, without warranty of any kind.
