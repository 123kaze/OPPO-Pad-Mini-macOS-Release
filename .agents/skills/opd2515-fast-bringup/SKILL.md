---
name: opd2515-fast-bringup
description: >-
  High-efficiency workflow and runbook for OPPO Pad Mini (OPD2515) macOS bring-up,
  offline vendor .ko/firmware reverse engineering (on your own locally extracted
  capture/ files), fast incremental image building + 4-gate preflight auditing,
  event-driven Fastboot/USB-C serial probing, automated macOS UI / 120Hz / Stage 7
  power verification, and anti-stall development discipline. Activate when
  investigating hardware/firmware/UI failures, rebuilding boot images, booting
  OPD2515 over memory-only GBL Fastboot, or validating driver/system PRs.
---

# OPD2515 Fast Bring-Up & Hardware Development Runbook

> **Compliance Notice**: Never commit `capture/`, `inputs/`, `work/`, `out/`, vendor `.ko`/`.mbn`/`.elf` files, or Apple IPSW/SDK/KDK files to Git. The offline analysis scripts in `scripts/` operate solely on files you extract locally from your own device into gitignored `capture/`.

This skill encodes the concrete engineering procedures and scripts that prevent blind trial-and-error reboots, redundant full recompiles, and unverified PRs.

## 0. Start Here: Zero Path/Tool Guessing

Before hunting for binaries, addresses, or conventions:
- Read `docs/HARDWARE_REFERENCE.md` (SMMU forbidden CBs, core physical addresses, reboot/serial primitives, local `capture/` layout).
- Read `docs/LESSONS_LEARNED.md` (cross-subsystem pitfalls `L-01`–`L-20`) and `docs/DEV_WORKFLOW.md` (command cheat sheet).
- For autonomous macOS GUI operations and E2E UI regression tests (`scripts/pad_ui.py`), follow `.agents/skills/opd2515-pad-gui/SKILL.md`.
- For performance, thermal, power, jank, Wi-Fi/BT, or stability root-cause analysis, follow `.agents/skills/opd2515-rca/SKILL.md` (E0–E3 gate + Skeptic review).
- Toolchain uses Homebrew `llvm`/`lld`/`fastboot`/`dtc` on `PATH` (see `docs/DEV_WORKFLOW.md` §6; if a custom `work/toolchain/env.sh` exists locally, `source` it first; parse ELF64 with Python `struct` when `llvm-readelf` is absent).

## 1. Multi-Hypothesis & Producer-vs-Consumer Offline Investigation

Whenever a hardware/firmware issue has **2 or more independent hypotheses** or a **host↔firmware protocol mismatch**:

1. **NEVER** run 20–30 sequential ad-hoc `llvm-objdump` / `grep` calls manually.
2. **Dual-Subagent Producer vs Consumer Template (Host↔FW Protocol Mismatch)**:
   Split into **2 parallel read-only investigators** converging on the shared wire/register contract:
   - **Consumer (Closed-Source FW ELF)**: uses `python3 scripts/fw_cache.py` (`show`, `callers`, `grep`, `msc`, `decode`) on your locally extracted firmware ELF + `Data.msc` to inspect how firmware parses, validates, and asserts on host inputs.
   - **Producer (Stock Vendor `.ko`)**: uses `python3 scripts/ko_decompile_cache.py` (primary Ghidra C pseudo-code) and `scripts/ko_disasm_cache.py` (exact ARM64 cross-check) on your locally extracted `.ko` modules to inspect exact caller+callee packing, TLV fields, register writes, and sequencing.
3. For broader multi-factor issues, fan out 2–4 narrow read-only slices:
   - Slice A: Firmware consumer (`fw_cache.py`)
   - Slice B: Stock `.ko` producer (`ko_decompile_cache.py` / `ko_disasm_cache.py`)
   - Slice C: Power / clocks / GPIOs / regulators / `capture/live.dts` + bus `.ko`
   - Slice D: Stock runtime snapshots & live eBPF diff (`capture/live-trace/<tag>/diff-report.md`)

## 2. Black-Box Firmware Rule: Open Self-Diagnostics + Persistent Cache (`fw_cache.py`)

