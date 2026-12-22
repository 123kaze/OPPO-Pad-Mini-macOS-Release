#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""AI-Agent-ready & CLI one-command diagnostic issue reporter for OPPO Pad Mini (OPD2515).

Orchestrates the full safe reporting pipeline (100% read-only on hardware):
  1. Collects a sanitized diagnostic bundle (or imports an existing `opd2515-diag-*.zip`),
     supporting live SSH/USB-C ECM/serial/local capture, Before->Action->After `--repro`
     delta capture, subsystem `--topic` focus, and `--build-env` source/CI triage.
  2. Attaches structured reproduction steps (`repro.json`) separating factual logs from
     optional AI notes.
  3. Runs deterministic local triage (ABL Fastboot misuse, missing firmware, `.pins`
     mismatch, dirty build, kernel panic, SMMU fault, Metal rejections).
  4. Searches existing GitHub issues (read-only via `gh` or public GitHub Search API) to
     avoid duplicates and suggest commenting on an existing issue when appropriate.
  5. Renders a budget-capped, collapsible Markdown draft (`issue-draft.md`) with a
     machine-parseable triage header (`opd2515-report: v1`).
  6. Runs a blocking pre-flight privacy & proprietary-binary leak audit.
  7. Never posts to GitHub without explicit `--confirm`: supports `gh` CLI direct submit
     (new issue or `--comment-on N`, optional `--attach-gist`) and zero-dependency GitHub
     Issue Form URL prefill (`--submit web`).
