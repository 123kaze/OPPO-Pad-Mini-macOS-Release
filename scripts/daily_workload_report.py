#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Markdown summary, regression diff, and self-contained interactive HTML report
generator for OPD2515 daily-usage automated workload runs (zero third-party deps).
"""
from __future__ import annotations

import html
import json
from typing import Any


def _fmt(v: Any, suffix: str = "", digits: int = 1) -> str:
    if v is None:
        return "-"
    if isinstance(v, float):
        return f"{v:.{digits}f}{suffix}"
    return f"{v}{suffix}"


def _fmt_range(d: dict[str, Any] | None, suffix: str = "", digits: int = 1) -> str:
    if not d or d.get("mean") is None:
        return "-"
    return f"{_fmt(d.get('mean'), '', digits)} / {_fmt(d.get('max'), '', digits)}{suffix}"


def render_summary_md(report: dict[str, Any]) -> str:
    meta = report.get("meta") or {}
    inv = meta.get("invariants") or {}
    phases = report.get("phases") or []
    findings = report.get("findings") or []
    spikes = report.get("spikes") or []

    lines: list[str] = []
    lines.append(f"# OPD2515 日常负载自动化监控摘要 — `{meta.get('tag', 'run')}`")
    lines.append("")
    lines.append(
        f"- **模式/场景**: `{meta.get('mode', '-')}` / `{meta.get('scenario', '-')}` | "
        f"**开始**: `{meta.get('started_utc', '-')}` | "
        f"**时长**: `{meta.get('duration_s', 0)}s` | "
        f"**采样**: `{meta.get('sample_count', 0)}` (interval `{meta.get('interval_s', '-')}s`)"
    )
    lines.append(f"- **构建基线**: `{meta.get('build_info', 'unknown')}`")
    if meta.get("preconditions"):
        pre_s = " ".join(f"{k}={v}" for k, v in sorted(meta["preconditions"].items()))
        lines.append(f"- **前置条件**: `{pre_s}`")
    batt_iso = meta.get("battery_isolation") or {}
    batt_susp = meta.get("batt_suspend") or {}
    if batt_iso.get("total_ticks", 0) > 0:
        b_req = bool(batt_susp.get("requested"))
        if batt_iso.get("all_pure_battery"):
            b_status = "PASS"
        elif b_req or batt_iso.get("mixed_chg_susp"):
            b_status = "FAIL"
        else:
            b_status = "OFF"
        b_mode = f"on (renewals={batt_susp.get('renewals', 0)})" if b_req else "off"
        lines.append(
            f"- **纯电池隔离**: `{b_status}` (`chg_susp=1`: `{batt_iso.get('chg_susp_ticks')}/{batt_iso.get('total_ticks')}`, "
            f"`usb_in_mw=0`: `{batt_iso.get('usb_zero_ticks')}/{batt_iso.get('total_ticks')}`, "
            f"`max_usb_in_mw={batt_iso.get('max_usb_in_mw')} mW`, `batt_suspend={b_mode}`)"
        )
    ok_label = "PASS" if inv.get("ok", True) else "FAIL"
    pm_d = inv.get("pm_idle_delta") or {}
    ui_skip_s = f"{pm_d['ui_skip_of_wfi_pct']}%" if "ui_skip_of_wfi_pct" in pm_d else "-"
    lines.append(
        f"- **稳定性总账**: `{ok_label}` | `smmu_err_delta={inv.get('smmu_err_delta', 0)}` | "
        f"`new_ips={inv.get('new_ips', 0)}` | `pid_drift={inv.get('pid_drift') or '{}'}` | "
        f"`touch_mode={inv.get('touch_mode')}` | `ui_skip/wfi={ui_skip_s}` | `spikes={len(spikes)}`"
    )
    if inv.get("thermal_gov_end"):
        tg = inv["thermal_gov_end"]
        lines.append(
            f"- **温控治理**: `gov={tg.get('gov')}` `press={tg.get('pressure')}(d={tg.get('die_pressure')},s={tg.get('shell_pressure')})` "
            f"`shell={tg.get('shell_c')}°C` `peak_die={tg.get('peak_die_c')}°C` "
            f"`ceil=d0:{tg.get('ceil_d0')}/{tg.get('ceil_d0_max')} d1:{tg.get('ceil_d1')}/{tg.get('ceil_d1_max')}`"
        )
    if inv.get("wifi_delta"):
        wd = inv["wifi_delta"]
        lines.append(
            f"- **Wi-Fi 增量**: `scan={wd.get('scan', 0)}` `dbglog(0x1d011)={wd.get('dbglog_0x1d011', 0)}` "
            f"`tx={wd.get('tx', 0)}` `rx={wd.get('rx', 0)}`"
        )
    if meta.get("assertions_summary", {}).get("owners"):
        lines.append(f"- **休眠阻止锁**: `{', '.join(meta['assertions_summary']['owners'][:6])}`")

    lines.append("")
    lines.append("## 自动根因归因结论")
    if not findings:
        lines.append("- 未命中明显温升/算力/稳定性异常规则。")
    else:
        for f in findings[:12]:
            lines.append(
                f"- **[{f['severity']}] {f['title']}** (`{f['code']}`, phase=`{f['phase']}`)"
                f" — {f['evidence']}。建议：{f['suggestion']}"
            )

    lines.append("")
    lines.append("## 分阶段指标总览 (mean / max)")
    lines.append(
        "| 阶段 | 时长 | TSENS °C | 斜率 °C/m | 估算总功耗 mW | Perf MHz | Prime MHz | GPU MHz | GPU% | IFPC% | C4% | `kernel_task`% | Swap/s | MemFree min |"
    )
    lines.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|")
    for p in phases:
        lines.append(
            f"| `{p['name']}` | {p.get('duration_s', 0):.0f}s | "
            f"{_fmt_range(p.get('tsens_max_c'))} | "
            f"{_fmt(p.get('tsens_slope_c_per_min'))} | "
            f"{_fmt_range(p.get('est_total_mw'), digits=0)} | "
            f"{_fmt_range(p.get('cpu_perf_mhz'), digits=0)} | "
            f"{_fmt_range(p.get('cpu_prime_mhz'), digits=0)} | "
            f"{_fmt_range(p.get('gpu_mhz'), digits=0)} | "
            f"{_fmt_range(p.get('gpu_busy_pct'), digits=0)} | "
            f"{_fmt((p.get('gpu_ifpc_pct') or {}).get('mean'), digits=0)} | "
            f"{_fmt((p.get('c4_pct') or {}).get('mean'), digits=0)} | "
            f"{_fmt_range(p.get('kernel_task_cpu_pct'))} | "
            f"{_fmt((p.get('swaps_per_s') or {}).get('mean'))} | "
            f"{_fmt((p.get('mem_free_pct') or {}).get('min'), '%', 0)} |"
        )

    # App launch breakdown (if any)
    launches = [p for p in phases if (p.get("extra") or {}).get("launch")]
    if launches:
        lines.append("")
        lines.append("## 应用打开耗时与进程树变化")
        lines.append("| 阶段 | 应用 | 模式 | 进程出现 | 前台激活 | 首帧变化 | 视觉稳定 | 进程数变化 | RSS 变化 MB |")
        lines.append("|---|---|---|---:|---:|---:|---:|---:|---:|")
        for p in launches:
            lc = p["extra"]["launch"]
            lines.append(
                f"| `{p['name']}` | `{lc.get('app')}` | `{lc.get('mode', '-')}` | "
                f"{_fmt(lc.get('spawn_ms'), 'ms', 0)} | "
                f"{_fmt(lc.get('frontmost_ms'), 'ms', 0)} | "
                f"{_fmt(lc.get('first_frame_ms'), 'ms', 0)} | "
                f"{_fmt(lc.get('settle_ms'), 'ms', 0)} | "
                f"{lc.get('procs_before', 0)}→{lc.get('procs_after', 0)} | "
                f"{_fmt(lc.get('rss_before_mb'), '', 0)}→{_fmt(lc.get('rss_after_mb'), '', 0)} |"
            )

    # Top app trees per phase
    lines.append("")
    lines.append("## 各阶段 Top 应用进程树 (含子进程角色)")
    for p in phases:
        apps = (p.get("top_apps") or [])[:4]
        if not apps:
            continue
        desc = "; ".join(
            f"**{a['app']}** {a['mean_cpu_pct']:.1f}% (pk {a['max_cpu_pct']:.0f}%, {a['mean_rss_mb']:.0f}MB, {a['max_procs']}p"
            + (
                f", roles={','.join(f'{rk}:{rv}%' for rk, rv in a['hot_roles'].items())}"
                if a.get("hot_roles")
                else ""
            )
            + ")"
            for a in apps
        )
        lines.append(f"- `{p['name']}`: {desc}")

    # Spikes
    if spikes:
        lines.append("")
        lines.append("## 异常/尖峰黑匣子触发记录")
        for sp in spikes[:10]:
            lines.append(
                f"- `#{sp['index']}` t=+{sp.get('rel_s', 0):.1f}s phase=`{sp.get('phase')}` "
                f"reason=`{sp.get('reason')}` → `{sp.get('dir')}`"
            )

    lines.append("")
    lines.append("> 交互式多轴曲线见同目录 `report.html`；原始采样流见 `ticks.jsonl`；200ms 内核轨迹见 `sys_trace_*.json`。")
    return "\n".join(lines) + "\n"


def render_diff_md(diff: dict[str, Any]) -> str:
    comparable = diff.get("comparable", True)
    status = "COMPARABLE" if comparable else "NOT COMPARABLE (前置状态不一致)"
    lines = [
        f"# OPD2515 日常负载回归对比: `{diff.get('base_tag')}` → `{diff.get('curr_tag')}`",
        "",
        f"- **Baseline**: `{diff.get('base_build')}`",
        f"- **Current**: `{diff.get('curr_build')}`",
        f"- **可比性门禁**: `{status}`",
        "",
    ]
    warnings = diff.get("warnings") or []
    if warnings:
        lines.append("## 前置状态与可比性警告")
        for w in warnings:
            lines.append(f"- **[{w['severity']}]** (`{w['code']}`) {w['message']}")
        bp = (diff.get("preconditions") or {}).get("base") or {}
        cp = (diff.get("preconditions") or {}).get("curr") or {}
        all_keys = sorted(set(bp.keys()) | set(cp.keys()))
        diff_keys = [k for k in all_keys if bp.get(k) != cp.get(k)]
        if diff_keys:
            lines.append("")
            lines.append("| 前置项 | Baseline | Current |")
            lines.append("|---|---:|---:|")
            for k in diff_keys:
                lines.append(f"| `{k}` | `{bp.get(k, '-')}` | `{cp.get(k, '-')}` |")
        lines.append("")

    for pd in diff.get("phases") or []:
        dur = pd.get("duration_s") or {}
        dur_tag = ""
        if dur.get("base") is not None and dur.get("curr") is not None:
            dur_tag = f" ({dur['base']:.0f}s vs {dur['curr']:.0f}s)"
        lines.append(f"## 阶段 `{pd['phase']}`{dur_tag}")
        if not pd["in_base"]:
            lines.append("- *(仅存在于 Current)*")
        elif not pd["in_curr"]:
            lines.append("- *(仅存在于 Baseline)*")
        lines.append("| 指标 | Baseline | Current | Delta |")
        lines.append("|---|---:|---:|---:|")
        for k, v in (pd.get("metrics") or {}).items():
            d = v["delta"]
            ds = f"{d:+.2f}" if d is not None else "-"
            lines.append(f"| `{k}` | {_fmt(v['base'])} | {_fmt(v['curr'])} | `{ds}` |")
        lines.append("")
    return "\n".join(lines) + "\n"


def render_kernel_profile_md(profile: dict[str, Any]) -> str:
    """Render E2-ready kernel_task per-thread CPU & symbolicated spindump report."""
    ti = profile.get("taskinfo") or {}
    sym = profile.get("symbolication") or {}
    closure_ok = "PASS (≥80% E2 闭合)" if ti.get("closed_80pct") else "INCOMPLETE (<80%，需继续下钻)"
    uuid_status = sym.get("status", "skipped")
    lines = [
        f"# OPD2515 内核态 (`kernel_task`) 逐线程剖析报告 — `{profile.get('tag', 'profile')}`",
        "",
        f"- **采样窗口**: `{ti.get('elapsed_s', 0)}s` | **非 idle 线程合计**: **`{ti.get('total_non_idle_cpu_pct', 0):.2f}%` CPU** (`+{ti.get('total_non_idle_delta_s', 0):.3f}s` / 累计 `{ti.get('total_non_idle_cum_s', 0):.2f}s`)",
        f"- **线程数**: total `{ti.get('total_threads', 0)}` (idle `{ti.get('idle_threads', 0)}`, non-idle `{ti.get('non_idle_threads', 0)}`)",
        f"- **会计闭合门禁**: `{closure_ok}` — Top-5 覆盖 **`{ti.get('top5_closure_delta_pct', 0)}%`** / Top-N 覆盖 **`{ti.get('topn_closure_delta_pct', 0)}%`** (累计 `{ti.get('topn_closure_cum_pct', 0)}%`)",
        f"- **符号化校验**: `{uuid_status}` | runtime UUID=`{sym.get('runtime_uuid') or '-'}` | local UUID=`{sym.get('local_uuid') or '-'}` | binary=`{sym.get('macho_path') or '-'}`",
        "",
        "## 非 idle 内核线程排行（按窗口增量 CPU 降序）",
        "| TID | 线程名 | 实时 CPU% | 占总量% | 累计 CPU(s) | 占累计% | 热点栈帧（优先 `running`） |",
        "|---|---|---:|---:|---:|---:|---|",
    ]
    sd_threads = (profile.get("spindump") or {}).get("threads") or {}
    resolved = sym.get("resolved") or {}
    for r in ti.get("threads") or []:
        tid = r["tid"]
        sd = sd_threads.get(tid) or {}
        frames = sd.get("frames") or []
        f_parts = []
        for fr in frames[:3]:
            off = fr["offset"]
            label = resolved.get(str(off)) or resolved.get(off) or f"__kernel__+{hex(off)}"
            # Shorten verbose C++ anonymous namespace prefix for table readability
            label = label.replace("(anonymous namespace)::", "")
            if len(label) > 90:
                label = label[:87] + "..."
            tag = "RUN" if fr.get("state") == "running" else "stk"
            f_parts.append(f"`{tag}:{fr['samples']}` {label}")
        f_str = "<br>".join(f_parts) if f_parts else "-"
        lines.append(
            f"| `{tid}` | `{r['name']}` | **{r['cpu_pct']:.2f}%** | {r['share_of_delta_pct']:.1f}% | "
            f"{r['cum_s']:.2f} | {r['share_of_cum_pct']:.1f}% | {f_str} |"
        )
    if profile.get("powermetrics_head"):
        lines.extend(["", "## `powermetrics` 摘要（前 25 行）", "```text", profile["powermetrics_head"].strip(), "```"])
    lines.append("")
    return "\n".join(lines)


def _compact_chart_payload(ticks: list[dict[str, Any]], report: dict[str, Any]) -> dict[str, Any]:
    if not ticks:
        return {"t": [], "phase": [], "series": {}, "apps": {}, "spikes": [], "phases": []}
    t0 = ticks[0]["host_ts"]
    t = [round(tk["host_ts"] - t0, 1) for tk in ticks]
    phase = [tk.get("phase", "") for tk in ticks]

    def col(fn):
        return [fn(tk) for tk in ticks]

    # Pick top 5 non-collector apps across the entire run
    app_totals: dict[str, float] = {}
    for tk in ticks:
        for g in tk.get("app_trees") or []:
            nm = g["app"]
            if nm in ("top", "ps", "sh", "awk", "sshd-session", "sshd", "opd-hw-check"):
                continue
            app_totals[nm] = app_totals.get(nm, 0.0) + float(g["cpu_pct"])
    top_app_names = [k for k, _ in sorted(app_totals.items(), key=lambda kv: kv[1], reverse=True)[:5]]
    apps_series: dict[str, list[float]] = {nm: [] for nm in top_app_names}
    for tk in ticks:
        m = {g["app"]: g["cpu_pct"] for g in (tk.get("app_trees") or [])}
        for nm in top_app_names:
            apps_series[nm].append(round(float(m.get(nm, 0.0)), 1))

    series = {
        "tsens_max": col(lambda x: (x.get("thermal") or {}).get("max_c")),
        "z_perf": col(lambda x: ((x.get("thermal") or {}).get("zones_c") or {}).get("perf")),
        "z_prime": col(lambda x: ((x.get("thermal") or {}).get("zones_c") or {}).get("prime")),
        "z_gpu": col(lambda x: ((x.get("thermal") or {}).get("zones_c") or {}).get("gpu")),
        "bat_c": col(lambda x: (x.get("thermal") or {}).get("bat_c")),
        "est_mw": col(lambda x: (x.get("power") or {}).get("est_total_mw")),
        "usb_mw": col(lambda x: (x.get("power") or {}).get("usb_in_mw")),
        "bat_mw": col(lambda x: (x.get("power") or {}).get("bat_sys_mw")),
        "perf_mhz": col(lambda x: (x.get("cpu") or {}).get("perf_mhz")),
        "prime_mhz": col(lambda x: (x.get("cpu") or {}).get("prime_mhz")),
        "gpu_mhz": col(lambda x: (x.get("gpu") or {}).get("mhz")),
        "gpu_busy": col(lambda x: (x.get("gpu") or {}).get("busy_pct")),
        "ifpc": col(lambda x: (x.get("gpu") or {}).get("ifpc_pct")),
        "c4": col(lambda x: (x.get("cpu") or {}).get("c4_pct")),
        "kt_cpu": col(lambda x: (x.get("kernel_task") or {}).get("cpu_pct")),
        "swaps_s": col(lambda x: (x.get("deltas") or {}).get("swaps_per_s")),
        "mem_free": col(lambda x: x.get("mem_free_pct")),
        "cmprs_mb": col(lambda x: (x.get("top_header") or {}).get("mem_compressor_mb")),
        "frontmost": col(lambda x: x.get("frontmost", "")),
    }

    phase_bands = []
    for p in report.get("phases") or []:
        if p.get("samples", 0) > 0:
            phase_bands.append(
                {
                    "name": p["name"],
                    "x0": round(p["start_ts"] - t0, 1),
                    "x1": round(p["end_ts"] - t0, 1),
                }
            )
    spikes = [
        {"x": round(sp.get("rel_s", 0.0), 1), "reason": sp.get("reason", ""), "idx": sp.get("index")}
        for sp in (report.get("spikes") or [])
    ]
    return {
        "t": t,
        "phase": phase,
        "series": series,
        "apps": apps_series,
        "phases": phase_bands,
        "spikes": spikes,
    }


def render_report_html(report: dict[str, Any], ticks: list[dict[str, Any]]) -> str:
    meta = report.get("meta") or {}
    inv = meta.get("invariants") or {}
    findings = report.get("findings") or []
    phases = report.get("phases") or []
    payload = _compact_chart_payload(ticks, report)
    payload_json = json.dumps(payload, ensure_ascii=False).replace("</", "<\\/")

    title = html.escape(f"OPD2515 Workload Report — {meta.get('tag', 'run')}")
    ok_cls = "ok" if inv.get("ok", True) else "bad"
    ok_txt = "PASS" if inv.get("ok", True) else "FAIL"

    findings_html = ""
    if not findings:
        findings_html = '<div class="empty">未命中异常归因规则。</div>'
    else:
        for f in findings:
            sev = html.escape(f["severity"])
            findings_html += (
                f'<div class="finding sev-{sev}">'
                f'<div class="f-head"><span class="badge {sev}">{sev}</span>'
                f'<strong>{html.escape(f["title"])}</strong>'
                f'<span class="mut"><code>{html.escape(f["code"])}</code> · {html.escape(f["phase"])}</span></div>'
                f'<div class="f-ev">{html.escape(f["evidence"])}</div>'
                f'<div class="f-sug">建议：{html.escape(f["suggestion"])}</div>'
                f"</div>"
            )

    phase_rows = ""
    for p in phases:
        apps_s = ", ".join(f"{a['app']} {a['mean_cpu_pct']:.0f}%" for a in (p.get("top_apps") or [])[:3])
        phase_rows += (
            f"<tr><td><code>{html.escape(p['name'])}</code></td>"
            f"<td>{p.get('duration_s', 0):.0f}s</td>"
            f"<td>{html.escape(_fmt_range(p.get('tsens_max_c')))}</td>"
            f"<td>{html.escape(_fmt(p.get('tsens_slope_c_per_min')))}</td>"
            f"<td>{html.escape(_fmt_range(p.get('est_total_mw'), digits=0))}</td>"
            f"<td>{html.escape(_fmt_range(p.get('cpu_perf_mhz'), digits=0))}</td>"
            f"<td>{html.escape(_fmt_range(p.get('cpu_prime_mhz'), digits=0))}</td>"
            f"<td>{html.escape(_fmt_range(p.get('gpu_busy_pct'), digits=0))}</td>"
            f"<td>{html.escape(_fmt((p.get('gpu_ifpc_pct') or {}).get('mean'), digits=0))}</td>"
            f"<td>{html.escape(_fmt((p.get('c4_pct') or {}).get('mean'), digits=0))}</td>"
            f"<td>{html.escape(_fmt_range(p.get('kernel_task_cpu_pct')))}</td>"
            f"<td>{html.escape(_fmt((p.get('mem_free_pct') or {}).get('min'), '%', 0))}</td>"
            f"<td>{html.escape(apps_s)}</td></tr>"
        )

    return f"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8"/>
<title>{title}</title>
<style>
  :root {{ color-scheme: light dark; --bg:#0e1116; --card:#171c24; --fg:#ecf0f6; --mut:#8c96a8; --bd:#283040; }}
  @media (prefers-color-scheme: light) {{ :root {{ --bg:#f4f6fa; --card:#ffffff; --fg:#141820; --mut:#5c6577; --bd:#dce2ec; }} }}
  * {{ box-sizing: border-box; }}
  body {{ margin:0; font:13px/1.5 -apple-system,BlinkMacSystemFont,"SF Pro Text",sans-serif; background:var(--bg); color:var(--fg); }}
  header {{ padding:14px 20px; border-bottom:1px solid var(--bd); display:flex; flex-wrap:wrap; gap:10px; align-items:center; }}
  header h1 {{ margin:0; font-size:17px; }}
  .pill {{ padding:3px 10px; border-radius:99px; border:1px solid var(--bd); background:var(--card); font-size:12px; }}
  .pill.ok {{ border-color:#2ecc71; color:#2ecc71; font-weight:600; }}
  .pill.bad {{ border-color:#e74c3c; color:#e74c3c; font-weight:700; }}
  .wrap {{ padding:16px 20px; max-width:1520px; margin:0 auto; }}
  .grid {{ display:grid; grid-template-columns:repeat(auto-fit, minmax(460px, 1fr)); gap:14px; margin-bottom:16px; }}
  .card {{ background:var(--card); border:1px solid var(--bd); border-radius:12px; padding:12px 14px; }}
  .card h2 {{ margin:0 0 8px; font-size:13px; display:flex; justify-content:space-between; align-items:center; }}
  .mut {{ color:var(--mut); font-size:12px; }}
  canvas {{ width:100%; height:190px; display:block; cursor:crosshair; }}
  .legend {{ display:flex; flex-wrap:wrap; gap:10px; font-size:11px; color:var(--mut); margin-top:4px; }}
  .leg {{ display:inline-flex; align-items:center; gap:4px; }}
  .sw {{ width:10px; height:3px; border-radius:2px; display:inline-block; }}
  table {{ width:100%; border-collapse:collapse; font-size:12px; }}
  th, td {{ text-align:left; padding:6px 8px; border-bottom:1px solid var(--bd); font-variant-numeric:tabular-nums; }}
  th {{ color:var(--mut); font-weight:600; }}
  .finding {{ padding:9px 12px; border:1px solid var(--bd); border-left:4px solid var(--bd); border-radius:8px; margin-bottom:8px; }}
  .sev-P0 {{ border-left-color:#e74c3c; }} .sev-P1 {{ border-left-color:#f39c12; }}
  .sev-P2 {{ border-left-color:#3498db; }} .sev-INFO {{ border-left-color:#7f8c8d; }}
  .f-head {{ display:flex; flex-wrap:wrap; gap:8px; align-items:center; }}
  .badge {{ padding:1px 6px; border-radius:4px; font-size:11px; font-weight:700; color:#fff; }}
  .badge.P0 {{ background:#e74c3c; }} .badge.P1 {{ background:#e67e22; }}
  .badge.P2 {{ background:#2980b9; }} .badge.INFO {{ background:#7f8c8d; }}
  .f-ev {{ font-family:ui-monospace,SFMono-Regular,Menlo,monospace; font-size:11.5px; margin-top:3px; word-break:break-all; }}
  .f-sug {{ color:var(--mut); font-size:12px; margin-top:2px; }}
  #tooltip {{ position:fixed; pointer-events:none; background:rgba(15,18,24,0.92); color:#fff; padding:6px 9px; border-radius:6px; font-size:11.5px; display:none; z-index:99; max-width:340px; white-space:pre-line; border:1px solid #3a455a; }}
</style>
</head>
<body>
<header>
  <h1>{title}</h1>
  <span class="pill {ok_cls}">{ok_txt}</span>
  <span class="pill">{html.escape(str(meta.get('mode','-')))} / {html.escape(str(meta.get('scenario','-')))}</span>
  <span class="pill">{meta.get('duration_s',0)}s · {meta.get('sample_count',0)} ticks</span>
  <span class="pill">spikes: {len(report.get('spikes') or [])}</span>
  <span class="mut">{html.escape(str(meta.get('build_info','')))}</span>
</header>
<div class="wrap">
  <div class="card" style="margin-bottom:14px">
    <h2><span>自动根因归因结论 ({len(findings)})</span></h2>
    {findings_html}
  </div>
  <div class="grid">
    <div class="card"><h2><span>温度 (°C)</span><span class="mut">红线 75/88°C</span></h2><canvas id="cTemp"></canvas><div id="lTemp" class="legend"></div></div>
    <div class="card"><h2><span>估算功耗 (mW)</span><span class="mut">USB + 电池净输出</span></h2><canvas id="cPwr"></canvas><div id="lPwr" class="legend"></div></div>
    <div class="card"><h2><span>CPU / GPU 频率 (MHz)</span></h2><canvas id="cClk"></canvas><div id="lClk" class="legend"></div></div>
    <div class="card"><h2><span>GPU 利用率 / IFPC / C4 (%)</span></h2><canvas id="cUtil"></canvas><div id="lUtil" class="legend"></div></div>
    <div class="card"><h2><span>kernel_task 与 Top 应用进程树 CPU (%)</span></h2><canvas id="cApps"></canvas><div id="lApps" class="legend"></div></div>
    <div class="card"><h2><span>内存可用率 (%) &amp; 压缩器 (MB)</span></h2><canvas id="cMem"></canvas><div id="lMem" class="legend"></div></div>
  </div>
  <div class="card">
    <h2><span>分阶段统计 (mean / max)</span></h2>
    <div style="overflow-x:auto">
      <table>
        <thead><tr><th>阶段</th><th>时长</th><th>TSENS °C</th><th>斜率 °C/m</th><th>估算功耗 mW</th><th>Perf MHz</th><th>Prime MHz</th><th>GPU%</th><th>IFPC%</th><th>C4%</th><th>kernel_task%</th><th>MemFree</th><th>Top 应用</th></tr></thead>
        <tbody>{phase_rows}</tbody>
      </table>
    </div>
  </div>
</div>
<div id="tooltip"></div>
<script>
const D = {payload_json};
const PAL = ['#e74c3c','#f39c12','#3498db','#2ecc71','#9b59b6','#1abc9c','#e84393','#00cec9'];
const BANDS = ['rgba(52,152,219,0.08)','rgba(46,204,113,0.08)','rgba(155,89,182,0.08)','rgba(241,196,15,0.08)'];
const tip = document.getElementById('tooltip');

function renderChart(cvId, legId, defs, refs=[]) {{
  const cv = document.getElementById(cvId);
  const leg = document.getElementById(legId);
  const dpr = window.devicePixelRatio || 1;
  const w = cv.clientWidth || 460, h = cv.clientHeight || 190;
  cv.width = w * dpr; cv.height = h * dpr;
  const ctx = cv.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  const padL = 42, padR = 10, padT = 10, padB = 20;
  const pw = w - padL - padR, ph = h - padT - padB;
  const t = D.t;
  if (!t.length) {{ ctx.fillStyle = '#888'; ctx.fillText('无采样数据', padL + 10, h/2); return; }}
  const tMax = Math.max(t[t.length-1], 1);
  let yMin = Infinity, yMax = -Infinity;
  for (const s of defs) for (const v of s.data) if (v !== null && v !== undefined) {{ if (v < yMin) yMin = v; if (v > yMax) yMax = v; }}
  for (const r of refs) {{ if (r.y > yMax) yMax = r.y; }}
  if (!isFinite(yMin)) {{ yMin = 0; yMax = 10; }}
  yMin = Math.min(yMin, 0);
  yMax = Math.max(yMax * 1.08, yMin + 1);
  const sx = x => padL + (x / tMax) * pw;
  const sy = y => padT + ph - ((y - yMin) / (yMax - yMin)) * ph;

  // Phase bands
  D.phases.forEach((b, i) => {{
    const x0 = sx(b.x0), x1 = sx(b.x1);
    ctx.fillStyle = BANDS[i % BANDS.length];
    ctx.fillRect(x0, padT, Math.max(1, x1 - x0), ph);
  }});

  // Grid & axes
  ctx.strokeStyle = 'rgba(140,150,168,0.2)'; ctx.lineWidth = 1;
  ctx.fillStyle = '#8c96a8'; ctx.font = '10px -apple-system,sans-serif';
  for (let i = 0; i <= 4; i++) {{
    const v = yMin + (yMax - yMin) * (i / 4);
    const y = sy(v);
    ctx.beginPath(); ctx.moveTo(padL, y); ctx.lineTo(w - padR, y); ctx.stroke();
    ctx.fillText(Math.round(v), 4, y + 3);
  }}
  ctx.fillText('0s', padL, h - 5);
  ctx.fillText(Math.round(tMax/2)+'s', padL + pw/2 - 10, h - 5);
  ctx.fillText(Math.round(tMax)+'s', w - padR - 24, h - 5);

  // Refs
  for (const r of refs) {{
    ctx.strokeStyle = r.color || 'rgba(231,76,60,0.5)';
    ctx.setLineDash([4,3]);
    ctx.beginPath(); ctx.moveTo(padL, sy(r.y)); ctx.lineTo(w - padR, sy(r.y)); ctx.stroke();
    ctx.setLineDash([]);
  }}

  // Spike vertical lines
  for (const sp of D.spikes) {{
    const x = sx(sp.x);
    ctx.strokeStyle = 'rgba(231,76,60,0.8)';
    ctx.beginPath(); ctx.moveTo(x, padT); ctx.lineTo(x, padT + ph); ctx.stroke();
  }}

  // Series
  for (const s of defs) {{
    ctx.strokeStyle = s.color; ctx.lineWidth = 1.7; ctx.beginPath();
    let started = false;
    for (let i = 0; i < t.length; i++) {{
      const v = s.data[i];
      if (v === null || v === undefined) {{ started = false; continue; }}
      const x = sx(t[i]), y = sy(v);
      if (!started) {{ ctx.moveTo(x, y); started = true; }} else ctx.lineTo(x, y);
    }}
    ctx.stroke();
  }}

  leg.innerHTML = defs.map(s => `<span class="leg"><span class="sw" style="background:${{s.color}}"></span>${{s.name}}</span>`).join('');

  cv.onmousemove = ev => {{
    const rect = cv.getBoundingClientRect();
    const mx = ev.clientX - rect.left;
    const ratio = Math.max(0, Math.min(1, (mx - padL) / pw));
    const targetT = ratio * tMax;
    let best = 0;
    for (let i = 1; i < t.length; i++) if (Math.abs(t[i] - targetT) < Math.abs(t[best] - targetT)) best = i;
    const lines = [`t=${{t[best]}}s · phase=${{D.phase[best]}} · front=${{D.series.frontmost[best]||'-'}}`];
    for (const s of defs) lines.push(`${{s.name}}: ${{s.data[best] ?? '-'}}`);
    tip.textContent = lines.join('\\n');
    tip.style.display = 'block';
    tip.style.left = Math.min(window.innerWidth - 320, ev.clientX + 12) + 'px';
    tip.style.top = Math.max(8, ev.clientY - 10) + 'px';
  }};
  cv.onmouseleave = () => {{ tip.style.display = 'none'; }};
}}

function drawAll() {{
  const S = D.series;
  renderChart('cTemp', 'lTemp', [
    {{name:'TSENS max', color:'#e74c3c', data:S.tsens_max}},
    {{name:'perf', color:'#f39c12', data:S.z_perf}},
    {{name:'prime', color:'#9b59b6', data:S.z_prime}},
    {{name:'gpu', color:'#1abc9c', data:S.z_gpu}},
    {{name:'bat_c', color:'#3498db', data:S.bat_c}},
  ], [{{y:75,color:'rgba(243,156,18,0.55)'}}, {{y:88,color:'rgba(231,76,60,0.65)'}}]);

  renderChart('cPwr', 'lPwr', [
    {{name:'est total', color:'#2ecc71', data:S.est_mw}},
    {{name:'USB in', color:'#3498db', data:S.usb_mw}},
    {{name:'BAT net', color:'#e67e22', data:S.bat_mw}},
  ], [{{y:4000,color:'rgba(46,204,113,0.45)'}}]);

  renderChart('cClk', 'lClk', [
    {{name:'Perf MHz', color:'#3498db', data:S.perf_mhz}},
    {{name:'Prime MHz', color:'#9b59b6', data:S.prime_mhz}},
    {{name:'GPU MHz', color:'#1abc9c', data:S.gpu_mhz}},
  ]);

  renderChart('cUtil', 'lUtil', [
    {{name:'GPU busy%', color:'#e74c3c', data:S.gpu_busy}},
    {{name:'IFPC%', color:'#1abc9c', data:S.ifpc}},
    {{name:'C4%', color:'#2ecc71', data:S.c4}},
    {{name:'swaps/s', color:'#f39c12', data:S.swaps_s}},
  ]);

  const appDefs = [{{name:'kernel_task', color:'#e74c3c', data:S.kt_cpu}}];
  let ci = 1;
  for (const [k, arr] of Object.entries(D.apps || {{}})) {{
    appDefs.push({{name:k, color:PAL[ci++ % PAL.length], data:arr}});
  }}
  renderChart('cApps', 'lApps', appDefs);

  renderChart('cMem', 'lMem', [
    {{name:'MemFree %', color:'#2ecc71', data:S.mem_free}},
    {{name:'Compressor MB/10', color:'#e67e22', data:S.cmprs_mb.map(v => v===null?null:Math.round(v/10))}},
  ]);
}}
window.addEventListener('resize', drawAll);
drawAll();
</script>
</body>
</html>
"""