When closed-source firmware (WPSS, ADSP, GMU, etc.) accepts commands without error yet produces no expected output (or asserts):
1. First enable and decode the firmware's **own** diagnostic channel (WMI `0x1d011`, CE7 FWLog, SMEM crash dump, QMI indication logs) so **1 boot** pinpoints the failing stage.
2. **ALWAYS use `scripts/fw_cache.py`** (persistent cache under gitignored `capture/.fw_cache/`):
   ```bash
   python3 scripts/fw_cache.py pack-seg capture/groundtruth/wpss-fw/wpss.mdt 6 --out capture/groundtruth/wpss-fw/wpss_seg06.elf
   python3 scripts/fw_cache.py index                                          # single-pass disasm + inline MSG[id] + call graph
   python3 scripts/fw_cache.py show    0xc025890c --lines 60                  # ~150ms annotated slice lookup
   python3 scripts/fw_cache.py callers 0xc023700c --context 2 --limit 20      # ~150ms reverse call/jump lookup
   python3 scripts/fw_cache.py grep    "htt_tgt_sring_setup"                  # fast regex across instructions + MSG annotations
   python3 scripts/fw_cache.py msc     6727                                   # exact Data.msc ID (or regex)
   python3 scripts/fw_cache.py decode  out/bootNN.log --out out/bootNN-decoded.txt --summary-out out/bootNN-summary.md
   python3 scripts/fw_cache.py status
   ```
3. Put protocol/descriptor/state-machine logic in zero-kernel-dependency shared headers under `board/opd2515/package/` with Mac host ASan/UBSan tests in `tests/` (Gate C) so logic bugs fail in `< 1s` before compiling the kernel.

## 3. One-Command Dev Cycle (`dev_cycle.sh`), Fast-Fail Gate C, and 4-Gate Preflight

```bash
# Preferred 0-button end-to-end loop:
#   [1] Fast-Fail Gate C (<1s) + incremental kernel/payload compile (aborts before rebooting on error)
#   [2] Overlapped async 0-button `reboot gbl` // bootimg pack + 4-gate audit (NEVER boots unaudited image)
#   [3] Memory-only fastboot boot + declarative probe contract + <=80-line post-decode summary
bash scripts/dev_cycle.sh --probe wifi_s1 --post-decode wifi --log out/bootNN-s1.log
bash scripts/dev_cycle.sh --probe stage7_power --post-decode power --dry-run

# Standalone build & 4-gate preflight audit:
bash scripts/build_and_audit.sh                        # [0/3] Gate C <1s + [1/3] compile + [2/3] pack + [3/3] 4-gate audit
bash scripts/build_and_audit.sh --build-only           # [0/3] Gate C <1s + [1/3] compile only
bash scripts/build_and_audit.sh --pack-and-audit-only  # [2/3] pack + [3/3] 4-gate audit only
bash scripts/build_and_audit.sh --audit-only           # 4-gate audit only (~2-3s)

# Public host-only PR checks (no tablet or capture/ required):
python3 scripts/check_pr_hygiene.py --base origin/main --head HEAD
python3 scripts/preflight_audit.py --public --gate-c-only --no-cache
```

## 4. Fast `.ko` Decompilation (C Pseudo-Code) & Disassembly Cache

Read **C pseudo-code first** via `scripts/ko_decompile_cache.py` (Ghidra Headless project cached under gitignored `capture/.decompile_cache/`). Use `batch` whenever pulling multiple uncached functions so JVM startup is paid once. Drop to `scripts/ko_disasm_cache.py` when checking exact ARM64 instructions or bitfields.

```bash
python3 scripts/ko_decompile_cache.py index  qca_cld3_wcn7750.ko
python3 scripts/ko_decompile_cache.py show   qca_cld3_wcn7750.ko send_stats_request_cmd_tlv
python3 scripts/ko_decompile_cache.py batch  qca_cld3_wcn7750.ko func1 func2 func3
python3 scripts/ko_decompile_cache.py find   qca_cld3_wcn7750.ko "pdev_stats|temperature"
python3 scripts/ko_decompile_cache.py grep   qca_cld3_wcn7750.ko "0x8f0014|0x16001" --limit 30

python3 scripts/ko_disasm_cache.py index qca_cld3_wcn7750.ko
python3 scripts/ko_disasm_cache.py show  qca_cld3_wcn7750.ko init_cmd_send_tlv
```

## 5. Declarative Probe Contracts & 0-Button Round-Trip

**NEVER** burst multiple `s6` commands without waiting (triggers `[s6] worker busy` drops), and **NEVER** manually poll serial in a multi-turn sleep loop.

Use reusable declarative probe contracts in `scripts/probes/*.steps` with `scripts/dev_cycle.sh` or `scripts/boot_and_probe.sh --probe <name> --post-decode <mode>`, and read the `<=80`-line `*-summary.md` first:

```bash
bash scripts/boot_and_probe.sh out/opd2515-stage6b.img out/bootNN-full.log \
  --probe wifi_s1 --post-decode wifi
```

