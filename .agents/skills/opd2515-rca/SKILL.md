---
name: opd2515-rca
description: >-
  Evidence-gated Root Cause Analysis (RCA) workflow for OPPO Pad Mini (OPD2515)
  macOS performance, thermal, power, jank, Wi-Fi/BT, and stability investigations.
  Enforces E0-E3 evidence grading, accounting closure (>=80%), derived-metric
  source verification, precondition consistency checks, UUID-matched kernel
  symbolication, and an independent Adversarial Skeptic review before any code fix.
---

# OPD2515 Evidence-Gated Root Cause Analysis (`opd2515-rca`)

QA tools (`scripts/preflight_audit.py`, `scripts/pad_ui.py`, `scripts/daily_workload.py`, `scripts/check_pr_hygiene.py`) tell you **whether** something regressed. This skill governs **how** to prove **why** it regressed — eliminating confirmation bias and guessing before editing any kernel or userspace code or opening a PR.

---

## 1. The E0–E3 Evidence Gate (Mandatory for All Performance / Thermal / Power / Stability PRs)

Every claim in an RCA report or PR description **must** carry an explicit grade. **No `E0` or `E1` claim may be stated as a root cause or used to justify a code change.**

| Grade | Meaning | Examples | Allowed Section |
|---|---|---|---|
| **E0 — Hypothesis** | Speculation from symptoms or reading code without measuring | "Seeing `kernel_task` 49%, probably Wi-Fi/usbcon polling" | *Open Hypotheses* only |
| **E1 — Correlation** | Two metrics move together in the same window | "`swaps/s=105` and `ui_skip=86.6%` rose together" | *Correlations* only (must check metric source + isolate) |
| **E2 — Accounting Closure** | Mutually exclusive parts sum to **≥ 80%** of the total, backed by exact `file:line` symbolication | `taskinfo --threads 0` splits `kernel_task` 49.3% → `tid 0xf9` 40.59%; `spindump` + UUID-matched `atos` → `GeniSpi.c:258`; `121.7 Hz × 2.553 ms ≈ 41.1%` | **Verified Root Cause** (qualitative/share) |
| **E3 — Causal Intervention** | Single-variable A/B toggle (off → drops, on → returns) with matched preconditions | `gpu dcvs=0 → 1, ifpc=0 → 1` at identical idle preconditions → `-775 mW`, `-8.2°C` | **Verified Root Cause + Quantitative Impact** |

**Hard rules:**
1. **No closure, no stop:** if a total (`kernel_task` CPU, total power, total latency, total drops) is less than 80% explained by measured sub-items, keep drilling down or explicitly list the unexplained remainder under *Open Gaps*.
2. **Read the metric's source before citing it:** never infer what a derived counter means from its name alone (e.g. `distinct_fps` only hashes 208 bytes in `NativeLegacyDisplay.cpp` `sampleSurfaceDigest`; `gpu_busy_pct` reads `0%` when `gpu_dcvs=0`; `gpuMhz` outputs `0` when `gx_on==0` during IFPC).
3. **Never claim exact mW/ms savings without E3:** if a component lacks a runtime hot-toggle, state its measured E2 share and mark its exact mW delta as an *Open Gap* until A/B-tested.
4. **Never symbolicate across mismatched UUIDs:** when using `atos` on `mach.development.*.unstripped`, verify `LC_UUID` equals the `__kernel__` UUID reported by `spindump`.

---

## 2. Standard Drilldown Matrix (Symptom → Exact Tool)

