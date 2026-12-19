# OPDMark — Native macOS Full-Stack Hardware API Benchmark & Certification Suite

`OPDMark` is a **100% unattended, zero-dependency** native macOS benchmark and hardware-certification application built strictly on standard Apple macOS APIs (`Metal`, `MPS`, `Accelerate`, `CryptoKit`, `Compression`, `VideoToolbox`, `CoreImage`, `WKWebView`/`JavaScriptCore`, `CAMetalLayer`/`CADisplayLink`, `ColorSync`, `CoreWLAN`, `CoreBluetooth`, `AVAudioEngine`, `IOKit`, `SQLite3`).

The exact same `OPDMark.app` binary runs identically on both **real Apple Silicon Macs** (to establish golden reference scores & deterministic checksums) and **OPPO Pad Mini (OPD2515 / SM8845 / Adreno 829) running native macOS**, automatically certifying:
1. API functional & numerical/visual correctness (deterministic checksums & tolerance-checked pixel hashes);
2. True hardware acceleration vs silent software fallback (`HW_ACCEL` vs `CPU_FALLBACK`);
3. Peak performance, sustained thermal steady-state stability (`Steady / Peak %`), efficiency (`Score/W`), zero sleep-lock leaks, zero memory leaks, and zero `SMMU` errors (`opd-hw-check` auto-detected on OPD2515).

---

## Quick Build & Test

```bash
cd OPPO-Pad-Mini-macOS-Release/tools/tablet/OPDMark
bash build.sh --test
```

Output bundle: `OPPO-Pad-Mini-macOS-Release/out/OPDMark/OPDMark.app` (gitignored).

---

## Usage

### 1. Native SwiftUI Desktop App
```bash
open ../../out/OPDMark/OPDMark.app
```
Click **Start Suite** (Standard ~2m or Stress ~5m). Optionally load a Mac golden JSON via **Baseline...** to inspect side-by-side ratios, or export JSON via **Export JSON**.

### 2. Unattended CLI Mode (Recommended for Automation / SSH)
```bash
# Collect golden baseline on real Apple Silicon Mac
../../out/OPDMark/OPDMark.app/Contents/MacOS/OPDMark \
  --cli --mode standard --json /tmp/mac-golden.json

# Run on OPD2515 (copied to /tmp/OPDMark.app) and compare directly against Mac golden
/tmp/OPDMark.app/Contents/MacOS/OPDMark \
  --cli --mode standard \
  --json /tmp/opd2515.json \
  --compare /tmp/mac-golden.json

# Sustained thermal steady-state stress certification (~5 min)
/tmp/OPDMark.app/Contents/MacOS/OPDMark \
  --cli --mode stress --json /tmp/opd2515-stress.json

# Compare two existing JSON reports offline
../../out/OPDMark/OPDMark.app/Contents/MacOS/OPDMark \
  --compare-only /tmp/opd2515.json /tmp/mac-golden.json
```

### CLI Flags
| Flag | Description |
|---|---|
| `--cli` | Run 100% unattended CLI mode and exit on completion |
| `--mode standard\|stress` | `standard` (~2 min, all 10 modules) or `stress` (~5 min, appends CPU/GPU/Dual thermal steady-state loops) |
| `--json <path>` | Write unified JSON report (`schema_version: "1.0"`) |
| `--compare <baseline.json>` | Compare current run against a baseline report and print ratio/checksum diff table |
| `--compare-json <diff.json>` | Export structured comparison diff JSON |
| `--compare-only <cur> <base>` | Offline comparison of two saved JSON reports |
| `--net-target <host:port>` | Optional TCP RTT probe target (if omitted, auto-probes default gateway or `SKIP`s cleanly) |
| `--only <cat1,cat2>` | Run selected module categories (`cpu,compute,memory,gpu,web,display,media,ai_vision,network,system`) |
| `--no-stage` | Disable visual stage window (for pure headless non-WindowServer sessions) |
| `--auto-run [--quit-after]` | Launch GUI app and start suite automatically |

---

## 10 Core Modules (Zero Human Intervention, Zero TCC Popups)

1. **`cpu`**: Topology (`hw.nperflevels`), Single-Core (`QOS_CLASS_USER_INTERACTIVE`), Multi-Core scaling, Background QoS (`QOS_CLASS_BACKGROUND`) AMP tiering check.
2. **`compute`**: `Accelerate` (`vDSP` 256K Real FFT, `cblas_sgemm` 1024², `vImage` 4K Lanczos), `CryptoKit` (AES-256-GCM + SHA-256 with NIST vectors), `Compression` MT (`LZFSE`/`LZ4`/`ZLIB`), `SQLite3` WAL concurrent OLTP.
3. **`memory`**: CPU & Metal working-set bandwidth/latency sweep across `2 / 4 / 8 / 16 / 64 MiB` + safe VM pressure allocation & leak verification.
4. **`gpu`**: Metal FP32 & FP16 ALU FMA, 144 MiB DRAM Triad streaming bandwidth, 3D offscreen render (4× MSAA + Mipmap texture + `IOSurface` zero-copy readback + Threadgroup/Atomic histogram).
5. **`web`**: Offline `WKWebView` (`WebGPU` auto-`SKIP` if unsupported + `WebGL2` shader & pixel readback) + `JavaScriptCore` & embedded `WebAssembly`.
6. **`display`**: Live `CAMetalLayer` + `CADisplayLink` 120 Hz ProMotion frame pacing (`FPS`, `P50/P95/P99 ms`, drops `>12ms`/`>16.7ms`) + `ColorSync` Display P3 verification.
7. **`media`**: `VideoToolbox` 4K HEVC & H.264 encode/decode round-trip with luma MAE check & explicit `HW_ACCEL` vs `CPU_FALLBACK` detection.
8. **`ai_vision`**: `MPSMatrixMultiplication` (2048² FP16/FP32 vs CPU `Accelerate` accuracy & speedup) + `CoreImage` 4K Metal 4-stage filter chain.
9. **`network`**: 4× loopback TCP/UDP stack, location-free `CoreWLAN` PHY status, gateway `/sbin/ping` RTT jitter (or `--net-target`), zero-TCC Bluetooth probe (3s hard timeout; auto-`SKIP` if not pre-authorized).
10. **`system`**: APFS/UFS uncached (`F_NOCACHE`) Seq R/W + 4K QD1/QD32 + `F_FULLFSYNC` + SHA-256 integrity, output-only `AVAudioEngine` + `pmset -g assertions` zero sleep-lock verification, read-only `IOHIDDevice`/`IOUSBHost` audit, and 1 Hz power/thermal/`opd-hw-check` (`SMMU err == 0`, `Score/W`, light-office battery estimate).