Probe script directives (`scripts/probes/*.steps`):
- `@fail-regex <regex>` — immediate failure trigger jumping straight to `@on-fail`
- `@summary-regex <regex>` — summary filter when CLI `--summary-regex` is omitted
- `@on-fail` — fallback diagnostic commands executed only on failure/timeout
- `@always` — cleanup commands executed regardless of pass/fail
- `wait:<regex>[::<timeout_s>]` / `wait?:...` — wait for regex in stream
- `assert:<regex>[::<timeout_s>]` — hard assertion; timeout jumps to `@on-fail`
- `exec:<cmd>::<done_regex>[::<timeout_s>]` / `exec?:...` — send command with `[s6] worker busy` retry (never end `<done_regex>` with `:`)
- `send:<cmd>` / `sleep:<seconds>`

### 0-Button Full Round-Trip: macOS ↔ Stock Android ↔ GBL Fastboot

> **CRITICAL — NEVER use `adb reboot bootloader` or `sdam@7148=0x04` to enter GBL Fastboot** (enters stock ABL Fastboot instead).
> OPD2515 uses one-shot OEM reset reasons `0x3d` (`sdam@7148=0x7a` → GBL Fastboot) and `0x3e` (`sdam@7148=0x7c` → one-shot Stock Android while preserving BDS default).

```bash
# macOS serial / SSH / USB-C ECM IPv6 / rooted Android ADB -> 0-button GBL Fastboot -> memory-only fastboot boot:
bash scripts/boot_and_probe.sh --reboot-from-serial --reboot-from-ssh macos@<pad-ip> --reboot-from-adb \
  out/opd2515-stage6b.img out/bootNN-full.log --probe wifi_s1 --post-decode auto

# 0-button direct return to stock Android (~10-20s to adb + root):
bash scripts/reboot_to_android.sh
bash scripts/reboot_to_android.sh -- bash scripts/capture_android_runtime.sh <tag> --subsys=wifi

# Unified connection / diagnostics (auto USB-C ECM IPv6 SSH, build_id verify, soft recovery):
python3 scripts/pad_connect.py status
python3 scripts/pad_connect.py ssh "uname -v"
python3 scripts/pad_connect.py recover [--host macos@<pad-ip>]
```

## 6. Anti-Spin Hard Gates, White-Box Batching & Stage 7 Guardrails

1. **S1 → S2 → S3 Stage Lock**:
   - **S1 (Minimal Live Pulse)**: Write only the minimal code needed for the first real hardware/FW response. Do **NOT** build S2/S3 layers or large regression harnesses before S1 passes on hardware.
   - **S2 (Minimal Protocol Loop)**: End-to-end functional loop once S1 is proven.
   - **S3 (macOS Integration & Regression Lock)**: Hook up macOS frameworks/UI, lock invariants into Gate B/C, and verify with visual evidence (`fb snap`), 3-way consistency, 0 PID drift, 0 new `.ips`, and `smmu_err=0`.
2. **2-Boot Primary-Metric Stall Stop-Loss**:
   - After **2 consecutive boots** with no change on the primary stage metric, stop guessing configs. Boot #3 must either (A) run a binary-split hardware/FW counter probe, or (B) capture stock Android static runtime snapshot + read-only live eBPF trace and run `diff_runtime_trace.py`:
     ```bash
     bash scripts/capture_android_runtime.sh <tag> --subsys=wifi
     bash scripts/trace_android_live.sh <tag> --subsys=wifi
     python3 scripts/diff_runtime_trace.py \
       capture/live-trace/<tag>/stock_trace.jsonl \
       out/bootNN-full.log \
       --out capture/live-trace/<tag>/diff-report.md
     ```
     Verify the post-trace check prints `tracing_on=0`, `kprobe_events_bytes=0`, `leftover_procs=0`, `leftover_tmp=0`.
3. **White-Box Proven Batching vs Black-Box Bisection**:
   - Batch multiple 100% offline-proven fixes that each carry an independent observable log fingerprint into 1 boot.
   - Keep strict 1-change-per-boot bisection for black-box hypotheses and hard-lockup-prone subsystems (deep sleep, power/clock domains, SMMU).
4. **Hot-Toggle First + Quantitative Regression (`bench_stage7.sh`)**:
   - Any new deep-sleep (`C4/CL5/SS3`), IFPC, screen-off, or aggressive DVFS feature must default **OFF** at boot and pass runtime serial hot-toggle verification before enabling by default.
   - Quantify every power/perf change with `scripts/bench_stage7.sh --capture <tag>` and `--diff <base.json> <curr.json>` (targets: `power_idle_mw <= 4000`, `sleep_mw <= 800`, `fps_p99_ms <= 8.33`, `tsens_max_c < 95`).
5. **Cross-Worktree Lease Discipline (`device_lease.py`)**:
   - Never bypass `scripts/device_lease.py` when sharing a physical tablet across parallel agents/worktrees. Hold leases only for active device interaction (never during compilation or offline analysis).
