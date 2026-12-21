#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host-side unit tests for the OPD2515 daily workload testing framework."""
from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = ROOT_DIR / "scripts"
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

from daily_workload_lib import (  # noqa: E402
    SpikeConfig,
    SpikeDetector,
    aggregate_app_trees,
    compute_kernel_thread_deltas,
    diagnose_run,
    diff_pm_idle,
    diff_runs,
    estimate_power_mw,
    evaluate_battery_isolation,
    extract_preconditions,
    load_scenario,
    parse_agx_rtnc,
    parse_assertions_summary,
    parse_colorspace_status,
    parse_ddr_status,
    parse_fb_idle_fps,
    parse_fb_perf,
    parse_gpu_idle_util,
    parse_gpu_ifpc_status,
    parse_gpu_status,
    parse_lsappinfo_block,
    parse_netstat_en0,
    parse_pm_idle,
    parse_ps_lines,
    parse_spindump_kernel,
    parse_sys_snap,
    parse_sys_trace,
    parse_taskinfo_threads,
    parse_thermal_gov,
    parse_tick_block,
    parse_top_frame,
    parse_vm_stat,
    parse_wifi_status,
    summarize_phase,
)
import daily_workload as dw_mod  # noqa: E402
from daily_workload_report import (  # noqa: E402
    render_diff_md,
    render_kernel_profile_md,
    render_report_html,
    render_summary_md,
)


SAMPLE_TOP = """\
Processes: 412 total, 2 running, 410 sleeping, 1890 threads
Load Avg: 1.65, 2.39, 4.56
CPU usage: 13.19% user, 0.0% sys, 86.80% idle
PhysMem: 10G used (4131M wired, 1027M compressor), 461M unused.
VM: 231T vsize, 0B framework vsize, 0(0) swapins, 2(0) swapouts.
Networks: packets: 5/4357B in, 9/4678B out.
Disks: 0/0B read, 2/8192B written.

PID   COMMAND          %CPU TIME     CSW   IDLEW POWER MEM    CMPRS
0     kernel_task      48.4 10:04.37 15547 2446  0.0   -136K  0B
1471  Electron         5.4  01:30.50 662   104   7.4   86016B 0B
1495  SampleApp Helper 22.5 00:45.10 900   300   25.0  4M     1M
199   WindowServer     1.8  01:51.69 679   219   6.2   0B     0B
"""

SAMPLE_PS = """\
  199     1   1.3 151908   1:49.93 /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer -daemon
 1471     1   5.4 245944   1:24.20 /Applications/SampleApp.app/Contents/MacOS/Electron
 1476  1471   0.0  85496   0:02.64 /Applications/SampleApp.app/Contents/Frameworks/SampleApp Helper (GPU).app/Contents/MacOS/SampleApp Helper (GPU) --type=gpu-process
 1495  1471  10.0 272788   0:18.13 /Applications/SampleApp.app/Contents/Frameworks/SampleApp Helper (Renderer).app/Contents/MacOS/SampleApp Helper (Renderer) --type=renderer
 1496  1471   0.1 249832   0:36.57 /Applications/SampleApp.app/Contents/MacOS/Electron /Applications/SampleApp.app/Contents/Resources/app.asar/main/daemon-app-server-entry.js --stdio
 1551  1471   0.1   5944   0:04.17 /Applications/SampleApp.app/Contents/Resources/app.asar.unpacked/cli/vendor/sandbox/5.13.15/sandbox-center
 1568  1551   0.0  12300   0:00.19 /Applications/SampleApp.app/Contents/Resources/app.asar.unpacked/cli/vendor/sandbox/5.13.15/betterleaks serve
 1569  1496   2.0 100940   0:02.56 /usr/local/bin/node /Applications/SampleApp.app/Contents/Resources/app.asar.unpacked/resources/extensions/edge-sync/server/index.cjs
"""