"""
from __future__ import annotations

import argparse
import contextlib
import datetime as _dt
import hashlib
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path
from typing import Any

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_DIR = SCRIPT_DIR.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import collect_logs  # noqa: E402

DEFAULT_REPO = "GuangYiDing/OPPO-Pad-Mini-macOS-Release"
MAX_ISSUE_BODY_CHARS = 30000
MAX_WEB_URL_CHARS = 6500

STAGE_LABELS: dict[str, str] = {
    "A": "A. 装机 / 分区 / build_shngroot / 引导前",
    "B": "B. 极早期黑屏 / 无 USB 串口输出",
    "C": "C. 启动中途卡死 / 内核 Panic / 进不了桌面",
    "D": "D. 脱线双系统日常使用中突发重启或卡死",
    "E": "E. 已进桌面，单个功能异常（Wi-Fi/蓝牙/触控/键盘/笔/显示/快充等）",
}

FREQUENCY_LABELS: dict[str, str] = {
    "always": "每次必现 (Always)",
    "intermittent": "偶发可复现 (Intermittent)",
    "once": "仅出现过一次 (Once)",
    "unknown": "未确认 (Unknown)",
}

FORBIDDEN_BUNDLE_EXTS = {
    ".mbn",
    ".elf",
    ".bin",
    ".fw",
    ".ko",
    ".ipsw",
    ".dmg",
    ".pkg",
    ".opdpkg",
    ".macho",
    ".trustcache",
    ".gpuaddon",
    ".img",
    ".raw",
    ".dbr",
    ".dtb",
}

# Privacy leak audit patterns run AFTER sanitization as an independent blocking gate.
_LEAK_PATTERNS: list[tuple[str, re.Pattern[str]]] = [
    ("private_key", re.compile(r"-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----")),
    ("github_token", re.compile(r"\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}\b")),
    ("github_pat", re.compile(r"\bgithub_pat_[A-Za-z0-9_]{20,}\b")),
    ("api_key", re.compile(r"\bsk-(?:proj-|live-|test-)?[A-Za-z0-9_\-]{20,}\b")),
    ("bearer_token", re.compile(r"(?i)\bBearer\s+(?!<REDACTED>)[A-Za-z0-9._\-+/=]{16,}")),
    ("mac_address", re.compile(r"(?<![0-9A-Fa-f:])(?:[0-9A-Fa-f]{2}[:\-]){5}[0-9A-Fa-f]{2}(?![0-9A-Fa-f:])")),
    ("email", re.compile(r"\b(?!noreply@github\.com\b)[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}\b")),
    ("macos_user_path", re.compile(r"/Users/(?!<user>(?:/|$|\b))(?!Shared(?:/|$))(?!macos(?:/|$))[A-Za-z0-9._\-]+")),
    ("linux_home_path", re.compile(r"/home/(?!<user>(?:/|$|\b))[A-Za-z0-9._\-]+")),
    ("windows_user_path", re.compile(r"(?i)\b[A-Z]:[\\/]Users[\\/](?!<user>(?:[\\/]|$))[^\\/\r\n<>\"']+")),
]

_IPV4_RE = re.compile(
    r"(?<![0-9A-Za-z._\-])"
    r"(?!127\.0\.0\.1\b)(?!0\.0\.0\.0\b)"
    r"(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)"
    r"(?:\.(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)){3}"
    r"(?![0-9A-Za-z._\-])"
)


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while True:
            chunk = fh.read(131072)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def load_bundle_zip(zip_path: Path) -> tuple[dict[str, str], list[str], dict[str, Any]]:
    """Read text files and member list from a sanitized diagnostic .zip archive."""
    files: dict[str, str] = {}
    members: list[str] = []
    manifest: dict[str, Any] = {}
    with zipfile.ZipFile(zip_path, "r") as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            members.append(info.filename)
            # Strip top-level folder prefix (`opd2515-diag-YYYYMMDD-HHMMSS/...`).
            parts = info.filename.split("/", 1)
            rel = parts[1] if len(parts) == 2 else parts[0]
            ext = Path(rel).suffix.lower()
            if ext in FORBIDDEN_BUNDLE_EXTS:
                continue
            # Bound per-file read to 2 MiB in memory.
            raw = zf.read(info)[: 2 * 1024 * 1024]
            text = raw.decode("utf-8", errors="replace")
            files[rel] = text
            if rel == "manifest.json":
                try:
                    parsed = json.loads(text)
                    if isinstance(parsed, dict):
                        manifest = parsed
                except Exception:
                    pass
    return files, members, manifest


def append_repro_json_to_zip(zip_path: Path, repro_obj: dict[str, Any]) -> None:
    """Append sanitized `repro.json` inside the bundle zip's top-level folder."""
    with zipfile.ZipFile(zip_path, "r") as zf:
        names = zf.namelist()
    prefix = ""
    if names and "/" in names[0]:
        prefix = names[0].split("/", 1)[0] + "/"
    arcname = f"{prefix}repro.json"
    payload = collect_logs.sanitize_text(json.dumps(repro_obj, ensure_ascii=False, indent=2) + "\n")
    # Avoid duplicate entry if already present.
    if arcname in names:
        with tempfile.TemporaryDirectory(prefix="opd-rezip-") as td:
            tmp_zip = Path(td) / "rebuilt.zip"
            with zipfile.ZipFile(zip_path, "r") as zin, zipfile.ZipFile(tmp_zip, "w", compression=zipfile.ZIP_DEFLATED) as zout:
                for item in zin.infolist():
                    if item.filename == arcname:
                        continue
                    zout.writestr(item, zin.read(item.filename))
                zout.writestr(arcname, payload.encode("utf-8"))
            shutil.move(str(tmp_zip), str(zip_path))
    else:
        with zipfile.ZipFile(zip_path, "a", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr(arcname, payload.encode("utf-8"))


def _get_file(files: dict[str, str], *candidates: str) -> str:
    for name in candidates:
        if name in files and files[name].strip():
            return files[name]
    return ""


def _extract_build_info(files: dict[str, str], manifest: dict[str, Any]) -> str:
    if isinstance(manifest.get("build_info"), str) and manifest["build_info"].strip():
        return manifest["build_info"].strip()
    for name in ("ssh-diag.txt", "local-diag.txt", "sysctls.txt"):
        txt = files.get(name, "")
        m = re.search(r"=== (?:kern\.opd2515\.)?build_info ===\s*\n([^\n]+)", txt)
        if m and m.group(1).strip() and "<unavailable>" not in m.group(1) and "unknown oid" not in m.group(1).lower():
            return m.group(1).strip()
    ser = files.get("serial-console.log", "")
    m = re.search(r"\[opd-id\]\s*([^\r\n]+)", ser)
    if m:
        return m.group(1).strip()
    summary = files.get("SUMMARY.md", "")
    m = re.search(r"构建指纹\*\*:\s*`([^`]+)`", summary)
    if m:
        return m.group(1).strip()
    return ""


def infer_topic(explicit_topic: str, files: dict[str, str], title: str, actual: str) -> str:
    if explicit_topic and explicit_topic != "auto":
        return explicit_topic
    blob = "\n".join(
        [
            title,
            actual,
            files.get("SUMMARY.md", "")[:2000],
            files.get("reports-summary.txt", "")[:2000],
            files.get("ips-summary.txt", "")[:2000],
            files.get("build-env.txt", "")[:2000],
            files.get("gpu-metal-log-repro.txt", "")[:1500],
            files.get("gpu-metal-log.txt", "")[:1500],
        ]
    ).lower()
    if "build-log-tail.txt" in files or "mismatch" in files.get("build-env.txt", "").lower():
        return "build"
    if "kernel_panic" in blob or "panic(" in blob or "smmu_err=" in blob and "smmu_err=0" not in blob:
        return "crash"
    if any(k in blob for k in ("native-metal", "nativeadrenometal", "impeller", "metal", "shader", "白屏", "掉帧", "gpu")):
        return "gpu"
    if any(k in blob for k in ("airdrop", "awdl", "wcn7750", "wpss", "wifi", "wi-fi", "wpa3", "断流")):
        return "wifi"
    if any(k in blob for k in ("bluetooth", "qbt", "a2dp", "hfp", "蓝牙")):
        return "bluetooth"
    if any(k in blob for k in ("displayport", "alt-mode", "usb-c", "xhci", "otg", "扩展坞", "外接屏", "dp ")):
        return "usb"
    if any(k in blob for k in ("supervooc", "fastchg", "pps", "battery", "快充", "电池", "发热", "休眠", "息屏")):
        return "power"
    if any(k in blob for k in ("touch", "keyboard", "pencil", "stylus", "虚拟键盘", "触控", "手写笔", "旋屏")):
        return "touch"
    if any(k in blob for k in ("audio", "speaker", "microphone", "扬声器", "麦克风", "音频", "无声")):
        return "audio"
    if any(k in blob for k in ("fastboot", "shngroot", "unixnu", "boot", "黑屏", "开机")):
        return "boot"
    return "other"


def infer_stage(explicit_stage: str, topic: str, files: dict[str, str], triage: list[dict[str, Any]]) -> str:
    if explicit_stage:
        key = explicit_stage.strip().upper()[:1]
        if key in STAGE_LABELS:
            return key
    codes = {f["code"] for f in triage}
    if "abl_fastboot" in codes or "pins_mismatch" in codes or topic == "build":
        return "A"
    if "kernel_panic" in codes:
        if "ssh-diag.txt" in files or "local-diag.txt" in files or "hardware.json" in files:
            return "D"
        return "C"
    if topic == "boot" and "ssh-diag.txt" not in files and "local-diag.txt" not in files:
        return "C"
    return "E"


def run_local_triage(files: dict[str, str], manifest: dict[str, Any]) -> list[dict[str, Any]]:
    """Deterministic local rule-based triage before filing an issue."""
    findings: list[dict[str, Any]] = []
    meta = manifest.get("meta") if isinstance(manifest.get("meta"), dict) else {}

    # 1. Wrong Fastboot mode (stock Android ABL instead of GBL canoe)
    prod = str(meta.get("fastboot_product") or "")
    if not prod and "fastboot-getvar.txt" in files:
        m = re.search(r"product:\s*(\S+)", files["fastboot-getvar.txt"])
        if m:
            prod = m.group(1).strip()
    if prod and prod != "canoe":
        findings.append(
            {
                "code": "abl_fastboot",
                "severity": "blocker",
                "suppress_new_issue": True,
                "summary": f"Fastboot product 为 `{prod}` 而非 `canoe`（误进了原厂 Android ABL Fastboot）。",
                "remediation": "不要使用原厂 ABL Fastboot 入口或「音量下+电源键」；请关机后按住「音量上键 + 电源键」看到 Entering Boot Menu 松手，在 Boot Menu 选中 Enter Fastboot。",
            }
        )

    # 2. Dirty / custom build check
    build_info = _extract_build_info(files, manifest)
    if "dirty=1" in build_info or "-dirty" in build_info or str(meta.get("repo_dirty")) == "true":
        findings.append(
            {
                "code": "dirty_build",
                "severity": "info",
                "suppress_new_issue": False,
                "summary": "当前为包含本地未提交改动的构建（`dirty build`）。",
                "remediation": "提交 Issue 时将自动标注 `dirty-build`；若能复现，建议同时确认纯净 `origin/main` 是否同样复现。",
            }
        )

    # 3. Missing external firmware on tablet
    diag_txt = _get_file(files, "ssh-diag.txt", "local-diag.txt", "firmware.json")
    if diag_txt and ("=== firmware ===" in diag_txt or "firmware.json" in files):
        missing_fw: list[str] = []
        if "firmware.json" in files:
            try:
                fw_rows = json.loads(files["firmware.json"])
                for row in fw_rows:
                    if isinstance(row, dict) and row.get("exists") is False and row.get("name"):
                        missing_fw.append(str(row["name"]))
            except Exception:
                pass
        else:
            fw_sec = diag_txt.split("=== firmware ===", 1)[1].split("=== ips ===", 1)[0]
            for fw in ("vpu40_1v.mbn", "sensors_registry.bin"):
                if fw not in fw_sec:
                    missing_fw.append(fw)
        if missing_fw:
            findings.append(
                {
                    "code": "missing_external_firmware",
                    "severity": "warning",
                    "suppress_new_issue": False,
                    "summary": f"平板 `~/Library/Firmware/` 缺少外置固件：`{', '.join(missing_fw)}`。",
                    "remediation": "若问题与视频硬解或自动旋屏/传感器有关，请先按 `docs/FIRST_TIME_INSTALL.md` 运行 `scripts/extract_vendor_fw.sh` 补齐固件。",
                }
            )

    # 4. Build .pins mismatch
    build_env = files.get("build-env.txt", "")
    mismatches = re.findall(r"^\s*MISMATCH\s+(\S+.*)$", build_env, re.M)
    if mismatches:
        findings.append(
            {
                "code": "pins_mismatch",
                "severity": "warning",
                "suppress_new_issue": False,
                "summary": f"检测到 {len(mismatches)} 个本地固件与 `board/opd2515/configs/*.pins` 校验不一致。",
                "remediation": "请核对原厂 ColorOS 基线版本是否与基线 `OPD2515_16.0.8.310(CN01)` 不同；Issue 中已自动附带脱敏的 SHA-256 与字节数对比。",
            }
        )

    # 5. Kernel panic
    reports = _get_file(files, "reports-summary.txt", "ips-summary.txt")
    serial = files.get("serial-console.log", "")
    if "KERNEL_PANIC" in reports or "PANIC" in serial or "panic(" in serial:
        findings.append(
            {
                "code": "kernel_panic",
                "severity": "warning",
                "suppress_new_issue": False,
                "summary": "现场日志检测到内核 Panic（`panic-*.ips` 或串口 `PANIC`）。",
                "remediation": "已自动提取核心 Panic 栈进 Issue 正文。",
            }
        )

    # 6. SMMU fault
    smmu_hits = re.findall(r"smmu_err=(\d+)", serial + "\n" + files.get("SUMMARY.md", "") + "\n" + files.get("repro-diff.txt", ""))
    smmu_max = max((int(x) for x in smmu_hits), default=0)
    if smmu_max > 0:
        findings.append(
            {
                "code": "smmu_fault",
                "severity": "warning",
                "suppress_new_issue": False,
                "summary": f"检测到 SMMU 硬件错误计数 `smmu_err={smmu_max}`。",
                "remediation": "已保留 SMMU 现场状态与内核日志。",
            }
        )

    # 7. opd-hw-check [FAIL]
    if "[FAIL]" in diag_txt:
        fail_lines = [ln.strip() for ln in diag_txt.splitlines() if "[FAIL]" in ln][:5]
        findings.append(
            {
                "code": "hw_check_fail",
                "severity": "warning",
                "suppress_new_issue": False,
                "summary": f"`opd-hw-check --doctor` 存在 {len(fail_lines)} 项 `[FAIL]`：" + " ; ".join(fail_lines[:2]),
                "remediation": "请一并关注上述硬件体检失败项。",
            }
        )

    # 8. Repro window new crashes
    repro_cnt = int(str(meta.get("repro_new_reports_count") or "0") or "0")
    if repro_cnt > 0:
        findings.append(
            {
                "code": "repro_new_crashes",
                "severity": "warning",
                "suppress_new_issue": False,
                "summary": f"复现录制窗口 `[T0, T1]` 内新产生 {repro_cnt} 份崩溃/卡死报告：`{meta.get('repro_new_reports', '')}`。",
                "remediation": "高价值现场！已优先提取新增崩溃栈与 `[T0, T1]` 增量日志。",
            }
        )

    # 9. AdrenoMetal / GPU shader rejections
    gpu_log = _get_file(files, "gpu-metal-log-repro.txt", "gpu-metal-log.txt", "unified-log-repro.txt")
    if gpu_log and any(k in gpu_log.lower() for k in ("reject", "unsupported", "failed", "error", "fault")):
        metal_errs = [
            ln.strip()
            for ln in gpu_log.splitlines()
            if ("native-metal:" in ln or "NativeAdrenoMetal" in ln)
            and any(w in ln.lower() for w in ("reject", "unsupported", "fail", "error", "null", "invalid"))
        ]
        if metal_errs:
            findings.append(
                {
                    "code": "metal_shader_reject",
                    "severity": "info",
                    "suppress_new_issue": False,
                    "summary": f"捕获到 {len(metal_errs)} 条 `NativeAdrenoMetal` 异常/拒绝日志。",
                    "remediation": "已聚合去重并折叠进 Issue 现场日志。",
                }
            )

    return findings


def extract_search_queries(title: str, topic: str, files: dict[str, str], triage: list[dict[str, Any]]) -> list[str]:
    """Derive 1-3 focused GitHub issue search queries from diagnostic evidence."""
    queries: list[str] = []
    # Imported diagnostic bundles may contain unsanitized data. Clean all source
    # text before splitting it into keywords so credentials cannot leak as tokens.
    title = collect_logs.sanitize_text(title)
    reports = collect_logs.sanitize_text(_get_file(files, "reports-summary.txt", "ips-summary.txt"))
    if "KERNEL_PANIC" in reports:
        m = re.search(r"panic\([^)]+\):\s*([^\n]{6,60})", reports)
        if m:
            tok = re.sub(r"0x[0-9a-fA-F]+", "", m.group(1)).strip()
            words = [w for w in re.findall(r"[A-Za-z0-9_]{3,}", tok)][:4]
            if words:
                queries.append(" ".join(words))
    # Crashing process name
    m_proc = re.search(r"^\s*-\s+([A-Za-z0-9._\-]{3,28})\s+count=\d+", reports, re.M)
    if m_proc and m_proc.group(1) not in ("KERNEL_PANIC", "ReportCrash"):
        queries.append(m_proc.group(1))

    # .pins mismatch or build-log firmware/file identifier
    build_env = collect_logs.sanitize_text(files.get("build-env.txt", ""))
    m_pin = re.search(r"^\s*MISMATCH\s+(\S+)", build_env, re.M)
    if m_pin:
        queries.append(Path(m_pin.group(1)).name)
    else:
        fw_or_sym = re.search(
            r"\b([A-Za-z0-9_\-]+\.(?:mbn|bin|elf|pins|efi|swift|cpp|py))\b",
            title + "\n" + collect_logs.sanitize_text(files.get("build-log-tail.txt", ""))[:2000],
        )
        if fw_or_sym:
            queries.append(fw_or_sym.group(1))

    # Title keywords
    clean_title = re.sub(r"^\[[^\]]+\]\s*", "", title).strip()
    if clean_title:
        # Keep up to 4 meaningful tokens.
        tokens = re.findall(r"[A-Za-z0-9_.\-]{3,}|[\u4e00-\u9fff]{2,}", clean_title)[:4]
        if tokens:
            queries.append(" ".join(tokens))

    if not queries and topic and topic not in ("auto", "other"):
        queries.append(topic)

    # Deduplicate preserving order.
    dedup: list[str] = []
    for q in queries:
        qn = q.strip()
        if qn and qn not in dedup:
            dedup.append(qn)
    return dedup[:3]


def search_duplicate_issues(
    repo: str,
    queries: list[str],
    allow_network: bool = True,
) -> list[dict[str, Any]]:
    """Read-only search for potentially duplicate open/closed GitHub issues."""
    if not allow_network or not queries:
        return []

    seen: dict[int, dict[str, Any]] = {}
    gh_bin = shutil.which("gh")

    for q in queries:
        # Search is an outbound request even in draft mode. Skip any query that
        # would require redaction or still fails the independent privacy audit.
        if collect_logs.sanitize_text(q) != q or audit_privacy_leaks(q):
            continue
        items: list[dict[str, Any]] = []
        used_gh = False
        if gh_bin:
            rc, out, _ = collect_logs.run_cmd(
                [
                    gh_bin,
                    "issue",
                    "list",
                    "-R",
                    repo,
                    "--state",
                    "all",
                    "--search",
                    q,
                    "--limit",
                    "6",
                    "--json",
                    "number,title,state,url,labels",
                ],
                timeout=8.0,
            )
            if rc == 0 and out.strip():
                try:
                    parsed = json.loads(out)
                    if isinstance(parsed, list):
                        used_gh = True
                        for it in parsed:
                            items.append(
                                {
                                    "number": int(it["number"]),
                                    "title": str(it.get("title", "")),
                                    "state": str(it.get("state", "")).upper(),
                                    "url": str(it.get("url", "")),
                                    "labels": [lb.get("name", "") for lb in (it.get("labels") or []) if isinstance(lb, dict)],
                                    "matched_query": q,
                                }
                            )
                except Exception:
                    pass
        if not used_gh:
            # Public read-only GitHub Search API fallback (no token required).
            qs = urllib.parse.quote(f"repo:{repo} is:issue {q}")
            url = f"https://api.github.com/search/issues?q={qs}&per_page=6"
            req = urllib.request.Request(
                url,
                headers={"Accept": "application/vnd.github+json", "User-Agent": "opd2515-report-issue/1.0"},
            )
            try:
                with urllib.request.urlopen(req, timeout=6.0) as resp:
                    data = json.loads(resp.read().decode("utf-8", "replace"))
                    for it in (data.get("items") or []):
                        items.append(
                            {
                                "number": int(it["number"]),
                                "title": str(it.get("title", "")),
                                "state": str(it.get("state", "")).upper(),
                                "url": str(it.get("html_url", "")),
                                "labels": [lb.get("name", "") for lb in (it.get("labels") or []) if isinstance(lb, dict)],
                                "matched_query": q,
                            }
                        )
            except (urllib.error.URLError, TimeoutError, ValueError, OSError):
                continue

        for it in items:
            num = it["number"]
            if num not in seen:
                seen[num] = it

    # Prefer OPEN issues first, then newest issue numbers.
    return sorted(seen.values(), key=lambda x: (0 if x["state"] == "OPEN" else 1, -x["number"]))[:8]


def _truncate_block(text: str, max_chars: int, tail: bool = False) -> str:
    text = text.strip()
    if len(text) <= max_chars:
        return text
    marker = "\n... [truncated; full log in local opd2515-diag-*.zip] ...\n"
    keep = max(200, max_chars - len(marker))
    if tail:
        return marker.lstrip() + text[-keep:]
    return text[:keep] + marker.rstrip()


def _aggregate_metal_errors(gpu_text: str, limit: int = 30) -> str:
    counts: dict[str, int] = {}
    order: list[str] = []
    for raw in gpu_text.splitlines():
        if "native-metal:" not in raw and "NativeAdrenoMetal" not in raw:
            continue
        # Strip leading timestamp/pid prefix so identical messages collapse cleanly.
        m = re.search(r"(native-metal:.*|NativeAdrenoMetal.*)$", raw)
        msg = (m.group(1) if m else raw).strip()
        if msg not in counts:
            order.append(msg)
            counts[msg] = 1
        else:
            counts[msg] += 1
    if not order:
        return ""
    lines = [f"[x{counts[m]:3d}] {m}" for m in sorted(order, key=lambda k: -counts[k])[:limit]]
    return "\n".join(lines)


def _extract_hw_check_section(diag_txt: str) -> str:
    if "=== opd-hw-check --doctor ===" not in diag_txt:
        return ""
    sec = diag_txt.split("=== opd-hw-check --doctor ===", 1)[1]
    sec = sec.split("\n=== ", 1)[0]
    return sec.strip()


def render_issue_markdown(
    *,
    title: str,
    stage: str,
    topic: str,
    device_spec: str,
    trigger_steps: list[str],
    frequency: str,
    expected: str,
    actual: str,
    ai_note: str,
    ai_agent: str,
    bundle_zip: Path,
    bundle_sha256: str,
    files: dict[str, str],
    manifest: dict[str, Any],
    triage: list[dict[str, Any]],
    duplicates: list[dict[str, Any]],
) -> tuple[str, dict[str, Any]]:
    """Render a structured, privacy-sanitized, budget-capped GitHub issue body."""
    build_info = _extract_build_info(files, manifest)
    meta = manifest.get("meta") if isinstance(manifest.get("meta"), dict) else {}
    mode = str(manifest.get("mode") or "imported-zip")
    is_dirty = any(f["code"] == "dirty_build" for f in triage)
    has_repro = bool(files.get("repro-diff.txt") or files.get("klog-delta.log"))

    report_meta = {
        "schema": "opd2515-report:v1",
        "topic": topic,
        "stage": stage,
        "dirty_build": is_dirty,
        "has_repro_window": has_repro,
        "has_diag_bundle": True,
        "mode": mode,
        "bundle_file": bundle_zip.name,
        "bundle_sha256_16": bundle_sha256[:16],
    }

    header_comment = (
        "<!-- opd2515-report: v1\n"
        f"topic: {topic}\n"
        f"stage: {stage}\n"
        f"dirty_build: {'true' if is_dirty else 'false'}\n"
        f"has_repro_window: {'true' if has_repro else 'false'}\n"
        f"has_diag_bundle: true\n"
        f"mode: {mode}\n"
        "-->"
    )

    parts: list[str] = [header_comment, ""]

    # 1. Environment & Fingerprint Table
    parts.append("### 1. 环境与构建指纹 / Environment")
    parts.append("")
    parts.append("| 项目 | 值 |")
    parts.append("|---|---|")
    parts.append(f"| **故障阶段** | {STAGE_LABELS.get(stage, stage)} |")
    parts.append(f"| **问题子系统** | `{topic}` |")
    parts.append(f"| **机型规格** | {collect_logs.sanitize_text(device_spec or 'OPPO Pad Mini (OPD2515)')} |")
    parts.append(f"| **构建指纹 (`build_info`)** | `{collect_logs.sanitize_text(build_info or 'unavailable (see build-env / host-info)')}` |")
    parts.append(f"| **采集通道** | `{collect_logs.sanitize_text(mode)}` |")
    if is_dirty:
        parts.append("| **构建纯净度** | `dirty-build`（含本地未提交改动） |")
    if meta.get("repo_head"):
        parts.append(f"| **宿主机仓库 Commit** | `{meta['repo_head']}` (dirty=`{meta.get('repo_dirty', '?')}`) |")
    if meta.get("unixnu_head"):
        parts.append(f"| **UniXNU Commit** | `{meta['unixnu_head']}` |")
    parts.append(f"| **本地脱敏诊断包** | `{bundle_zip.name}` (`sha256:{bundle_sha256[:16]}...`) |")
    parts.append("")

    # 2. Trigger Steps & Observed Behavior
    parts.append("### 2. 触发操作与现象 / Reproduction & Symptoms")
    parts.append("")
    parts.append(f"- **复现频率**: {FREQUENCY_LABELS.get(frequency, frequency)}")
    if trigger_steps:
        parts.append("- **触发操作步骤**:")
        for idx, step in enumerate(trigger_steps, 1):
            parts.append(f"  {idx}. {collect_logs.sanitize_text(step)}")
    else:
        parts.append("- **触发操作步骤**: _（未填写，请补充具体触发操作）_")
    if expected.strip():
        parts.append(f"- **预期行为**: {collect_logs.sanitize_text(expected.strip())}")
    if actual.strip():
        parts.append(f"- **实际现象**: {collect_logs.sanitize_text(actual.strip())}")
    parts.append("")

    # 3. Local Auto-Triage Findings
    if triage:
        parts.append("### 3. 自动分诊标记 / Auto-Triage Findings")
        parts.append("")
        for f in triage:
            parts.append(f"- **[{f['severity'].upper()}] `{f['code']}`**: {f['summary']}")
        parts.append("")

    # 4. SUMMARY.md
    summary_md = files.get("SUMMARY.md", "").strip()
    if summary_md:
        parts.append("### 4. 诊断摘要 / `SUMMARY.md`")
        parts.append("")
        parts.append(_truncate_block(summary_md, 3500))
        parts.append("")

    # 5. Prioritized Collapsible On-Scene Evidence Blocks (strict budget allocation)
    evidence_sections: list[tuple[str, str, int, bool]] = []
    # (label, content, max_chars, tail_mode)
    if files.get("repro-diff.txt", "").strip():
        evidence_sections.append(("复现录制窗口对照 (`repro-diff.txt`)", files["repro-diff.txt"], 2500, False))
    if files.get("klog-delta.log", "").strip():
        evidence_sections.append(("复现窗口 `[T0, T1]` 内核增量日志 (`klog-delta.log`)", files["klog-delta.log"], 5000, True))

    reports_txt = _get_file(files, "reports-summary.txt", "ips-summary.txt")
    if reports_txt and "(no .ips crash reports found)" not in reports_txt:
        evidence_sections.append(("崩溃 / 内核 Panic 现场 (`reports-summary.txt`)", reports_txt, 6000, False))

    hang_txt = files.get("hang-summary.txt", "")
    if hang_txt and "(no .spin" not in hang_txt.lower():
        evidence_sections.append(("卡死 / 高负载栈摘要 (`hang-summary.txt`)", hang_txt, 3000, False))

    if files.get("build-env.txt", "").strip():
        evidence_sections.append(("本地构建环境与 `.pins` 核验 (`build-env.txt`)", files["build-env.txt"], 4000, False))
    if files.get("build-log-tail.txt", "").strip():
        evidence_sections.append(("构建 / 审计失败日志尾部 (`build-log-tail.txt`)", files["build-log-tail.txt"], 4500, True))

    diag_txt = _get_file(files, "ssh-diag.txt", "local-diag.txt")
    hw_sec = _extract_hw_check_section(diag_txt)
    if hw_sec:
        evidence_sections.append(("硬件体检 (`opd-hw-check --doctor`)", hw_sec, 2500, False))

    gpu_txt = _get_file(files, "gpu-metal-log-repro.txt", "gpu-metal-log.txt")
    metal_agg = _aggregate_metal_errors(gpu_txt)
    if metal_agg:
        evidence_sections.append(("GPU / NativeAdrenoMetal 报错聚合", metal_agg, 3000, False))

    if files.get("topic-diag.txt", "").strip():
        evidence_sections.append((f"子系统专项诊断 (`topic-diag.txt`: {topic})", files["topic-diag.txt"], 3000, True))

    ulog_txt = _get_file(files, "unified-log-repro.txt", "unified-log-5m.txt")
    if ulog_txt and "(no recent unified log" not in ulog_txt:
        evidence_sections.append(("去噪系统错误日志 (`unified-log`)", ulog_txt, 3200, True))

    if files.get("serial-console.log", "").strip():
        evidence_sections.append(("USB-C 串口日志尾部 (`serial-console.log`)", files["serial-console.log"], 3200, True))
    elif files.get("klog-current.log", "").strip() and not files.get("klog-delta.log", "").strip():
        evidence_sections.append(("内核黑匣子日志尾部 (`klog-current.log`)", files["klog-current.log"], 3200, True))

    if evidence_sections:
        parts.append("### 5. 现场日志证据 / On-Scene Evidence")
        parts.append("")
        current_len = sum(len(p) + 1 for p in parts)
        reserve_footer = 1600 + len(ai_note)
        for label, content, cap, use_tail in evidence_sections:
            remaining = MAX_ISSUE_BODY_CHARS - reserve_footer - current_len
            if remaining < 500:
                parts.append(f"- _（剩余片段 `{label}` 因正文长度预算省略，完整内容见本地 `{bundle_zip.name}`）_")
                continue
            budget = min(cap, remaining - 140)
            excerpt = _truncate_block(collect_logs.sanitize_text(content), budget, tail=use_tail)
            block = f"<details>\n<summary>{label}</summary>\n\n```text\n{excerpt}\n```\n\n</details>\n"
            parts.append(block)
            current_len += len(block) + 1

    # 6. Optional AI Note (strictly isolated from collected raw facts)
    if ai_note.strip():
        parts.append("### 6. AI 初步观察（仅供参考，非最终根因） / Preliminary AI Notes")
        parts.append("")
        parts.append("> 以下内容由 AI 助手基于上述现场日志整理，**尚未经维护者证实**，请以上方原始日志证据为准。")
        parts.append("")
        parts.append(collect_logs.sanitize_text(ai_note.strip()))
        parts.append("")

    # Footer & compliance notice
    footer_meta = f"`opd2515-report: v1`"
    if ai_agent.strip():
        footer_meta += f" · AI-assisted formatting (`{collect_logs.sanitize_text(ai_agent.strip())}`)"
    parts.append("---")
    parts.append(
        f"<sub>Generated via {footer_meta} · 已通过本地脱敏与隐私防泄露审计（移除 SSID/BSSID/MAC/IP/用户名/序列号/邮箱/Token，排除输入法日志与专有固件）。"
        f"完整诊断包：`{bundle_zip.name}`（如需补充 raw `.ips` 或完整 `klog`，可直接将其拖入本 Issue 评论区）。</sub>"
    )

    if duplicates:
        report_meta["duplicate_numbers"] = [d["number"] for d in duplicates]

    body = collect_logs.sanitize_text("\n".join(parts).strip() + "\n")
    if len(body) > MAX_ISSUE_BODY_CHARS:
        body = _truncate_block(body, MAX_ISSUE_BODY_CHARS) + "\n"
    return body, report_meta


def audit_privacy_leaks(text: str, bundle_members: list[str] | None = None) -> list[dict[str, str]]:
    """Independent blocking audit for leftover secrets, PII, or proprietary binaries."""
    violations: list[dict[str, str]] = []

    for rule_name, pat in _LEAK_PATTERNS:
        for m in pat.finditer(text):
            sample = m.group(0)
            # Redact the sample itself in audit output so logs stay safe.
            masked = sample[:6] + "..." + sample[-4:] if len(sample) > 12 else "<match>"
            violations.append({"rule": rule_name, "detail": f"detected unredacted {rule_name} ({masked})"})
            break

    # Check leftover IPv4 addresses while ignoring version numbers (e.g. v0.5.0, 16.0.8.310, macOS 26.3.1.0).
    for m in _IPV4_RE.finditer(text):
        start = max(0, m.start() - 24)
        ctx = text[start : m.start()].lower()
        if any(tag in ctx for tag in ("opd2515_", "version", "darwin", "build", "v0.", "v1.", "macos", "release")):
            continue
        violations.append({"rule": "ipv4_address", "detail": "detected unredacted IPv4 address"})
        break

    if bundle_members:
        for mem in bundle_members:
            ext = Path(mem).suffix.lower()
            if ext in FORBIDDEN_BUNDLE_EXTS:
                violations.append(
                    {
                        "rule": "proprietary_binary",
                        "detail": f"diagnostic bundle contains forbidden binary file: {Path(mem).name}",
                    }
                )

    return violations


def build_web_prefill_url(
    *,
    repo: str,
    title: str,
    stage: str,
    version: str,
    summary_md: str,
    description_md: str,
) -> str:
    """Build a GitHub Issue Form URL prefilling `.github/ISSUE_TEMPLATE/bug_report.yml`."""
    base = f"https://github.com/{repo}/issues/new"
    stage_val = STAGE_LABELS.get(stage, STAGE_LABELS["E"])
    # Sanitize before truncation and URL encoding, particularly SUMMARY.md from
    # an imported archive (it does not necessarily match the sanitized draft).
    title = collect_logs.sanitize_text(title)
    version = collect_logs.sanitize_text(version)
    summary_md = collect_logs.sanitize_text(summary_md)
    description_md = collect_logs.sanitize_text(description_md)

    # Fit query string strictly under MAX_WEB_URL_CHARS so browsers/GitHub never 414.
    sum_budget = 1800
    desc_budget = 2200
    for _ in range(6):
        params = {
            "template": "bug_report.yml",
            "title": title[:160],
            "stage": stage_val,
            "version": version[:180],
            "summary": _truncate_block(summary_md, sum_budget),
            "description": _truncate_block(description_md, desc_budget),
        }
        url = base + "?" + urllib.parse.urlencode(params)
        if len(url) <= MAX_WEB_URL_CHARS:
            return url
        sum_budget = max(300, int(sum_budget * 0.65))
        desc_budget = max(400, int(desc_budget * 0.65))

    params = {
        "template": "bug_report.yml",
        "title": title[:120],
        "stage": stage_val,
        "version": version[:120],
        "summary": "（完整脱敏摘要已复制到剪贴板，请直接粘贴并拖入 opd2515-diag-*.zip）",
        "description": _truncate_block(description_md, 400),
    }
    return base + "?" + urllib.parse.urlencode(params)


def copy_to_clipboard(text: str) -> bool:
    sysname = platform.system()
    cmd: list[str] | None = None
    if sysname == "Darwin" and shutil.which("pbcopy"):
        cmd = ["pbcopy"]
    elif sysname == "Linux":
        if shutil.which("wl-copy"):
            cmd = ["wl-copy"]
        elif shutil.which("xclip"):
            cmd = ["xclip", "-selection", "clipboard"]
    elif sysname == "Windows" and shutil.which("clip"):
        cmd = ["clip"]
    if not cmd:
        return False
    try:
        p = subprocess.run(cmd, input=text.encode("utf-8"), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=4.0)
        return p.returncode == 0
    except Exception:
        return False


def _create_secret_gist(files: dict[str, str], bundle_name: str) -> tuple[str | None, str]:
    gh_bin = shutil.which("gh")
    if not gh_bin:
        return None, "gh CLI not found"
    description = collect_logs.sanitize_text(f"OPD2515 sanitized diagnostics ({bundle_name})")
    leaks = audit_privacy_leaks(description)
    if leaks:
        return None, f"privacy audit blocked gist description: {leaks[0]['detail']}"
    # Upload only sanitized plain-text high-value logs (never binaries).
    wanted = [
        "SUMMARY.md",
        "repro.json",
        "repro-diff.txt",
        "klog-delta.log",
        "reports-summary.txt",
        "ips-summary.txt",
        "hang-summary.txt",
        "build-env.txt",
        "build-log-tail.txt",
        "gpu-metal-log-repro.txt",
        "gpu-metal-log.txt",
        "unified-log-repro.txt",
        "unified-log-5m.txt",
        "topic-diag.txt",
        "process-snapshot.txt",
        "serial-console.log",
    ]
    with tempfile.TemporaryDirectory(prefix="opd-gist-") as td:
        paths: list[str] = []
        for fname in wanted:
            content = files.get(fname, "").strip()
            if not content:
                continue
            clean = collect_logs.sanitize_text(content)[:512 * 1024]
            leaks = audit_privacy_leaks(clean)
            if leaks:
                return None, f"privacy audit blocked gist upload for {fname}: {leaks[0]['detail']}"
            dst = Path(td) / fname
            dst.write_text(clean, encoding="utf-8")
            paths.append(str(dst))
        if not paths:
            return None, "no plain-text diagnostic files to upload"
        # Secret gist by default (never pass --public).
        rc, out, err = collect_logs.run_cmd(
            [gh_bin, "gist", "create", "--desc", description, *paths],
            timeout=25.0,
        )
        if rc != 0:
            return None, (err or out).strip()
        for ln in reversed(out.splitlines()):
            if ln.strip().startswith("https://"):
                return ln.strip(), ""
        return None, "gh gist create succeeded without returning a URL"


def _suggest_default_title(topic: str, files: dict[str, str], triage: list[dict[str, Any]]) -> str:
    codes = {f["code"] for f in triage}
    if "pins_mismatch" in codes:
        m = re.search(r"^\s*MISMATCH\s+(\S+)", files.get("build-env.txt", ""), re.M)
        fn = Path(m.group(1)).name if m else "固件"
        return f"[Bug] 本地构建 {fn} SHA-256 与 .pins 不一致"
    if "kernel_panic" in codes:
        return "[Bug] 内核 Panic（附脱敏现场日志）"
    reports = _get_file(files, "reports-summary.txt", "ips-summary.txt")
    m_proc = re.search(r"^\s*-\s+([A-Za-z0-9._\-]{3,28})\s+count=\d+", reports, re.M)
    if m_proc and m_proc.group(1) not in ("KERNEL_PANIC", "ReportCrash"):
        return f"[Bug] {m_proc.group(1)} 崩溃异常（附脱敏现场日志）"
    topic_cn = {
        "gpu": "GPU / Metal 渲染异常",
        "wifi": "Wi-Fi / AirDrop 异常",
        "bluetooth": "蓝牙异常",
        "usb": "USB-C / 外接屏 / 扩展坞异常",
        "audio": "音频 / 麦克风异常",
        "touch": "触控 / 虚拟键盘 / 手写笔异常",
        "power": "电池 / 快充 / 休眠异常",
        "boot": "引导 / 启动异常",
        "build": "本地构建 / 装机异常",
        "crash": "系统崩溃 / 卡死异常",
    }.get(topic, "待补充具体现象")
    return f"[Bug] {topic_cn}"


def _parse_steps(raw_steps: list[str]) -> list[str]:
    steps: list[str] = []
    for item in raw_steps:
        for part in re.split(r"[\r\n]+|\s*\|\s*", item):
            s = re.sub(r"^\s*\d+[.)、]\s*", "", part).strip()
            if s:
                steps.append(s)
    return steps


def _interactive_fill(
    title: str,
    steps: list[str],
    frequency: str,
    expected: str,
    actual: str,
) -> tuple[str, list[str], str, str, str]:
    print("\n=== 补充触发操作与现象（直接回车可跳过）===")
    try:
        if not title:
            t = input("1) 问题简短标题: ").strip()
            if t:
                title = t
        if not steps:
            print("2) 触发操作步骤（每行一步，空行结束）:")
            idx = 1
            while True:
                ln = input(f"   步骤 {idx}: ").strip()
                if not ln:
                    break
                steps.append(ln)
                idx += 1
        if frequency == "unknown":
            f = input("3) 复现频率 [always/intermittent/once] (默认 intermittent): ").strip().lower()
            if f in FREQUENCY_LABELS:
                frequency = f
        if not expected:
            expected = input("4) 预期行为: ").strip()
        if not actual:
            actual = input("5) 实际现象: ").strip()
    except EOFError:
        pass
    return title, steps, frequency, expected, actual


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Collect sanitized OPD2515 on-scene logs, run triage & dedup, and prepare/submit a GitHub issue."
    )
    # Collection / input options
    ap.add_argument("--bundle", default="", help="Use an existing sanitized opd2515-diag-*.zip instead of collecting live")
    ap.add_argument("--ssh", default="", help="Explicit SSH target (auto-discovers USB-C ECM IPv6 if omitted)")
    ap.add_argument("--local", action="store_true", help="Collect directly on OPD2515 tablet (auto-detected if running on tablet)")
    ap.add_argument("--port", default="", help="Explicit USB-C serial port")
    ap.add_argument("--serial-only", action="store_true", help="Only capture USB-C serial console")
    ap.add_argument("--watch", type=float, default=0.0, help="Extra seconds to listen on serial")
    ap.add_argument("--repro", action="store_true", help="Capture T0 -> reproduce -> T1 delta window")
    ap.add_argument("--repro-wait", type=float, default=0.0, help="Non-interactive wait seconds between T0 and T1")
    ap.add_argument("--repro-cmd", default="", help="Optional command executed between T0 and T1 in --repro mode")
    ap.add_argument("--build-env", action="store_true", help="Include local git/toolchain/.pins verification state")
    ap.add_argument("--build-log", default="", help="Path to a failed build/audit log file")

    # Structured issue details
    ap.add_argument("--title", default="", help="Issue title (prefixed with [Bug] automatically if omitted)")
    ap.add_argument("--stage", default="", help="Failure stage A/B/C/D/E (auto-inferred if omitted)")
    ap.add_argument("--topic", choices=collect_logs.VALID_TOPICS, default="auto", help="Subsystem focus")
    ap.add_argument("--device-spec", default="OPPO Pad Mini (OPD2515)", help="Device spec e.g. 'OPD2515 12GB/512GB · ESP 双系统'")
    ap.add_argument("--trigger-step", action="append", default=[], help="Reproduction step (repeatable or '|'-separated)")
    ap.add_argument("--frequency", choices=list(FREQUENCY_LABELS.keys()), default="unknown", help="Repro frequency")
    ap.add_argument("--expected", default="", help="Expected behavior")
    ap.add_argument("--actual", default="", help="Actual observed behavior")
    ap.add_argument("--ai-note", default="", help="Optional preliminary AI observation (isolated from raw facts)")
    ap.add_argument("--ai-agent", default="", help="Optional AI tool/model name for transparency")
    ap.add_argument("--interactive", action="store_true", help="Prompt interactively for missing trigger steps/details")

    # Dedup & submission options
    ap.add_argument("--repo", default=DEFAULT_REPO, help=f"Target GitHub repository (default: {DEFAULT_REPO})")
    ap.add_argument("--no-network", action="store_true", help="Skip GitHub duplicate search")
    ap.add_argument("--submit", choices=("dry-run", "gh", "web"), default="dry-run", help="Submission channel (default: dry-run)")
    ap.add_argument("--comment-on", type=int, default=0, help="With --submit gh, append as a comment to an existing issue #N")
    ap.add_argument("--attach-gist", action="store_true", help="With --submit gh --confirm, upload sanitized plain-text logs as a Secret Gist")
    ap.add_argument("--open", dest="open_browser", action="store_true", help="With --submit web, open browser and highlight .zip in Finder")
    ap.add_argument("--confirm", action="store_true", help="Explicit confirmation required to actually post via --submit gh")
    ap.add_argument("--out-dir", default="", help="Directory for output bundle, issue-draft.md, and issue-meta.json")
    ap.add_argument("--json", dest="as_json", action="store_true", help="Print machine-readable JSON summary to stdout")

    args = ap.parse_args(argv)

    stamp = _dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    out_dir = Path(args.out_dir).expanduser() if args.out_dir else Path.cwd() / f"opd2515-report-{stamp}"
    out_dir.mkdir(parents=True, exist_ok=True)

    # 1. Obtain diagnostic bundle
    bundle_zip: Path
    if args.bundle:
        bundle_zip = Path(args.bundle).expanduser().resolve()
        if not bundle_zip.is_file():
            print(f"ERROR: diagnostic bundle not found: {bundle_zip}", file=sys.stderr)
            return 2
    else:
        bundle_zip = out_dir / f"opd2515-diag-{stamp}.zip"
        c_argv: list[str] = ["--out", str(bundle_zip), "--topic", args.topic]
        use_local = args.local or (not args.ssh and not args.serial_only and not args.port and collect_logs.is_running_on_opd2515())
        if use_local:
            c_argv.append("--local")
        elif args.ssh:
            c_argv += ["--ssh", args.ssh]
        elif not args.serial_only:
            c_argv.append("--auto-ecm-ssh")
        if args.port:
            c_argv += ["--port", args.port]
        if args.serial_only:
            c_argv.append("--serial-only")
        if args.watch > 0:
            c_argv += ["--watch", str(args.watch)]
        if args.repro:
            c_argv.append("--repro")
            if args.repro_wait > 0:
                c_argv += ["--repro-wait", str(args.repro_wait)]
            if args.repro_cmd:
                c_argv += ["--repro-cmd", args.repro_cmd]
        if args.build_env:
            c_argv.append("--build-env")
        if args.build_log:
            c_argv += ["--build-log", args.build_log]
        if args.actual or args.title:
            c_argv += ["--note", (args.title or args.actual)[:200]]

        if args.as_json:
            with contextlib.redirect_stdout(sys.stderr):
                rc = collect_logs.main(c_argv)
        else:
            rc = collect_logs.main(c_argv)
        if rc != 0 or not bundle_zip.is_file():
            print(f"ERROR: collect_logs failed (rc={rc})", file=sys.stderr)
            return rc or 1

    # 2. Parse bundle & run local triage
    files, members, manifest = load_bundle_zip(bundle_zip)
    triage = run_local_triage(files, manifest)

    steps = _parse_steps(args.trigger_step)
    title = args.title.strip()
    frequency = args.frequency
    expected = args.expected.strip()
    actual = args.actual.strip()
    if args.interactive:
        title, steps, frequency, expected, actual = _interactive_fill(title, steps, frequency, expected, actual)

    topic = infer_topic(args.topic, files, title, actual)
    stage = infer_stage(args.stage, topic, files, triage)
    if not title:
        title = _suggest_default_title(topic, files, triage)
    elif not title.startswith("["):
        title = f"[Bug] {title}"
    title = collect_logs.sanitize_text(title)

    # Persist structured repro.json inside newly-created bundles (and always alongside draft)
    repro_obj = {
        "schema": "opd2515-repro-v1",
        "timestamp": stamp,
        "title": title,
        "stage": stage,
        "stage_label": STAGE_LABELS.get(stage, stage),
        "topic": topic,
        "device_spec": collect_logs.sanitize_text(args.device_spec),
        "frequency": frequency,
        "trigger_steps": [collect_logs.sanitize_text(s) for s in steps],
        "expected": collect_logs.sanitize_text(expected),
        "actual": collect_logs.sanitize_text(actual),
        "repro_window_used": bool(files.get("repro-diff.txt") or files.get("klog-delta.log")),
    }
    (out_dir / "repro.json").write_text(
        json.dumps(repro_obj, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    if not args.bundle:
        append_repro_json_to_zip(bundle_zip, repro_obj)
        files["repro.json"] = (out_dir / "repro.json").read_text(encoding="utf-8")

    bundle_sha = _sha256_file(bundle_zip)

    # 3. Duplicate issue search (read-only)
    queries = extract_search_queries(title, topic, files, triage)
    duplicates = search_duplicate_issues(args.repo, queries, allow_network=not args.no_network)
    suggest_comment_on = next((d["number"] for d in duplicates if d["state"] == "OPEN"), None)

    # 4. Render structured Markdown draft
    body_md, report_meta = render_issue_markdown(
        title=title,
        stage=stage,
        topic=topic,
        device_spec=args.device_spec,
        trigger_steps=steps,
        frequency=frequency,
        expected=expected,
        actual=actual,
        ai_note=args.ai_note,
        ai_agent=args.ai_agent,
        bundle_zip=bundle_zip,
        bundle_sha256=bundle_sha,
        files=files,
        manifest=manifest,
        triage=triage,
        duplicates=duplicates,
    )

    # 5. Blocking pre-flight privacy & proprietary-binary leak audit
    # Audit the Markdown submission and structured reproduction; web fields are
    # audited separately after building the URL below.
    violations = audit_privacy_leaks(body_md + "\n" + json.dumps(repro_obj, ensure_ascii=False), bundle_members=members)

    build_info = _extract_build_info(files, manifest)
    version_field = f"{args.device_spec} · {build_info[:90]}" if build_info else args.device_spec
    desc_short_lines = []
    if steps:
        desc_short_lines.append("**触发步骤**:")
        for i, s in enumerate(steps, 1):
            desc_short_lines.append(f"{i}. {s}")
    if expected:
        desc_short_lines.append(f"\n**预期**: {expected}")
    if actual:
        desc_short_lines.append(f"**实际**: {actual}")
    if not desc_short_lines:
        desc_short_lines.append("（完整结构化反馈正文已复制到剪贴板，可直接粘贴）")

    web_url = build_web_prefill_url(
        repo=args.repo,
        title=title,
        stage=stage,
        version=collect_logs.sanitize_text(version_field),
        summary_md=files.get("SUMMARY.md", "") or body_md[:1500],
        description_md=collect_logs.sanitize_text("\n".join(desc_short_lines)),
    )

    # Audit the exact query values the browser would send, after decoding and
    # truncation. Never emit an openable prefill URL when the draft is blocked.
    for field, value in urllib.parse.parse_qsl(urllib.parse.urlsplit(web_url).query):
        for leak in audit_privacy_leaks(value):
            violations.append({"rule": leak["rule"], "detail": f"web prefill {field}: {leak['detail']}"})
    privacy_passed = not violations
    if not privacy_passed:
        web_url = ""

    draft_path = out_dir / "issue-draft.md"
    url_path = out_dir / "issue-url.txt"
    meta_path = out_dir / "issue-meta.json"

    draft_path.write_text(body_md, encoding="utf-8")
    url_path.write_text(web_url + "\n", encoding="utf-8")

    missing_fields: list[str] = []
    if not steps:
        missing_fields.append("trigger_steps")
    if not actual:
        missing_fields.append("actual")
    if frequency == "unknown":
        missing_fields.append("frequency")

    result: dict[str, Any] = {
        "schema": "opd2515-report-result-v1",
        "repo": args.repo,
        "title": title,
        "stage": stage,
        "stage_label": STAGE_LABELS.get(stage, stage),
        "topic": topic,
        "bundle_zip": str(bundle_zip),
        "bundle_sha256": bundle_sha,
        "draft_md": str(draft_path),
        "draft_chars": len(body_md),
        "web_url": web_url,
        "web_url_chars": len(web_url),
        "privacy_audit_passed": privacy_passed,
        "privacy_violations": violations,
        "triage_findings": triage,
        "suppress_new_issue": any(f.get("suppress_new_issue") for f in triage),
        "search_queries": queries,
        "duplicate_candidates": duplicates,
        "suggest_comment_on": suggest_comment_on,
        "missing_fields": missing_fields,
        "report_meta": report_meta,
        "submitted": False,
        "submitted_url": "",
        "gist_url": "",
    }

    # 6. Execute submission channel if requested
    exit_code = 0
    if not privacy_passed:
        result["submit_status"] = "blocked_by_privacy_audit"
        exit_code = 3
    elif args.submit == "gh":
        if not args.confirm:
            result["submit_status"] = "confirmation_required"
        else:
            gh_bin = shutil.which("gh")
            if not gh_bin:
                result["submit_status"] = "gh_missing"
                exit_code = 2
            else:
                final_body = body_md
                if args.attach_gist:
                    g_url, g_err = _create_secret_gist(files, bundle_zip.name)
                    if g_url:
                        result["gist_url"] = g_url
                        final_body += f"\n- **脱敏纯文本完整现场（Secret Gist）**: {g_url}\n"
                        draft_path.write_text(final_body, encoding="utf-8")
                    else:
                        result["gist_error"] = g_err
                if args.comment_on > 0:
                    rc, out, err = collect_logs.run_cmd(
                        [gh_bin, "issue", "comment", str(args.comment_on), "-R", args.repo, "--body-file", str(draft_path)],
                        timeout=20.0,
                    )
                else:
                    rc, out, err = collect_logs.run_cmd(
                        [
                            gh_bin,
                            "issue",
                            "create",
                            "-R",
                            args.repo,
                            "--title",
                            title,
                            "--label",
                            "bug",
                            "--body-file",
                            str(draft_path),
                        ],
                        timeout=20.0,
                    )
                if rc == 0:
                    result["submitted"] = True
                    result["submit_status"] = "submitted_gh"
                    for ln in reversed(out.splitlines()):
                        if ln.strip().startswith("https://"):
                            result["submitted_url"] = ln.strip()
                            break
                else:
                    result["submit_status"] = "gh_failed"
                    result["submit_error"] = (err or out).strip()
                    exit_code = 1
    elif args.submit == "web":
        result["clipboard_copied"] = copy_to_clipboard(body_md)
        result["submit_status"] = "web_prefill_ready"
        if args.open_browser:
            if platform.system() == "Darwin":
                collect_logs.run_cmd(["open", web_url], timeout=5.0)
                collect_logs.run_cmd(["open", "-R", str(bundle_zip)], timeout=5.0)
            elif platform.system() == "Linux" and shutil.which("xdg-open"):
                collect_logs.run_cmd(["xdg-open", web_url], timeout=5.0)
            elif platform.system() == "Windows":
                os.startfile(web_url)  # type: ignore[attr-defined]
            result["submit_status"] = "web_opened"
    else:
        result["submit_status"] = "dry_run"

    meta_path.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    if args.as_json:
        print(json.dumps(result, ensure_ascii=False, indent=2))
    else:
        print("\n=== OPD2515 Issue Report Prepared ===")
        print(f"Title     : {title}")
        print(f"Stage     : {STAGE_LABELS.get(stage, stage)}")
        print(f"Topic     : {topic}")
        print(f"Bundle    : {bundle_zip}")
        print(f"Draft MD  : {draft_path} ({len(body_md)} chars)")
        print(f"Privacy   : {'PASS' if privacy_passed else 'BLOCKED (' + '; '.join(v['detail'] for v in violations) + ')'}")
        if triage:
            print("Triage    :")
            for f in triage:
                print(f"  - [{f['severity'].upper()}] {f['summary']}")
                print(f"    -> {f['remediation']}")
        if duplicates:
            print("Possible duplicates:")
            for d in duplicates[:5]:
                print(f"  - #{d['number']} [{d['state']}] {d['title']} ({d['url']})")
        if missing_fields:
            print(f"Missing   : {', '.join(missing_fields)} (recommend passing --trigger-step / --actual / --frequency)")
        print(f"Status    : {result['submit_status']}")
        if result.get("submitted_url"):
            print(f"Issue URL : {result['submitted_url']}")
        elif args.submit == "web" or args.submit == "dry-run":
            print(f"Web URL   : {url_path} ({len(web_url)} chars)")
            if args.submit == "gh" and not args.confirm:
                print("NOTE      : Re-run with --confirm after reviewing issue-draft.md to post via gh.")

    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