| Symptom | Required Drilldown Command | Goal |
|---|---|---|
| `kernel_task` CPU `> 15%` | `python3 scripts/daily_workload.py profile-kernel --sudo-file <file> --seconds 5` (offline replay: `--offline <dir>`) | Per-thread 5s delta CPU + `spindump` + UUID-matched `atos` + closure % (`≥ 80%`) |
| Userspace app CPU `> 50%` | `sample <pid> 2 -mayDie -file /tmp/s.txt` → read `Sort by top of stack` (skip idle traps `mach_msg2_trap`, `__psynch_cvwait`, `kevent`, `__workq_kernreturn`) | Exact hot `running` functions / roles (`renderer` vs `gpu-helper` vs `main`) |
| High power / thermal spike | `daily_workload.py run <scenario> --no-sample` (clean thermal measurement) + `diff --strict` precondition check | Isolate active window (do not average a short burst over a long idle tail!) and verify matched `gpu_dcvs`/`gpu_ifpc`/`ddr_auto`/`freq_gov` |
| High power, unknown subsystem | Single-variable ablation sweep (`gpu dcvs/ifpc`, `s6 wifi ps`, `ddr vote`, `freq gov`, `usbcon quiet`, `batt suspend`) | E3 delta per knob; add a minimal hot-toggle if a suspect lacks one |
| Derived display/driver counter looks odd | Read the producer function in `board/opd2515/package/` or `work/UniXNU/drivers/` | Confirm exact sampling/trigger conditions (see `docs/LESSONS_LEARNED.md` L-17) |
| AirDrop / AWDL / BLE Continuity failure | `python3 scripts/diag_airdrop.py [--out-dir out/rca-airdrop]` (`--matrix` for single-turn multi-knob A/B) | 10-second 5-layer health dashboard (`wifip2pd`/`awdl0`, BT `0x200B/0x2005`, `awdl0` data plane, `sharingd`/`rapportd`/IDS `6001`, host `ndp`) surfacing all red layers in one pass |
| Host ↔ firmware protocol mismatch | Dual read-only subagents (Consumer `fw_cache.py` vs Producer `ko_decompile_cache.py`) on your locally extracted `capture/` | Shared contract field-by-field sign-off |

> **Sudo discipline:** never ask for a password in chat or put it in CLI args, git commits, or PR logs. Pass `--sudo-file <private_temp_file>` (outside the repository) or `sudo -S -p '' ... < "$file"`.

---

## 3. Fast-Path Acceleration Rules (Keep Full Evidence Quality, Cut Serial Wait)

Never weaken E2/E3 rigor to go faster; instead eliminate serial round-trips and rework:

1. **Full-stack snapshot first (no onion-peeling reboots):** For multi-layer features (e.g. AirDrop = BLE + Wi-Fi/AWDL + Apple frameworks; Audio = ADSP + CoreAudio + HAL), run ONE unified cross-layer diagnostic (such as `scripts/diag_airdrop.py`) at the start so every broken layer surfaces upfront.
2. **Immediate multi-subsystem fan-out:** As soon as the initial snapshot flags `>= 2` suspect subsystems, investigate each subsystem in parallel (or Consumer `fw_cache.py` vs Producer `ko_decompile_cache.py`) rather than serially peeling one subsystem per reboot.
3. **Single-turn matrix probe for multi-knob A/B tests:** Whenever testing `>= 2` runtime knobs (e.g. `ps off`, `he off`, same-channel, `txmode=1`), bundle the entire ablation sweep into **one** script invocation that restores defaults and prints a structured comparison table.
4. **Evidence-sufficient stop rule:** Once an E3 A/B toggle proves a production path works cleanly, verify the chosen fix path's contract & stability rather than over-disassembling every secondary error code of the bypassed path.
5. **Pre-submit 30-second self-check + pipeline overlap:**
   - Before running the Skeptic review, mechanically verify every cited `file:line` and downgrade any post-fix-pending claim to `E2`.
   - While an independent Skeptic audits an E2/E3-evidenced report, prepare standalone Gate C unit tests or probe scripts so implementation starts immediately upon verdict.

---

## 4. Required Two-Role Workflow: Investigator → Adversarial Skeptic

To counter confirmation bias, separate **investigation** from **evidence review**:

1. **Investigator:**
   - Run reproducible captures under `out/daily-workload/<tag>/` (or `out/rca-<tag>/`).
   - Run `python3 scripts/daily_workload.py diff <base> <curr> --strict` whenever claiming a before/after difference.
   - Draft `rca_report.md` using the template in §5 (do not commit `out/`).