class DailyWorkloadTests(unittest.TestCase):
    def test_serial_parsers(self) -> None:
        ss = parse_sys_snap(
            "[sys] snap: uptime_ms=1261799 battery_mv=4338 battery_ma=-3 tsens_max_c=44.4 cb3_fsr=0x400 smmu_err=0"
        )
        self.assertEqual(ss["uptime_ms"], 1261799)
        self.assertEqual(ss["battery_ma"], -3)
        self.assertAlmostEqual(ss["tsens_max_c"], 44.4)
        self.assertEqual(ss["cb3_fsr"], 0x400)

        p0 = parse_pm_idle(
            "[pm] idle mode=1 (0=wfi,1=c4,2=cl5,3=ss3) osi=0 wfi=100(20%) c4=400(80%) cl5=0(0%) ss3=0(0%) ui_skip=10 fail=0 err=0"
        )
        p1 = parse_pm_idle(
            "[pm] idle mode=1 (0=wfi,1=c4,2=cl5,3=ss3) osi=0 wfi=300(50%) c4=500(50%) cl5=0(0%) ss3=0(0%) ui_skip=190 fail=0 err=0"
        )
        pd = diff_pm_idle(p0, p1)
        self.assertEqual(pd["wfi"], 200)
        self.assertEqual(pd["ui_skip"], 180)
        self.assertAlmostEqual(pd["ui_skip_of_wfi_pct"], 90.0)

        tg = parse_thermal_gov(
            "[thermal] gov=1 running=1 pressure=0(die=0,shell=0) shell_gear=4 shell=33.0C peak_die=86.9C ceil=d0:23/23 d1:20/20 sd_latch=0"
        )
        self.assertEqual(tg["peak_die_c"], 86.9)
        self.assertEqual(tg["ceil_d0"], 23)

        # Wave 3B T3.1 regression test: trailing profile=... ntc=... must not break _THERMAL_GOV_RE
        tg_w3b = parse_thermal_gov(
            "[thermal] gov=1 running=1 pressure=0(die=0,shell=0) shell_gear=2 shell=32.7C peak_die=81.4C "
            "ceil=d0:23/23 d1:20/20 sd_latch=0 profile=balanced ntc=1(src=ntc,b=32.7,o=31.7,err=0)"
        )
        self.assertEqual(tg_w3b["shell_gear"], 2)
        self.assertAlmostEqual(tg_w3b["shell_c"], 32.7)
        self.assertAlmostEqual(tg_w3b["peak_die_c"], 81.4)
        self.assertEqual(tg_w3b["sd_latch"], 0)

        gs = parse_gpu_status(
            "[gpu] up=1 chip=0x44030a20 gpu_mhz=589 opp=5 gx=1 busy=1 busy_pct=42% dcvs=1 ifpc=1(54%) bw=0K issued=17592 retired=17592 irqs=17577 lost=0\n"
            "[gpu] dwake=9394 cc=7"
        )
        self.assertEqual(gs["gpu_mhz"], 589)
        self.assertEqual(gs["dwake"], 9394)

        fp = parse_fb_perf("[fb] perf: active=1 win=15000ms flips=1796 distinct=1794 fps=119.7 fps_p99_ms=8.58 scan_ovl=0")
        self.assertEqual(fp["flips"], 1796)
        self.assertAlmostEqual(fp["fps_p99_ms"], 8.58)

        ws = parse_wifi_status(
            "[wifi] state=6 ce=1 ssid='TP-LINK_5G_4A33' freq=5745 bw=80 rssi=-34 aid=1 tx=10/10 rx=20\n"
            "[wifi] RX stats: ce2=100 ep0=1 otherEp=0 short=0 bundle=0 scan=4 mgmt=50 unkWmi=2\n"
            "[wifi]   unk[0] id=0x0001d011 cnt=150 len=12\n"
        )
        self.assertEqual(ws["scan"], 4)
        self.assertEqual(ws["unk_by_id"]["0x0001d011"], 150)

        tr = parse_sys_trace("[sys] T 1000 2189 2227 589 45 72.3 -850 4000 24\n")
        self.assertEqual(len(tr), 1)
        self.assertEqual(tr[0]["tsens_max_c"], 72.3)

    def test_top_ps_and_electron_rollup(self) -> None:
        top = parse_top_frame(SAMPLE_TOP)
        self.assertEqual(top["header"]["mem_compressor_mb"], 1027.0)
        self.assertEqual(top["header"]["swapouts"], 2)
        wb_h = next(p for p in top["procs"] if p["pid"] == 1495)
        self.assertEqual(wb_h["command"], "SampleApp Helper")
        self.assertAlmostEqual(wb_h["cpu_pct"], 22.5)

        ps = parse_ps_lines(SAMPLE_PS)
        groups = aggregate_app_trees(ps, top["procs"])
        self.assertIn("SampleApp", groups)
        wb = groups["SampleApp"]
        self.assertEqual(wb["proc_count"], 7)
        # 1471 uses top 5.4, 1495 uses top 22.5, 1496 0.1, 1551 0.1, 1569 2.0 => 30.1
        self.assertAlmostEqual(wb["cpu_pct"], 30.1, places=1)
        self.assertIn("renderer", wb["roles"])
        self.assertIn("gpu-helper", wb["roles"])
        self.assertIn("daemon-server", wb["roles"])
        self.assertIn("node:edge-sync", wb["roles"])
        self.assertIn("sandbox-center", wb["roles"])

    def test_power_estimate(self) -> None:
        # USB plugged + discharging 1A at 4V + USB 5V 0.8A = 8000 mW
        p = estimate_power_mw({"vbatMv": 4000, "ibatMa": -1000, "vbusMv": 5000, "ibusMa": 800, "usbOnline": 1, "chgSusp": 0})
        self.assertEqual(p["est_total_mw"], 8000.0)
        self.assertEqual(p["source"], "usb+bat")
        # Charging 0.5A at 4V while USB 5V 1A = 3000 mW net system
        p2 = estimate_power_mw({"vbatMv": 4000, "ibatMa": 500, "vbusMv": 5000, "ibusMa": 1000, "usbOnline": 1, "chgSusp": 0})
        self.assertEqual(p2["est_total_mw"], 3000.0)
        # Battery only (INPUT_SUSPEND)
        p3 = estimate_power_mw({"vbatMv": 4200, "ibatMa": -500, "vbusMv": 5000, "ibusMa": 0, "usbOnline": 1, "chgSusp": 1})
        self.assertEqual(p3["est_total_mw"], 2100.0)
        self.assertEqual(p3["source"], "battery-only")

    def test_tick_block_and_diagnosis_and_reports(self) -> None:
        hw = {
            "uptimeMs": 10000,
            "cpu": {"perfMhz": 2500, "primeMhz": 2800, "thermalPressure": 1, "c4Pct": 25},
            "thermal": {"maxC": 89.0, "zonesC": {"perf": 89.0, "prime": 82.0, "gpu": 78.0}},
            "gpu": {"mhz": 1200, "busyPct": 70, "ifpcPct": 20},
            "display": {"blPct": 55, "rotDeg": 270},
            "battery": {"socPct": 90, "vbatMv": 4200, "ibatMa": -1500, "vbusMv": 5000, "ibusMa": 600, "usbOnline": 1, "chgSusp": 0, "tempC": 38.0},
            "health": {"smmuErrCount": 0},
            "subsystems": [{"id": "display", "kv": [{"k": "flips", "v": "100"}]}],
        }
        ticks = []
        prev = None
        for i in range(6):
            hw_i = json.loads(json.dumps(hw))
            hw_i["subsystems"][0]["kv"][0]["v"] = str(100 + i * 50)
            tk = parse_tick_block(
                {
                    "HW": json.dumps(hw_i),
                    "TOP": SAMPLE_TOP,
                    "PS": SAMPLE_PS,
                    "VM": "Pages free: 1000.\nCompressions: 100.\nDecompressions: 50.\n",
                    "MEMP": "System-wide memory free percentage: 16%",
                    "NET": "en0 1500 <Link#4> aa:bb 100 0 10000 50 0 5000 0",
                    "APPS": 'ASN:0x0-0x3c-"SampleApp"\n---\nASN:0x0-0x3c-"SampleApp":',
                },
                host_ts=1000.0 + i * 2.0,
                phase="task_execution",
                prev_tick=prev,
            )
            ticks.append(tk)
            prev = tk

        ph = summarize_phase("task_execution", ticks)
        meta = {
            "tag": "unit-test",
            "mode": "run",
            "scenario": "daily_mix",
            "started_utc": "2026-12-18T18:00:00Z",
            "duration_s": 10.0,
            "sample_count": 6,
            "interval_s": 2,
            "build_info": "v0.2.3-test",
            "invariants": {
                "ok": True,
                "smmu_err_delta": 0,
                "new_ips": 0,
                "pid_drift": {},
                "touch_mode": ["touch", "touch"],
                "pm_idle_delta": {"ui_skip": 900, "wfi": 1000, "c4": 200, "ui_skip_of_wfi_pct": 90.0},
                "wifi_delta": {"scan": 8, "dbglog_0x1d011": 500},
            },
            "assertions_summary": parse_assertions_summary("pid 296(caffeinate): PreventSystemSleep"),
        }
        findings = diagnose_run(ticks, [ph], meta)
        codes = {f["code"] for f in findings}
        self.assertIn("THERMAL_HIGH_DIE", codes)
        self.assertIn("THERMAL_PRESSURE_LAG", codes)
        self.assertIn("C4_SUPPRESSION_UI_SKIP", codes)
        self.assertIn("KERNEL_TASK_HIGH_CPU", codes)
        self.assertIn("GPU_HIGH_UTILIZATION", codes)
        self.assertIn("MEMORY_PRESSURE_LOW_FREE", codes)
        self.assertIn("WIFI_DBGLOG_STORM", codes)

        rep = {"meta": meta, "phases": [ph], "findings": findings, "spikes": []}
        md = render_summary_md(rep)
        self.assertIn("THERMAL_HIGH_DIE", md)
        self.assertIn("SampleApp", md)
        ht = render_report_html(rep, ticks)
        self.assertIn("<canvas id=\"cTemp\">", ht)
        self.assertIn("unit-test", ht)

        diff = diff_runs(rep, rep)
        dmd = render_diff_md(diff)
        self.assertIn("task_execution", dmd)

    def test_spike_detector(self) -> None:
        det = SpikeDetector(SpikeConfig(temp_warn_c=75.0, cooldown_s=30.0))
        self.assertIsNone(det.check({"host_ts": 100.0, "thermal": {"max_c": 50.0}}))
        r1 = det.check({"host_ts": 102.0, "thermal": {"max_c": 78.0}})
        self.assertIsNotNone(r1)
        # Cooldown suppresses immediate re-trigger
        self.assertIsNone(det.check({"host_ts": 110.0, "thermal": {"max_c": 80.0}}))
        # After cooldown triggers again
        self.assertIsNotNone(det.check({"host_ts": 135.0, "thermal": {"max_c": 80.0}}))

    def test_scenarios_load(self) -> None:
        sc_dir = SCRIPTS_DIR / "scenarios"
        files = sorted(sc_dir.glob("*.json"))
        self.assertGreaterEqual(len(files), 3)
        for f in files:
            sc = load_scenario(f, {})
            self.assertIn("phases", sc)

    def test_aux_parsers(self) -> None:
        vm = parse_vm_stat("Pages free: 61143.\nSwapouts: 0.\nCompressions: 808404.\n")
        self.assertEqual(vm["free"], 61143)
        self.assertEqual(vm["compressions"], 808404)
        net = parse_netstat_en0("en0 1500 <Link#4> d2:a4 7225 0 5577587 5521 2 2331235 0\n")
        self.assertEqual(net["ibytes"], 5577587)
        front, vis = parse_lsappinfo_block('ASN:0x0-0x3c-"SampleApp"\n---\nASN:0x0-0x1-"Finder": ASN:0x0-0x3c-"SampleApp":')
        self.assertEqual(front, "SampleApp")
        self.assertEqual(vis, ["Finder", "SampleApp"])
        ddr = parse_ddr_status("[ddr] auto=0 cur_kbps=16500000 state=-1 changes=4")
        self.assertEqual(ddr["auto"], 0)
        self.assertEqual(ddr["cur_kbps"], 16500000)

    def test_diff_precondition_guard_and_duration_skew(self) -> None:
        base = {
            "meta": {"tag": "b1", "build_info": "v1", "invariants": {"gpu_start": {"dcvs": 0, "ifpc": 0}}},
            "phases": [{"name": "task", "duration_s": 24.0, "tsens_max_c": {"mean": 69.0, "max": 76.0}}],
        }
        curr = {
            "meta": {"tag": "c1", "build_info": "v1", "invariants": {"gpu_start": {"dcvs": 1, "ifpc": 1}}},
            "phases": [{"name": "task", "duration_s": 8.0, "tsens_max_c": {"mean": 63.0, "max": 67.0}}],
        }
        self.assertEqual(extract_preconditions(base)["gpu_dcvs"], 0)
        d = diff_runs(base, curr)
        self.assertFalse(d["comparable"])
        codes = {w["code"] for w in d["warnings"]}
        self.assertIn("PRECONDITION_MISMATCH", codes)
        self.assertIn("DURATION_SKEW", codes)
        md = render_diff_md(d)
        self.assertIn("NOT COMPARABLE", md)
        self.assertIn("gpu_dcvs", md)

    def test_kernel_profile_parsers_and_closure(self) -> None:
        ti0 = (
            "\tthread ID: 0x66 / 102\n\tthread name: \"idle #0\"\n\tuser/system time: 100.0 s / 0.0 s\n"
            "\tthread ID: 0xf9 / 249\n\tuser/system time: 300.0 s / 0.0 s\n"
            "\tthread ID: 0x163 / 355\n\tthread name: \"wifi\"\n\tuser/system time: 30.0 s / 0.0 s\n"
        )
        ti1 = (
            "\tthread ID: 0x66 / 102\n\tthread name: \"idle #0\"\n\tuser/system time: 104.0 s / 0.0 s\n"
            "\tthread ID: 0xf9 / 249\n\tuser/system time: 302.0 s / 0.0 s\n"
            "\tthread ID: 0x163 / 355\n\tuser/system time: 30.2 s / 0.0 s\n"
        )
        res = compute_kernel_thread_deltas(parse_taskinfo_threads(ti0), parse_taskinfo_threads(ti1), elapsed_s=5.0, top_n=5)
        self.assertEqual(res["idle_threads"], 1)
        self.assertEqual(res["non_idle_threads"], 2)
        self.assertAlmostEqual(res["total_non_idle_delta_s"], 2.2, places=2)
        self.assertTrue(res["closed_80pct"])
        self.assertEqual(res["threads"][0]["tid"], "0xf9")
        self.assertAlmostEqual(res["threads"][0]["cpu_pct"], 40.0, places=1)

        sd = (
            "  Thread 0xf9    100 samples (1-100)    priority 81    cpu time 0.396s\n"
            " *100  ??? (__kernel__ + 10555624) [0xfffffff00c3350e8]\n"
            "   *30   ??? (__kernel__ + 10527856) [0xfffffff00c32e470] (running)\n\n"
            "Binary Images:\n"
            "  *0xfffffff00b924000 - 0xfffffff00c42bfff  __kernel__ (25.5.0) <2FE72A8A-0FEC-3EF5-84CD-F05907037452>__TEXT_EXEC  __kernel__\n"
        )
        sdp = parse_spindump_kernel(sd, target_tids={"0xf9"})
        self.assertEqual(sdp["uuid"], "2FE72A8A-0FEC-3EF5-84CD-F05907037452")
        self.assertEqual(sdp["threads"]["0xf9"]["frames"][0]["offset"], 10527856)
        self.assertEqual(sdp["threads"]["0xf9"]["frames"][0]["state"], "running")

        md = render_kernel_profile_md({
            "tag": "t1",
            "taskinfo": res,
            "spindump": sdp,
            "symbolication": {"status": "UUID_MATCHED", "runtime_uuid": sdp["uuid"], "local_uuid": sdp["uuid"], "resolved": {"10527856": "geni_spi_transfer (GeniSpi.c:301)"}},
        })
        self.assertIn("PASS (≥80% E2 闭合)", md)
        self.assertIn("geni_spi_transfer", md)

    def test_phase2_precondition_parsers(self) -> None:
        self.assertEqual(
            parse_fb_idle_fps("[fb] idle_fps=0 (0=off/120Hz, 24..90=non-touch pacing)"),
            0,
        )
        self.assertEqual(parse_fb_idle_fps("[fb] idle_fps=30 (0=off/120Hz)"), 30)
        self.assertIsNone(parse_fb_idle_fps("no match"))

        ifpc = parse_gpu_ifpc_status(
            "[gpu] ifpc armed=1 on=1 mode=fast oob=0 gx=0 collapses=51 wakeups=50 fast_wakes=8174 retries=76666 fb=0 win=20% cum=46%"
        )
        self.assertEqual(ifpc["armed"], 1)
        self.assertEqual(ifpc["on"], 1)
        self.assertEqual(ifpc["mode"], "fast")
        self.assertEqual(ifpc["fast_wakes"], 8174)
        self.assertEqual(ifpc["fb"], 0)
        self.assertEqual(ifpc["win_pct"], 20)
        self.assertEqual(ifpc["cum_pct"], 46)

        self.assertEqual(parse_gpu_idle_util("[gpu] idle_util=85% (50..90%)"), 85)
        self.assertEqual(parse_agx_rtnc("[agx] rtnc=1"), 1)
        self.assertEqual(parse_agx_rtnc("[agx] nolock=1 impclean=1 impinval=1 rtnc=0"), 0)
        self.assertEqual(parse_colorspace_status("did=1 cs_name=kCGColorSpaceDisplayP3"), "kCGColorSpaceDisplayP3")
        self.assertEqual(parse_colorspace_status("did=1 cs_name=(null)"), "(null)")

    def test_phase2_five_critical_preconditions_strict_exit3(self) -> None:
        base_pre = {
            "opd2515_fb_idle_fps": 0,
            "gpu_ifpc_mode": "fast",
            "gpu_idle_util": 85,
            "agx_rtnc": 1,
            "colorspace": "kCGColorSpaceDisplayP3",
            "gpu_dcvs": 1,
            "gpu_ifpc": 1,
            "freq_gov": 1,
            "thermal_gov": 1,
            "ddr_auto": 0,
            "chg_susp": 1,
        }
        clean_iso = {
            "total_ticks": 14,
            "chg_susp_ticks": 14,
            "usb_zero_ticks": 14,
            "pure_battery_ticks": 14,
            "all_chg_susp": True,
            "all_usb_zero": True,
            "all_pure_battery": True,
            "mixed_chg_susp": False,
            "chg_susp_pct": 100.0,
            "max_usb_in_mw": 0.0,
            "contaminated_tick_indices": [],
        }
        def make_report(tag: str, pre: dict[str, object], iso: dict[str, object] | None = None) -> dict[str, object]:
            return {
                "meta": {
                    "tag": tag,
                    "build_info": "v0.2.3",
                    "preconditions": dict(pre),
                    "batt_suspend": {"requested": True, "sec": 120, "renewals": 1},
                    "battery_isolation": dict(iso or clean_iso),
                },
                "phases": [{"name": "idle_light", "duration_s": 28.0, "est_total_mw": {"mean": 2800.0, "max": 3000.0}}],
            }

        # Identical preconditions + clean pure battery => COMPARABLE (exit 0)
        with tempfile.TemporaryDirectory() as td:
            bp = Path(td) / "base.json"
            cp = Path(td) / "curr.json"
            bp.write_text(json.dumps(make_report("base", base_pre)), encoding="utf-8")
            cp.write_text(json.dumps(make_report("curr", base_pre)), encoding="utf-8")
            rc_ok = dw_mod.cmd_diff(type("A", (), {"baseline": str(bp), "current": str(cp), "out": None, "strict": True})())
            self.assertEqual(rc_ok, 0)

            # Each of the 5 new fields must independently fail --strict with exit 3
            mutations = [
                ("opd2515_fb_idle_fps", 30),
                ("gpu_ifpc_mode", "legacy"),
                ("gpu_idle_util", 75),
                ("agx_rtnc", 0),
                ("colorspace", "(null)"),
            ]
            for key, bad_val in mutations:
                mut_pre = dict(base_pre)
                mut_pre[key] = bad_val
                r_base = make_report("base", base_pre)
                r_curr = make_report("curr", mut_pre)
                d = diff_runs(r_base, r_curr)
                self.assertFalse(d["comparable"], f"expected mismatch for {key}")
                err_keys = {w["key"] for w in d["warnings"] if w["severity"] == "ERROR"}
                self.assertIn(key, err_keys)
                cp.write_text(json.dumps(r_curr), encoding="utf-8")
                rc = dw_mod.cmd_diff(type("A", (), {"baseline": str(bp), "current": str(cp), "out": None, "strict": True})())
                self.assertEqual(rc, 3, f"expected strict exit 3 when {key} mismatches")

    def test_battery_isolation_guard_and_strict_diff(self) -> None:
        # 14 clean pure-battery ticks
        clean_ticks = [
            {"host_ts": 100.0 + i * 2, "phase": "idle", "battery": {"chg_susp": 1}, "power": {"usb_in_mw": 0.0, "est_total_mw": 2700.0}}
            for i in range(14)
        ]
        iso_ok = evaluate_battery_isolation(clean_ticks)
        self.assertTrue(iso_ok["all_pure_battery"])
        self.assertEqual(iso_ok["chg_susp_ticks"], 14)
        self.assertEqual(iso_ok["usb_zero_ticks"], 14)
        self.assertEqual(iso_ok["max_usb_in_mw"], 0.0)

        meta_ok = {
            "tag": "clean",
            "batt_suspend": {"requested": True, "sec": 120, "renewals": 1},
            "battery_isolation": iso_ok,
            "preconditions": {"chg_susp": 1},
        }
        findings_ok = diagnose_run(clean_ticks, [], meta_ok)
        self.assertNotIn("BATTERY_SUSPEND_CONTAMINATED", {f["code"] for f in findings_ok})
        md_ok = render_summary_md({"meta": meta_ok, "phases": [], "findings": findings_ok, "spikes": []})
        self.assertIn("纯电池隔离", md_ok)
        self.assertIn("`PASS` (`chg_susp=1`: `14/14`", md_ok)

        # Tail-expired batt suspend: last 3 ticks fall back to chg_susp=0 & usb_in_mw=3500 mW
        expired_ticks = clean_ticks[:11] + [
            {"host_ts": 122.0 + i * 2, "phase": "idle", "battery": {"chg_susp": 0}, "power": {"usb_in_mw": 3500.0, "est_total_mw": 6200.0}}
            for i in range(3)
        ]
        iso_bad = evaluate_battery_isolation(expired_ticks)
        self.assertFalse(iso_bad["all_pure_battery"])
        self.assertTrue(iso_bad["mixed_chg_susp"])
        self.assertEqual(iso_bad["chg_susp_ticks"], 11)
        self.assertEqual(iso_bad["max_usb_in_mw"], 3500.0)
        self.assertEqual(iso_bad["contaminated_tick_indices"], [11, 12, 13])

        meta_bad = {
            "tag": "expired",
            "batt_suspend": {"requested": True, "sec": 120, "renewals": 1},
            "battery_isolation": iso_bad,
            "preconditions": {"chg_susp": 1},
        }
        findings_bad = diagnose_run(expired_ticks, [], meta_bad)
        self.assertIn("BATTERY_SUSPEND_CONTAMINATED", {f["code"] for f in findings_bad})
        md_bad = render_summary_md({"meta": meta_bad, "phases": [], "findings": findings_bad, "spikes": []})
        self.assertIn("`FAIL` (`chg_susp=1`: `11/14`", md_bad)

        # Subtle USB bleed even if chg_susp==1 (usb_in_mw > 0.0)
        bleed_ticks = clean_ticks[:13] + [
            {"host_ts": 126.0, "phase": "idle", "battery": {"chg_susp": 1}, "power": {"usb_in_mw": 150.0, "est_total_mw": 2850.0}}
        ]
        iso_bleed = evaluate_battery_isolation(bleed_ticks)
        self.assertFalse(iso_bleed["all_pure_battery"])
        self.assertEqual(iso_bleed["max_usb_in_mw"], 150.0)

        # diff --strict must return exit 3 if either side has broken battery isolation
        rep_ok = {"meta": meta_ok, "phases": [{"name": "idle", "duration_s": 28.0}]}
        rep_bad = {"meta": meta_bad, "phases": [{"name": "idle", "duration_s": 28.0}]}
        d_bad = diff_runs(rep_ok, rep_bad)
        self.assertFalse(d_bad["comparable"])
        self.assertIn("BATTERY_ISOLATION_BROKEN", {w["code"] for w in d_bad["warnings"]})
        with tempfile.TemporaryDirectory() as td:
            bp = Path(td) / "ok.json"
            cp = Path(td) / "bad.json"
            bp.write_text(json.dumps(rep_ok), encoding="utf-8")
            cp.write_text(json.dumps(rep_bad), encoding="utf-8")
            rc = dw_mod.cmd_diff(type("A", (), {"baseline": str(bp), "current": str(cp), "out": None, "strict": True})())
            self.assertEqual(rc, 3)

    def test_harness_renew_batt_suspend_mock(self) -> None:
        class FakePad:
            def __init__(self, responses: list[str]) -> None:
                self.cmds: list[str] = []
                self._resps = list(responses)

            def serial_exec(self, cmd: str, expect_re: str | None = None, timeout: float = 6.0) -> str:
                self.cmds.append(cmd)
                return self._resps.pop(0)

        with tempfile.TemporaryDirectory() as td:
            pad = FakePad([
                "[bat] INPUT_SUSPEND guard timer armed for 120s (discard first 10s settle)",
                "[bat] INPUT_SUSPEND REFUSED (rc=-22 valid=1 soc=15% min=20%)",
            ])
            ctx = dw_mod.HarnessContext(
                out_dir=Path(td),
                target="macos@fe80::1%en0",
                is_ipv6=True,
                pad=pad,  # type: ignore[arg-type]
                with_serial=True,
                sample_on_spike=False,
                log_on_spike=False,
            )
            r1 = ctx.renew_batt_suspend(sec=120, reason="pre_run")
            self.assertTrue(r1["ok"])
            self.assertFalse(r1["refused"])
            self.assertEqual(r1["armed_sec"], 120)
            self.assertEqual(pad.cmds[0], "batt suspend 120")

            r2 = ctx.renew_batt_suspend(sec=120, reason="auto_renew")
            self.assertFalse(r2["ok"])
            self.assertTrue(r2["refused"])
            self.assertTrue(ctx.batt_suspend_refused)
            self.assertEqual(len(ctx.batt_suspend_renewals), 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
