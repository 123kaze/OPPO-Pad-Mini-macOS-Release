#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Phase M5: Zero-dependency Mac host live hardware monitor web page for OPD2515.

Polls `opd-hw-check --json` over `en1` IPv6 SSH ControlMaster (auto-fallback to
serial `sys snap` if SSH unavailable) at 1-2 Hz, serves a lightweight HTML/Canvas
multi-axis live telemetry dashboard, and exports bench_stage7.sh-compatible JSON.

Usage:
  python3 scripts/hw_monitor.py [--host macos@<ip>] [--port 8765] [--hz 1.0] [--out out/bench/session.json]
"""

from __future__ import annotations

import argparse
import collections
import datetime
import http.server
import json
import os
import re
import socketserver
import statistics
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

HTML_PAGE = r"""<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8"/>
<title>OPD2515 实时硬件联调监控</title>
<style>
  :root { color-scheme: light dark; --bg: #0f1115; --card: #181c24; --fg: #eef1f7; --mut: #8e97a8; --bd: #2a3140; }
  @media (prefers-color-scheme: light) { :root { --bg: #f3f5f9; --card: #ffffff; --fg: #141820; --mut: #5c6577; --bd: #dce1ea; } }
  body { margin: 0; font: 13px/1.45 -apple-system, BlinkMacSystemFont, sans-serif; background: var(--bg); color: var(--fg); }
  header { display: flex; gap: 12px; align-items: center; padding: 12px 18px; border-bottom: 1px solid var(--bd); }
  header h1 { margin: 0; font-size: 16px; }
  .pill { padding: 3px 9px; border-radius: 99px; background: var(--card); border: 1px solid var(--bd); font-variant-numeric: tabular-nums; }
  .btn { cursor: pointer; padding: 5px 12px; border-radius: 8px; border: 1px solid var(--bd); background: var(--card); color: var(--fg); }
  .grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(360px, 1fr)); gap: 12px; padding: 14px; }
  .card { background: var(--card); border: 1px solid var(--bd); border-radius: 14px; padding: 12px; }
  .card h2 { margin: 0 0 8px; font-size: 13px; display: flex; justify-content: space-between; }
  .mut { color: var(--mut); font-variant-numeric: tabular-nums; }
  canvas { width: 100%; height: 120px; display: block; }
  table { width: 100%; border-collapse: collapse; font-size: 12px; }
  td, th { text-align: left; padding: 4px 6px; border-bottom: 1px solid var(--bd); }
  .OK { color: #2ecc71; font-weight: 600; } .WARN { color: #f39c12; font-weight: 600; }
  .FAULT { color: #e74c3c; font-weight: 700; } .SLEEP { color: #1abc9c; } .OFF { color: var(--mut); }
  .leds { display: flex; gap: 8px; flex-wrap: wrap; }
  .led { display: inline-flex; align-items: center; gap: 5px; padding: 3px 8px; border-radius: 99px; background: rgba(127,127,127,0.12); font-variant-numeric: tabular-nums; }
  .dot { width: 8px; height: 8px; border-radius: 50%; }
</style>
</head>
<body>
<header>
  <h1>OPD2515 实时硬件联调监控</h1>
  <span id="meta" class="pill mut">连接中…</span>
  <span id="smmuBadge" class="pill">SMMU --</span>
  <div style="flex:1"></div>
  <button id="recBtn" class="btn">开始录制</button>
  <button id="expBtn" class="btn">导出 Stage 7 基线 JSON</button>
</header>
<div class="grid">
  <div class="card"><h2><span>整机功耗 (W)</span><span id="vPwr" class="mut">--</span></h2><canvas id="cPwr"></canvas></div>
  <div class="card"><h2><span>TSENS 峰值温度 (°C)</span><span id="vTmp" class="mut">--</span></h2><canvas id="cTmp"></canvas></div>
  <div class="card"><h2><span>CPU / GPU 频率 (MHz)</span><span id="vClk" class="mut">--</span></h2><canvas id="cClk"></canvas></div>
  <div class="card"><h2><span>帧步调 P99 (ms) &amp; FPS</span><span id="vFps" class="mut">--</span></h2><canvas id="cFps"></canvas></div>
  <div class="card" style="grid-column: 1 / -1;">
    <h2><span>SMMU 7 路总账 &amp; 已注册子系统</span><span id="vSub" class="mut">--</span></h2>
    <div id="leds" class="leds" style="margin-bottom:10px"></div>
    <table><thead><tr><th>ID</th><th>名称</th><th>状态</th><th>SMMU</th><th>摘要</th></tr></thead><tbody id="subBody"></tbody></table>
  </div>
</div>
<script>
const H = 180;
const hist = { pwr: [], tmp: [], perf: [], prime: [], gpu: [], p99: [] };
let recording = false, recRows = [];

function push(arr, v) { arr.push(v); if (arr.length > H) arr.shift(); }
function draw(id, series, yMin, yMax, refY) {
  const cv = document.getElementById(id);
  const dpr = window.devicePixelRatio || 1;
  const w = cv.clientWidth, h = cv.clientHeight;
  if (cv.width !== w * dpr || cv.height !== h * dpr) { cv.width = w * dpr; cv.height = h * dpr; }
  const ctx = cv.getContext('2d');
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);
  let lo = yMin, hi = yMax;
  for (const s of series) for (const v of s.data) { if (v > hi) hi = v; if (v < lo) lo = v; }
  hi = Math.max(hi, lo + 0.1);
  if (refY !== null && refY !== undefined) {
    const ry = h - ((refY - lo) / (hi - lo)) * (h - 8) - 4;
    ctx.strokeStyle = 'rgba(231,76,60,0.65)'; ctx.setLineDash([4, 3]);
    ctx.beginPath(); ctx.moveTo(0, ry); ctx.lineTo(w, ry); ctx.stroke(); ctx.setLineDash([]);
  }
  for (const s of series) {
    const d = s.data; if (d.length < 2) continue;
    ctx.strokeStyle = s.color; ctx.lineWidth = 1.8; ctx.beginPath();
    d.forEach((v, i) => {
      const x = (i / (d.length - 1)) * w;
      const y = h - ((v - lo) / (hi - lo)) * (h - 8) - 4;
      i ? ctx.lineTo(x, y) : ctx.moveTo(x, y);
    });
    ctx.stroke();
  }
}

document.getElementById('recBtn').onclick = async () => {
  recording = !recording;
  if (recording) recRows = [];
  document.getElementById('recBtn').textContent = recording ? `停止录制 (${recRows.length})` : '开始录制';
};
document.getElementById('expBtn').onclick = () => {
  window.location.href = '/api/export';
};

async function tick() {
  try {
    const r = await fetch('/api/latest');
    const wrap = await r.json();
    const d = wrap.data;
    if (!d) { document.getElementById('meta').textContent = wrap.status || '等待采样…'; return; }
    document.getElementById('meta').textContent = `${wrap.transport} · uptime ${(d.uptimeMs/1000).toFixed(0)}s`;
    const err = d.health ? d.health.smmuErrCount : 0;
    const sb = document.getElementById('smmuBadge');
    sb.textContent = `SMMU err=${err}`;
    sb.className = 'pill ' + (err ? 'FAULT' : 'OK');

    const pw = Math.abs((d.battery?.powerMw || 0)) / 1000;
    const tm = d.thermal?.maxC ?? 0;
    const pf = d.cpu?.perfMhz ?? 0, pr = d.cpu?.primeMhz ?? 0, gp = d.gpu?.mhz ?? 0;
    const p99 = d.display?.frameP99Ms ?? 0, fps = d.display?.fps ?? 0;
    push(hist.pwr, pw); push(hist.tmp, tm); push(hist.perf, pf); push(hist.prime, pr); push(hist.gpu, gp); push(hist.p99, p99);
    document.getElementById('vPwr').textContent = `${pw.toFixed(2)} W · ${d.battery?.socPct ?? '--'}% · ${d.battery?.ibatMa ?? 0} mA`;
    document.getElementById('vTmp').textContent = `${tm.toFixed(1)} °C (${d.thermal?.validCount ?? 0}/49)`;
    document.getElementById('vClk').textContent = `P ${pf} / X ${pr} / G ${gp} MHz`;
    document.getElementById('vFps').textContent = `P99 ${p99.toFixed(2)} ms · ${fps.toFixed(1)} fps`;

    draw('cPwr', [{data: hist.pwr, color: '#2ecc71'}], 0, 5, 4.0);
    draw('cTmp', [{data: hist.tmp, color: '#f39c12'}], 20, 90, 85);
    draw('cClk', [{data: hist.perf, color: '#3498db'}, {data: hist.prime, color: '#9b59b6'}, {data: hist.gpu, color: '#1abc9c'}], 0, 3900, null);
    draw('cFps', [{data: hist.p99, color: '#2ecc71'}], 0, 20, 8.33);

    const leds = document.getElementById('leds'); leds.innerHTML = '';
    for (const c of (d.health?.smmuCbFsr || [])) {
      const pres = c.fsr !== 0xffffffff;
      const col = !pres ? '#7f8c8d' : (c.fault ? '#e74c3c' : '#2ecc71');
      leds.innerHTML += `<span class="led"><span class="dot" style="background:${col}"></span>CB${c.cb}</span>`;
    }
    const subs = d.subsystems || [];
    document.getElementById('vSub').textContent = `${subs.length} 个已注册`;
    document.getElementById('subBody').innerHTML = subs.map(e =>
      `<tr><td><code>${e.id}</code></td><td>${e.name}</td><td class="${e.health}">${e.health}</td>` +
      `<td>${e.smmuCb >= 0 ? 'CB'+e.smmuCb : '-'}</td><td>${e.summary}</td></tr>`
    ).join('');
    if (recording) {
      recRows.push(d);
      document.getElementById('recBtn').textContent = `停止录制 (${recRows.length})`;
    }
  } catch (e) {
    document.getElementById('meta').textContent = '连接断开';
  }
}
setInterval(tick, 1000);
tick();
</script>
</body>
</html>
"""

class TelemetryCollector:
    def __init__(self, ssh_host: str | None, hz: float):
        self.ssh_host = ssh_host
        self.interval = max(1.0 / max(hz, 0.2), 0.25)
        self.lock = threading.Lock()
        self.latest: dict | None = None
        self.history: collections.deque[dict] = collections.deque(maxlen=1800)
        self.transport = "init"
        self.status = "starting"
        self.ctl_sock = f"/tmp/opd2515-hwmon-ssh-{os.getpid()}.sock"
        self.stop_ev = threading.Event()
        self.resolved_target: str | None = ssh_host
        self.is_ipv6 = False

    def _discover_ssh(self) -> None:
        if self.resolved_target:
            self.is_ipv6 = "%" in self.resolved_target or self.resolved_target.count(":") >= 2
            return
        try:
            from ui_harness import discover_en1_ssh_target
            _, target = discover_en1_ssh_target(3.0)
            if target:
                self.resolved_target = f"macos@{target}"
                self.is_ipv6 = True
        except Exception:
            pass

    def _poll_ssh(self) -> dict | None:
        self._discover_ssh()
        if not self.resolved_target:
            return None
        cmd = ["ssh"]
        if self.is_ipv6:
            cmd.append("-6")
        cmd += [
            "-o", "BatchMode=yes",
            "-o", "ConnectTimeout=2",
            "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=/dev/null",
            "-o", "ControlMaster=auto",
            "-o", f"ControlPath={self.ctl_sock}",
            "-o", "ControlPersist=30",
            self.resolved_target,
            "/Users/macos/bin/opd-hw-check --json 2>/dev/null || /usr/local/bin/opd-hw-check --json",
        ]
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=4)
        if r.returncode == 0 and r.stdout.strip().startswith("{"):
            self.transport = f"ssh ({self.resolved_target})"
            return json.loads(r.stdout)
        return None

    def _poll_serial_fallback(self) -> dict | None:
        r = subprocess.run(
            [sys.executable, str(ROOT / "scripts/usb_console.py"), "--send", "sys snap", "--seconds", "3"],
            capture_output=True, text=True, timeout=5,
        )
        m = re.search(r"\[sys\] snap:.*", r.stdout)
        if not m:
            return None
        line = m.group(0)
        def num(key: str, default: float = 0.0) -> float:
            mm = re.search(rf"\b{key}=(-?\d+(?:\.\d+)?)", line)
            return float(mm.group(1)) if mm else default
        self.transport = "serial (sys snap fallback)"
        return {
            "uptimeMs": int(num("uptime_ms")),
            "cpu": {"perfMhz": int(num("cpu_perf_mhz")), "primeMhz": int(num("cpu_prime_mhz"))},
            "thermal": {"maxC": num("tsens_max_c"), "validCount": 49},
            "gpu": {"mhz": int(num("gpu_mhz"))},
            "display": {"fps": 120.0, "frameP99Ms": 0.0, "blPct": int(num("bl_pct"))},
            "battery": {
                "socPct": int(num("soc")), "powerMw": int(num("power_mw")),
                "vbatMv": int(num("battery_mv")), "ibatMa": int(num("battery_ma")),
            },
            "health": {"smmuErrCount": int(num("smmu_err")), "smmuCbFsr": []},
            "subsystems": [],
        }

    def run(self) -> None:
        while not self.stop_ev.is_set():
            t0 = time.monotonic()
            data = None
            try:
                data = self._poll_ssh()
                if data is None:
                    data = self._poll_serial_fallback()
            except Exception as exc:
                self.status = f"poll error: {exc}"
            with self.lock:
                if data is not None:
                    self.latest = data
                    self.history.append(data)
                    self.status = "ok"
                else:
                    self.status = "device unreachable (check SSH / serial)"
            dt = time.monotonic() - t0
            self.stop_ev.wait(max(0.05, self.interval - dt))

    def export_stage7_json(self, tag: str = "hw-monitor") -> dict:
        with self.lock:
            rows = list(self.history)
        def avg(vals):
            return round(statistics.mean(vals), 2) if vals else None
        pws = [abs(r.get("battery", {}).get("powerMw", 0)) for r in rows]
        tmps = [r.get("thermal", {}).get("maxC", 0.0) for r in rows]
        perfs = [r.get("cpu", {}).get("perfMhz", 0) for r in rows]
        primes = [r.get("cpu", {}).get("primeMhz", 0) for r in rows]
        gpus = [r.get("gpu", {}).get("mhz", 0) for r in rows]
        p99s = [r.get("display", {}).get("frameP99Ms", 0.0) for r in rows if r.get("display", {}).get("frameP99Ms", 0.0) > 0]
        return {
            "tag": tag,
            "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "source_log": f"hw_monitor ({self.transport})",
            "log_lines": len(rows),
            "metrics": {
                "power_mw": avg(pws),
                "power_idle_mw": avg(pws),
                "sleep_mw": None,
                "tsens_max_c": round(max(tmps), 2) if tmps else None,
                "cpu_perf_mhz": avg(perfs),
                "cpu_prime_mhz": avg(primes),
                "gpu_mhz": avg(gpus),
                "fps_p99_ms": avg(p99s),
            },
            "sample_counts": {"total": len(rows)},
        }


def main() -> int:
    ap = argparse.ArgumentParser(description="OPD2515 Mac host live hardware monitor")
    ap.add_argument("--host", default=os.environ.get("OPD2515_SSH_HOST"), help="SSH target (e.g. macos@<pad-ip>)")
    ap.add_argument("--port", type=int, default=8765, help="Local HTTP port")
    ap.add_argument("--hz", type=float, default=1.0, help="Polling rate in Hz (default 1.0)")
    ap.add_argument("--out", help="Optional path to dump bench_stage7 JSON on exit")
    args = ap.parse_args()

    collector = TelemetryCollector(args.host, args.hz)
    th = threading.Thread(target=collector.run, daemon=True)
    th.start()

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *a):
            pass

        def do_GET(self):
            if self.path == "/" or self.path.startswith("/?"):
                body = HTML_PAGE.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path == "/api/latest":
                with collector.lock:
                    payload = {"transport": collector.transport, "status": collector.status, "data": collector.latest}
                body = json.dumps(payload).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path == "/api/export":
                body = (json.dumps(collector.export_stage7_json(), indent=2) + "\n").encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Disposition", 'attachment; filename="opd2515-hwmon-baseline.json"')
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            else:
                self.send_error(404)

    socketserver.TCPServer.allow_reuse_address = True
    with socketserver.TCPServer(("127.0.0.1", args.port), Handler) as httpd:
        print(f"OPD2515 Hardware Monitor running at http://127.0.0.1:{args.port}/ (Ctrl-C to stop)")
        try:
            httpd.serve_forever()
        except KeyboardInterrupt:
            pass
    collector.stop_ev.set()
    if args.out:
        p = Path(args.out)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(json.dumps(collector.export_stage7_json(p.stem), indent=2) + "\n", encoding="utf-8")
        print(f"Saved baseline JSON to {p}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