2. **Adversarial Skeptic (independent read-only reviewer / subagent with zero prior bias):**
   - Pass **only** `rca_report.md` and the cited artifact paths (not the investigator's narrative).
   - **Per-bug sharding for `>= 2` independent bugs:** Audit each independent bug/subsystem in parallel.
   - Audit these **4 mandatory questions**:
     1. *Metric truth:* Was the source code read for every derived/non-obvious metric cited?
     2. *Precondition parity:* Do baseline and comparison runs share identical `gpu_dcvs`, `gpu_ifpc`, `ddr_auto`, `freq_gov`, `no_sample`, `build_info`, and comparable active-window durations?
     3. *Accounting closure:* Do the sub-items sum to `≥ 80%` of the reported total? Are kernel UUIDs exact matches?
     4. *Correlation vs. causation:* Is any `E0`/`E1` claim falsely presented as `E2`/`E3` or paired with an unmeasured mW/ms claim?
   - **Tiered verdict gate:**
     - **`PASS`**: All 4 gates green → proceed directly to code fix.
     - **`PASS_WITH_NOTES`**: Root cause and fix plan are E2/E3-sound with only minor report-only edits (e.g. downgrade a pending-reboot sub-claim from `E3` to `E2`, adjust a `file:line`) → apply notes and proceed directly to code fix.
     - **`BLOCK`**: Invalid/unproven root cause, `E0`/`E1` promoted to `E2`/`E3`, accounting closure `< 80%`, mismatched preconditions/UUID, or unsafe fix contract → **must** fix evidence/plan and re-audit before editing production code.

### Copy-Paste Skeptic Prompt
```text
You are an independent read-only Adversarial Skeptic auditing an OPD2515 RCA report (or assigned Bug #N section).
Read ONLY <path/to/rca_report.md> and the evidence/source files it cites.
Do NOT edit any file or propose code fixes. Check these 4 mandatory gates:
1. Metric truth: verify the actual calculation in source code for every derived metric cited.
2. Precondition parity: confirm compared runs have identical gpu_dcvs/gpu_ifpc/ddr_auto/freq_gov/sample/build state and comparable active window lengths.
3. Accounting closure: confirm mutually exclusive parts explain >= 80% of the total and kernel symbolication UUIDs match exactly.
4. Correlation vs causation: flag any E0/E1 claim disguised as E2/E3, or any unmeasured quantitative savings claim.
Output one of:
- PASS
- PASS_WITH_NOTES (root cause & fix plan are E2/E3-sound; list exact minor report-only edits so the investigator can apply them and proceed without re-audit)
- BLOCK (substantive evidence gap, E0/E1 promoted to E2/E3, <80% closure, precondition/UUID mismatch, or unsafe fix; must re-audit)
Followed by a numbered list of concrete objections/notes with file:line or artifact evidence.
```

---

## 5. `rca_report.md` Template (Attach Key Summary to PR Description)

```markdown
# RCA Report — <symptom / tag>

- **Date / Build**: YYYY-MM-DD | `release=... sha=... built=...`
- **Artifacts**: `out/daily-workload/<tag>/` (local only, never commit `out/`)
- **Preconditions**: `freq_gov=`, `gpu_dcvs=`, `gpu_ifpc=`, `ddr_auto=`, `ddr_kbps=`, `idle_mode=`, `sample=`

## 1. Symptom & Active-Window Baseline
- Idle vs active window (exact `n` ticks and duration `s`, not diluted by trailing idle).

## 2. Accounting Closure Table
| Component / Thread / Knob | Measured Share | Total Reference | Closure % | Symbol / `file:line` (UUID verified) |
|---|---:|---:|---:|---|

## 3. Findings (E2/E3 Only)
- **[E2/E3]** <claim> — exact numbers, artifact link, `file:line`.

## 4. Excluded Hypotheses & Corrected Misreads
- <hypothesis> — why excluded (exact measurement/source line).

## 5. Open Gaps (Unmeasured / E0–E1)
- <gap> — what exact experiment or hot-toggle is required to reach E2/E3.
```
