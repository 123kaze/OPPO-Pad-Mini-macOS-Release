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

> **Not remote desktop. Not VNC. Not an emulator. Not a skin.**  
> This is **native ARM64e macOS 27.3 (Golden Gate `26C5035r`)** running bare-metal on **Qualcomm Snapdragon 8 Gen 5 (SM8845P / 8-core Oryon) + Adreno 829 Metal GPU + 306 GiB UFS 4.0** — featuring **60/90/120/144Hz true OLED refresh switching**, **native AirDrop**, **AV1 10-bit 600fps hardware decoding**, **a complete iPadOS-inspired Liquid Glass touch / virtual keyboard / auto-rotation / PIN & pattern lockscreen suite**, and **untethered, lossless Android ↔ macOS dual-boot**.

[AI One-Sentence Boot](#ai-agent-one-sentence-auto-boot) · [Downgrade, Unlock & Root](docs/UNLOCK_AND_ROOT_GUIDE.md) · [First-Time Setup (0→1)](docs/FIRST_TIME_INSTALL.md) · [Safe Upgrade (→v0.2.5)](docs/UPGRADE_GUIDE.md) · [Daily Boot](docs/BOOT_GUIDE.md) · [Untethered Dual-Boot](docs/DUALBOOT_GUIDE.md) · [Build from Source](docs/BUILD_FROM_SOURCE.md) · [Risk Warning](#risk-warning-and-disclaimer) · [SHA-256 Checksums](releases/SHA256SUMS.txt)

</div>

---

## AI Agent One-Sentence Auto-Boot

This repository ships with a dedicated safety-first runbook for AI coding agents in **[AGENTS.md](AGENTS.md)** (strict read-only preflight checks first, hard bans on flashing critical partitions or misconfiguring `EF00`, automatic SHA-256 and model verification).  
Clone this repository, open it in **Claude Code / Codex / Cursor / Antigravity / T3 Code**, and paste **either one-sentence prompt** below to let your AI assistant handle preflight checks and booting automatically:

- **1. Brand-New OPD2515 First-Time Install (0→1: Build 16.4 GiB macOS Root Image + Extract Device Firmware + First `--init-data` Boot)**:
  > Please strictly follow `AGENTS.md` and `docs/FIRST_TIME_INSTALL.md`: first run `scripts/check_prereqs.sh` to audit what my OPPO Pad Mini (`OPD2515`) still needs (GBL, `p16 unixnu` partition, `16.4 GiB SHNGROOT v2` OS image, local vendor firmware, or first-time `SHNGDATA` initialization); guide me step by step using `scripts/build_shngroot.py` and `scripts/extract_vendor_fw.sh` (always backing up and asking for my explicit confirmation before any disk write), then run the one-time `--init-data` boot and help me deploy the firmware and companion touch apps.

- **2. Daily Zero-Write RAM-Only Boot (Once Setup Is Complete)**:
  > Please strictly follow `AGENTS.md` in this repo: first run `scripts/check_prereqs.sh` to verify my host environment, `p16 unixnu`/`SHNGROOT` readiness, and GBL Fastboot (`product=canoe`); once all checks pass, use `scripts/boot_macos.sh` to RAM-boot native macOS 27.3 with zero disk writes.

- **3. Deploy Untethered Lossless Dual-Boot**:
  > Please strictly follow `AGENTS.md` and `docs/DUALBOOT_GUIDE.md`: first run the read-only prerequisite check and full offline backup of the GPT and `efisp`, show me the exact partition plan and 1-minute rollback procedure for my explicit approval, and only after I confirm help me deploy the untethered `0700` FAT32 dual-boot setup.

- **4. Safely Upgrade from `v0.1.0`–`v0.2.4` to `v0.2.5` (Keeps `SHNGROOT` & All `306 GiB` Data)**:
  > Please strictly follow `AGENTS.md` and `docs/UPGRADE_GUIDE.md`, and NEVER pass `--init-data`. First verify and decompress the `v0.2.5` image and run a zero-write RAM-only canary boot; if I already have `p17 unixnu_esp` dual-boot, back up `unixnu_esp` first and use `scripts/prepare_esp_upgrade.py` to stage all 5 kernel payload files into the `next` slot (keeping `stable` untouched; also replace `DarwinBoot.efi` if upgrading from `v0.2.1` or earlier), asking for my explicit confirmation before writing or promoting; finally update companion apps as needed (`OPDTouchControl.app` with black-box diagnostics, optional `opd-colorspace` Display P3 LaunchDaemon, and optional `OPDInputMethod.app.tar.zst` from GitHub Release Assets) and verify.

---

## Highlights: Ditch the Bluetooth Keyboard & Mouse — Pure-Touch 2K 144Hz Pocket macOS

1. **No External Keyboard or Mouse Needed — iPadOS-Grade Touch UX Built Straight Into Desktop macOS 27.3**
   - **True standalone pocket productivity**: Thanks to our full-stack iPadOS-inspired touch ecosystem, you do **not** need to carry a Bluetooth keyboard or mouse. Hold this 8.8-inch tablet bare-handed and browse the web, multitask across desktop windows, manage files, AirDrop media, code in Terminal, lock/unlock, and switch OSes effortlessly with just your fingers.
   - **Native 5-point Direct Touch + Instant Virtual Trackpad**: Activates macOS 27.3's native touchscreen stack (36pt invisible hit targets, enlarged traffic lights, touch-spaced menus) AND **unlocks macOS System Settings → Trackpad with all 11 multi-touch gestures**. Four-finger double-tap hot-switches between Direct Touch and Trackpad mode in milliseconds.
   - **A Liquid Glass Virtual Keyboard Built for Power Users**: Zero-latency 6-key rollover (6KRO), Docked Full-Width & Floating Mini modes, Key Flicks for instant numbers/symbols, dedicated **Daily & Terminal shortcut bars (`⌘C/V`, `^C/^D/^L/^R/Home/End`)**, long-press any key to turn the keyboard into a **2D precision cursor trackpad**, and zero-TCC auto-popup even in secure password fields.
   - **4-Way Hardware Auto-Rotation (`0° / 90° / 180° / 270°`)**: Driven by the ADSP SSC 6-axis IMU with 100% zero-copy hardware scanout in all four orientations, **automatically realigning touch coordinates and physical volume button directions** with a translucent Liquid Glass rotation HUD.
   - **8.8-Inch Large-Button Liquid Glass PIN & 3×3 Pattern Lockscreen**: Natively covers both cold boot and power-button lockscreen with Left / Center / Right one-handed alignment, privacy mode, and automatic Login Keychain unlock.
   - **1:1 Native Translucent Liquid Glass Control Center (`OPDTouchControl.app`)**: Borderless floating Liquid Glass popover putting touch mode, virtual keyboard, lockscreen, rotation, all 11 gestures, and dual-boot reboot controls one tap away.

2. **8.8-Inch 2.5K 144Hz OLED Retina Display — Absurdly Smooth**
   - BOE XN254 8.8" OLED (`1680×2520 / 2520×1680`) with native `2.0× / 2.5×` pixel-perfect Retina HiDPI.
   - **Native macOS System Settings live refresh-rate switching across `60 / 90 / 120 / 144 Hertz`** with zero flicker.
   - Native **DCI-P3 wide color gamut (`OPPO Pad Mini 8.8 Retina`) + True Tone + HBM high-brightness mode + 3nm DSI PHY v7.2 5-lane hardware ULPS** (screen-off power down to **`539 mW`**).

3. **Full Flagship Hardware Bring-Up — Built for Real Work, Not Just Booting to a Wallpaper**
   - **CPU**: Qualcomm Snapdragon 8 Gen 5 (`SM8845P`) 8-core Oryon SMP (up to `3.80 GHz` boost + **native ARMv8 hardware crypto ISA `AES / PMULL / SHA1 / SHA256`** + PSCI C4 + 49-sensor TSENS thermal control).
   - **GPU**: **Qualcomm Adreno 829** native Metal hardware-accelerated desktop with DCVS frequency scaling & IFPC idle power collapse.
   - **Video Engine**: **Qualcomm Iris 4 full-format hardware decode & encode** — H.264 / HEVC / VP9 / **AV1 8-bit & 10-bit P010 zero-copy decode at `480–630 fps`**, H.264/HEVC hardware encode, and end-to-end **HDR10 PQ / HLG BT.2020** color metadata passthrough.
   - **High-Speed Storage**: UFS 4.0 `QD=16` GIC interrupt concurrency hitting **`73,648 IOPS` / `1,079 MB/s`**, paired with a dedicated **`306 GiB` persistent APFS `Data` volume**.
   - **Apple Ecosystem Integration**: WCN7750 2.4/5 GHz 38-channel Wi-Fi (all 16 DFS channels + 802.11ax HE80/HE160 + WPA3-SAE/PMF) + **true native AirDrop (`awdl0`)** + native Bluetooth (A2DP AAC + **HFP 16 kHz mSBC call mic**) + dual TFA9866 stereo speakers + WCD9378 built-in microphone.
   - **Thoughtful Hardware Polish**: PMIC-GLINK real battery telemetry + **80% charge-limit battery protection** + under-display `tcs3720` auto-brightness + Hall magnetic smart cover sleep/wake + PMK8550 hardware RTC across cold reboots.

4. **Untethered Lossless Dual-Boot (Android ↔ macOS)**
   - Try instantly via **zero-write RAM-only `fastboot boot`** (reboot straight back to stock Android anytime), OR deploy our **independent `512 MiB` LUN0 dual-kernel ESP** (`Stable` + `Next / Canary`) so you can leave every cable at home and hold **Volume Up** at power-on to switch freely between **macOS 27.3** and **stock Android**.

---

## Real-Device Screenshot Gallery (100% Live Framebuffer Captures)

> All **21 screenshots** below were captured directly from the live OPPO Pad Mini (`06ddc4a`) BOE 2.5K 144Hz OLED framebuffer — zero notch, zero mockups, zero editing — proving every single adapted hardware subsystem and iPadOS-style feature.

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

| Subsystem | Hardware | Status | Verified Highlights |
|---|---|:-:|---|
| **CPU & Crypto** | Qualcomm SM8845P (8-core Oryon, up to `3.80 GHz`) | Complete | 8-core SMP, SCMI DVFS, PSCI C4, **ARMv8 `AES/PMULL/SHA1/SHA256` ISA**, 49-ch TSENS thermal |
| **Memory** | 12 GB LPDDR5X | Complete | **`10.31 GiB`** usable in macOS, recognized as `LPDDR5X` |
| **GPU** | Qualcomm Adreno 829 (`gen80900`) | Complete | Native Metal desktop acceleration, `NativeAdrenoMetal` (IO coherency `cc=7`, zero-`dladdr` cache, 231-entry `primelist` shared shader cache), locked **120 Hz** (`glass_blur 118.3 fps`), DCVS + IFPC |
| **Display** | BOE XN254 8.8" `1680×2520` OLED | Complete | **`60/90/120/144 Hz` live switching**, DCI-P3, True Tone, HBM, `2.0×/2.5×` Retina HiDPI, 4-way zero-copy rotation, **DSI PHY v7.2 ULPS `539 mW`** |
| **Video Engine** | Qualcomm Iris 4 (`vpu40_1v`) | Complete | **H.264 / HEVC / VP9 / AV1 8&10-bit P010 HW decode (`480–630 fps`)** + H.264/HEVC HW encode + **HDR10 PQ / HLG BT.2020** passthrough |
| **Touch & Gestures** | Goodix GT9966 32×48 Mutual-Cap HBP | Complete | **10 MHz SPI `122 Hz` polling** + watershed/ellipse palm & edge rejection + **native macOS 27.3 5-point touch** + unlocked Trackpad Settings (11 gestures) + 4-finger mode hot-switch |
| **iPadOS UX Suite** | `OPDTouchControl.app` v3.0 + `OPDUnlock` + `opd-hw-check` | Complete | **iPadOS 27-grade virtual keyboard** (QuickType / Split / 82 variants / 28 flicks / 36-key desktop shortcut deck) + **6 native ControlWidgets** + **13-subsystem Hardware Monitor window** + **PIN & 3×3 Pattern lockscreen** |
| **Wi-Fi & AirDrop** | Qualcomm WCN7750 | Complete | 2.4/5 GHz 38 channels (all 16 DFS) + 802.11ax HE80/HE160 + WPA3-SAE/PMF + **native AirDrop (`awdl0`)** |
| **Bluetooth** | Qualcomm WCN7750 BT | Complete | Native `bluetoothd`, A2DP AAC + **HFP 16 kHz mSBC call mic** + auto-reconnect across reboots |
| **Audio & Buttons** | Dual TFA9866 + WCD9378 + SPMI Keys | Complete | Native stereo speakers + built-in mic + physical power/dynamic volume keys (`Power+Vol±` hardware dimming) |
| **Sensor Hub** | ADSP SSC (`icm456xx` / `tcs3720` / `bu52053nvx` / `ak09919`) | Complete | **4-way auto-rotation** + under-display ALS auto-brightness + **Hall magnetic cover sleep/wake** + magnetometer |
| **Battery, Fast Charge & RTC** | PMIC-GLINK + Dual `SC8547D` / `WAS4783` + PMK8550 RTC | Complete | **SuperVOOC v5 fast charging** (`opd-fastchg=61` default, up to 67W monotonic curve + fail-closed host guard) + **80% hysteresis charge limit** + persistent hardware RTC |
| **Storage & Dual-Boot** | 512 GB UFS 4.0 (LUN0) | Complete | `QD=16` GIC IRQ concurrency (**`73,648 IOPS` / `1,079 MB/s`**) + 306 GiB persistent Data + **untethered lossless dual-boot** |
| **Roadmap** | USB-C Host/DP, deep sleep, USB-PD/PPS, active stylus, cameras | Planned | See [FAQ & Roadmap](docs/FAQ_AND_RECOVERY.md) |

---

## Release Artifacts

All release binaries are covered by SHA-256 verification ([releases/SHA256SUMS.txt](releases/SHA256SUMS.txt)):

| Path | Size | Description |
|---|---:|---|
| [`releases/opd2515-macos-27.3-boot.img.zst`](releases/opd2515-macos-27.3-boot.img.zst) | ~44.8 MiB | **Full Header v0 RAMDisk boot image (v0.2.5)** (`184 MiB` decompressed) adding native macOS OLED brightness slider (#8), true panel DSI ULPS sleep & lock-screen pacing (#9, with responsive power-key wake & 3s lock-transition grace fix), and 3rd-party USB-PD PPS dual-CP direct charge + Fixed 9V/12V fallback (#14), plus all `v0.2.4` 120Hz thermal/graphics, Wi-Fi & ROSV #4 improvements |
| [`releases/efi/UniXNU.efi`](releases/efi/UniXNU.efi) | 109 KiB | Untethered pure-UFS dual-boot EFI loader (with RAMDisk-first priority patch) |
| [`releases/efi/DarwinBoot.efi`](releases/efi/DarwinBoot.efi) | 50 KiB | **Updated (v0.2.2)** DarwinBoot AArch64 EFI driver (adds patch `0002` to initialize Qualcomm UEFI USB controller on direct UFS cold boot) |
| [`releases/efi/unixnu.toml.template`](releases/efi/unixnu.toml.template) | 1.5 KiB | Dual-kernel fallback menu template (`Stable` + `Next / Canary`) |
| [`releases/companion/OPDTouchControl.app.tar.zst`](releases/companion/OPDTouchControl.app.tar.zst) | 853 KiB | **Updated (v0.2.4)** translucent Liquid Glass Control Center + 6 native ControlWidgets + Hardware Monitor + Apple HI virtual keyboard + **background black-box log recorder & redacted diagnostics export UI** + rotation window adapter + dual-boot switch app |
| [`releases/companion/opd-hw-check.tar.zst`](releases/companion/opd-hw-check.tar.zst) | 7.3 KiB | Zero-dependency hardware health CLI (`opd-hw-check --doctor` / `--json`, checks 13 subsystems, 49 TSENS & `smmu_err`) |
| [`releases/companion/OPDUnlock-kit.tar.zst`](releases/companion/OPDUnlock-kit.tar.zst) | 203 KiB | **Updated (v0.2.2)** 8.8" large-button Liquid Glass PIN & 3×3 Pattern lockscreen plugin (adds `#+=` secondary symbol layer) + daemon + 1-second recovery script |
| [`releases/companion/OPDPenBridge-kit.tar.zst`](releases/companion/OPDPenBridge-kit.tar.zst) | 30.7 KiB | OPPO Pencil 3 companion kit (signed `OPDPenBridge.app` + LaunchAgent plist): Liquid Glass Dynamic Island HUD, BLE battery/dock state & double-tap bridge |
| `OPDInputMethod.app.tar.zst` (GitHub Release Assets only) | 39.1 MiB | **Updated (v0.2.3)** Self-contained `InputMethodKit` + `librime` + precompiled `rime-ice` Chinese IME (adds menu bar Show/Hide Virtual Keyboard item) |
| [`scripts/check_prereqs.sh`](scripts/check_prereqs.sh) | — | **100% read-only prerequisite checker** (host tools, SHA-256, `OPD2515` model, unlock state, GBL `canoe`, `p16 unixnu` size/`SHNGROOT`/`SHNGDATA` status) |
| [`scripts/build_shngroot.py`](scripts/build_shngroot.py) | — | **Zero-dependency `16.395 GiB SHNGROOT v2` macOS 27.3 root image builder & pin verifier** (streams directly from Apple's official `26C5035r` IPSW and verifies all 6 `kernel.macho.vroot` SHA-256 pins) |
| [`scripts/extract_vendor_fw.sh`](scripts/extract_vendor_fw.sh) | — | **Read-only local firmware extractor** (pulls `vpu40_1v.mbn` from your own stock Android and packs your unit's `sensors_registry.bin` via [`pack_sensors_registry.py`](scripts/pack_sensors_registry.py)) |
| [`scripts/boot_macos.sh`](scripts/boot_macos.sh) | — | One-command SHA-256 verify + decompress + GBL Fastboot readiness check + RAM-only `fastboot boot` (includes `--init-data` first-boot initializer powered by [`patch_bootimg_args.py`](scripts/patch_bootimg_args.py)) |
| [`scripts/extract_esp_kit.py`](scripts/extract_esp_kit.py) | — | Zero-dependency Python extractor for unpacking `UniXNU.efi` & FAT32 payloads for untethered dual-boot |
| [`scripts/prepare_esp_upgrade.py`](scripts/prepare_esp_upgrade.py) | — | **Host-only dual-slot ESP upgrade staging script** (0 device writes: stages `kernel-next/stable` 5-file bundles, generates `SHA256SUMS`, and patches only the targeted `unixnu.toml` slot `args`) |
| [`scripts/usb_console.py`](scripts/usb_console.py) | — | USB-C CDC-ACM serial log viewer and runtime debug helper |
| [`AGENTS.md`](AGENTS.md) | — | Safety-first runbook for AI assistants powering automated preflight checks, 0→1 setup, and safe booting |

---

## Verified Device and Boot Prerequisites

### 1. Exact Hardware Verified (Check Carefully)

| Dimension | Verified Ground Truth | Compatibility Note |
|---|---|---|
| **Device / Model** | **OPPO Pad Mini (`OPD2515` / internal codename `OP6548L1` / `ivy`)** | **Only full-stack hardware-verified model.** Do NOT attempt to boot on other brands or non-SM8845P tablets |
| **SoC Platform** | Qualcomm Snapdragon 8 Gen 5 (`SM8845P` / `alor` / `canoe`, 8-core Oryon) | Relies on `canoe` device tree & SMMU context bank layout |
| **RAM & Storage** | **12 GB LPDDR5X + 512 GB UFS 4.0** | Other RAM/storage SKUs (e.g., 256 GB / 16 GB) may differ in DDR windows or LUN0 offsets — inspect read-only first |
| **Display Panel** | BOE XN254 8.8" `1680×2520 @ 60–144 Hz` OLED | 144Hz DCS switching, DCI-P3, and DSI PHY v7.2 ULPS are verified on this panel |
| **Baseline Firmware** | `OPD2515_16.0.8.310(CN01)` | **Official downgrade-eligible build via ColorOS Assistant** — our unit downgraded from ColorOS 17 (`17.0.1.201`) to `.310` to deploy GBL, unlock BL, and install permanent KernelSU 3.3.0 LKM root (see [docs/UNLOCK_AND_ROOT_GUIDE.md](docs/UNLOCK_AND_ROOT_GUIDE.md)) |

> **IMPORTANT: The `184 MiB` boot image alone cannot boot macOS!**  
> `opd2515-macos-27.3-boot.img` (`184 MiB`) contains the EFI loaders, XNU kernel, OPD2515 hardware drivers, Turnip Metal plugin, and a blank `306 GiB` sparse Data seed — it does **not** bundle Apple's copyrighted `16.395 GiB` macOS 27.3 OS volume.  
> **For a brand-new OPPO Pad Mini, first complete the 7-step reproducible setup in [docs/FIRST_TIME_INSTALL.md](docs/FIRST_TIME_INSTALL.md)** (unlock + Root → deploy GBL → create `328 GiB` `p16 unixnu` → build & verify the `16.395 GiB SHNGROOT v2` image from Apple's official `26C5035r` IPSW with `scripts/build_shngroot.py` → extract your own `vpu40_1v.mbn` + `sensors_registry.bin` with `scripts/extract_vendor_fw.sh` → boot ONCE with `bash scripts/boot_macos.sh --init-data` to initialize `306 GiB SHNGDATA`).

### 2. Prerequisites Checklist

| # | Prerequisite | First-Time Setup (0→1) | Daily RAM Boot (`fastboot boot`) | Untethered Dual-Boot (`unixnu_esp`) |
|:-:|---|:-:|:-:|:-:|
| 1 | Host PC has `zstd`, `fastboot`, `python3` (`adb` also needed for setup/dual-boot; `blacktop/tap/ipsw` on macOS for IPSW AEA) | Required | Required | Required |
| 2 | Confirmed **OPPO Pad Mini (`OPD2515` 512 GB)** with **Unlocked Bootloader** & Root (KernelSU/Magisk) | Required | Unlocked only | Required |
| 3 | **GBL Fastboot** deployed (**ONLY GBL Fastboot is supported; stock Android ABL Fastboot is NOT supported**; `fastboot getvar product` must return `canoe`) | Required | Required | Required |
| 4 | LUN0 `p16 unixnu` (`>= 327.01 GiB`, `328 GiB` recommended) flashed with the `16.395 GiB` macOS 27.3 (`26C5035r`) `SHNGROOT v2` root image built via `scripts/build_shngroot.py` | Required | Required | Required |
| 5 | `306 GiB` `SHNGDATA` initialized once via `bash scripts/boot_macos.sh --init-data` | Required (once) | Done | Done |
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
   - This is a community bare-metal bring-up project with no commercial SLA. Although stress-tested with `smmu_err=0`, edge-case crashes, app quirks, or elevated power draw can occur (deep sleep, fast-charging protocols, and USB-C Host are still under active development; monitor thermals under sustained heavy load and do not rely on this as your sole irreplaceable data store).
5. **Trademarks & Legal Notice**:
   - Independent community research project, not affiliated with, endorsed by, or sponsored by **Apple Inc.**, **OPPO**, or **Qualcomm**. All scripts, docs, and binaries are provided **"AS IS"**, without warranty of any kind.
