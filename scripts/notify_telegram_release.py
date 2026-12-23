#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Format and send GitHub Release announcements to Telegram via Bot API (stdlib only).

Designed for OPPO Pad Mini (OPD2515) macOS releases:
  - Default target `channel` posts to the official announcement channel
    (e.g. @opd2515_macos). When linked to a Telegram discussion supergroup
    (e.g. @opd2515_macos_chat), Telegram automatically forwards the post with
    discussion comments enabled, avoiding duplicate spam.
  - Supports `group` and `both` targets (auto-skipping duplicate group sends
    when `linked_chat_id` matches, unless `--force-duplicate` is set).
  - Supports `--dry-run`, `--pin`, `--silent`, and optional forum `thread_id`.
"""

from __future__ import annotations

import argparse
import html
import json
import os
import re
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any

TELEGRAM_MAX_LEN = 4096
DEFAULT_REPO = "GuangYiDing/OPPO-Pad-Mini-macOS-Release"
DEFAULT_CHANNEL_URL = "https://t.me/opd2515_macos"
DEFAULT_GROUP_URL = "https://t.me/opd2515_macos_chat"


def md_inline_to_tg_html(text: str) -> str:
    """Convert a single Markdown line (links, inline code, bold) to safe Telegram HTML."""
    placeholders: list[str] = []

    def stash(rendered: str) -> str:
        idx = len(placeholders)
        placeholders.append(rendered)
        return f"\x00PH{idx}\x00"

    # 1. Markdown links: [label](https://...)
    def repl_link(m: re.Match[str]) -> str:
        raw_label = m.group(1)
        url = m.group(2).strip()
        # Allow inline code inside link label: [`AdrenoMetal#7`](url)
        if raw_label.startswith("`") and raw_label.endswith("`") and len(raw_label) >= 2:
            label_html = f"<code>{html.escape(raw_label[1:-1], quote=False)}</code>"
        else:
            label_html = html.escape(raw_label, quote=False)
        href = html.escape(url, quote=True)
        return stash(f'<a href="{href}">{label_html}</a>')

    s = re.sub(r"\[([^\]]+)\]\((https?://[^)\s]+)\)", repl_link, text)

    # 2. Inline code: `...`
    def repl_code(m: re.Match[str]) -> str:
        return stash(f"<code>{html.escape(m.group(1), quote=False)}</code>")

    s = re.sub(r"`([^`]+)`", repl_code, s)

    # 3. Escape remaining raw HTML characters
    s = html.escape(s, quote=False)

    # 4. Bold: **...**
    s = re.sub(r"\*\*([^*]+)\*\*", r"<b>\1</b>", s)

    # 5. Restore stashed HTML fragments
    for idx, frag in enumerate(placeholders):
        s = s.replace(f"\x00PH{idx}\x00", frag)
    return s


def extract_section(body: str, heading_pattern: str) -> str:
    """Return the markdown text under the first H2 matching heading_pattern."""
    lines = body.replace("\r\n", "\n").splitlines()
    start: int | None = None
    for i, line in enumerate(lines):
        if re.match(r"^##\s+", line):
            if start is not None:
                return "\n".join(lines[start:i]).strip()
            if re.search(heading_pattern, line, re.IGNORECASE):
                start = i + 1
    if start is not None:
        return "\n".join(lines[start:]).strip()
    return ""


def extract_highlights(body: str, max_items: int = 12) -> list[tuple[str | None, list[str]]]:
    """Extract grouped (subheading, bullets) from the What's New section."""
    sec = extract_section(body, r"本次更新|What's New|更新内容|更新亮点")
    if not sec:
        sec = body.replace("\r\n", "\n")

    groups: list[tuple[str | None, list[str]]] = []
    cur_heading: str | None = None
    cur_bullets: list[str] = []
    total = 0

    for raw_line in sec.splitlines():
        line = raw_line.strip()
        if not line or line == "---":
            continue
        m_h3 = re.match(r"^###\s+(?:\d+\.\s*)?(.+)$", line)
        if m_h3:
            if cur_bullets:
                groups.append((cur_heading, cur_bullets))
                cur_bullets = []
            cur_heading = m_h3.group(1).strip()
            continue
        m_b = re.match(r"^[-*•]\s+(.+)$", line)
        if m_b:
            if total >= max_items:
                break
            cur_bullets.append(m_b.group(1).strip())
            total += 1
    if cur_bullets:
        groups.append((cur_heading, cur_bullets))
    return groups


def extract_contributors(body: str) -> list[str]:
    """Extract unique @handles from the Contributors section."""
    sec = extract_section(body, r"贡献者|Contributors")
    if not sec:
        return []
    seen: set[str] = set()
    handles: list[str] = []
    for m in re.finditer(r"@([A-Za-z0-9](?:[A-Za-z0-9-]{0,37}[A-Za-z0-9])?)", sec):
        handle = f"@{m.group(1)}"
        if handle.lower() not in seen:
            seen.add(handle.lower())
            handles.append(handle)
    return handles


def tg_visible_len(html_text: str) -> int:
    """Measure character length as Telegram Bot API enforces it (after HTML tag/entity parsing)."""
    plain = re.sub(r"<[^>]+>", "", html_text)
    return len(html.unescape(plain))


def format_release_html(
    *,
    tag: str,
    name: str,
    url: str,
    body: str,
    prerelease: bool = False,
    channel_url: str = DEFAULT_CHANNEL_URL,
    group_url: str = DEFAULT_GROUP_URL,
    max_len: int = TELEGRAM_MAX_LEN,
) -> str:
    """Build a compact, Telegram-safe HTML release announcement within max_len chars."""
    badge = "🧪" if prerelease else "🎉"
    kind = "尝鲜版发布" if prerelease else "正式发布"
    title_text = f"OPPO Pad Mini (OPD2515) 原生 macOS 27.3 — {tag} {kind}！"
    if name and tag not in name and len(name) <= 64:
        title_text = f"{name} ({tag})"

    header = f"{badge} <b>{html.escape(title_text, quote=False)}</b>"

    upgrade_block = (
        "⬆️ <b>安全升级提醒（100% 保留数据，严禁 <code>--init-data</code>）</b>\n"
        "• <b>存量用户</b>：先更新随行套件（<code>OPDTouchControl</code> + <code>opd-updaterd</code> / <code>OPDUnlock</code>），再用平板在线双槽 OTA 或 Mac 3 分钟重编升级。\n"
        "• <b>全新用户</b>：Release 仅分发纯开源组件与源码包，请按发布页「新增用户 0→1 装机指南」构建根盘与镜像。"
    )

    contributors = extract_contributors(body)
    contrib_line = ""
    if contributors:
        links = " ".join(
            f'<a href="https://github.com/{html.escape(h[1:], quote=True)}">{html.escape(h, quote=False)}</a>'
            for h in contributors[:16]
        )
        contrib_line = f"🙏 <b>感谢社区贡献者</b>：{links}"

    footer = (
        f'🔗 <b>完整更新说明与下载</b>：<a href="{html.escape(url, quote=True)}">{html.escape(url, quote=False)}</a>\n'
        f'📢 官方频道：{html.escape(channel_url, quote=False)} ｜ 💬 交流群：{html.escape(group_url, quote=False)}'
    )

    groups = extract_highlights(body)
    highlight_lines: list[str] = []
    if groups:
        highlight_lines.append("✨ <b>本次更新亮点</b>")
        for heading, bullets in groups:
            if heading:
                highlight_lines.append(f"\n<b>{md_inline_to_tg_html(heading)}</b>")
            for b in bullets:
                highlight_lines.append(f"• {md_inline_to_tg_html(b)}")

    def assemble(hl_lines: list[str]) -> str:
        parts = [header]
        if hl_lines:
            parts.append("\n".join(hl_lines))
        parts.append(upgrade_block)
        if contrib_line:
            parts.append(contrib_line)
        parts.append(footer)
        return "\n\n".join(parts)

    msg = assemble(highlight_lines)
    # Trim bullets from the end if the rendered text exceeds Telegram's 4096-character limit
    trimmed = False
    while tg_visible_len(msg) > max_len and len(highlight_lines) > 2:
        highlight_lines.pop()
        # Drop dangling section subheading if last item is a bold heading
        while len(highlight_lines) > 1 and highlight_lines[-1].startswith("\n<b>"):
            highlight_lines.pop()
        trimmed = True
        msg = assemble(highlight_lines + ["• …（更多详情请点击下方发布页查看）"])

    if trimmed and tg_visible_len(msg) > max_len:
        msg = assemble([])
    return msg


def telegram_api_call(
    token: str,
    method: str,
    payload: dict[str, Any],
    timeout: float = 20.0,
) -> dict[str, Any]:
    """Call a Telegram Bot API method with JSON body (never logs the token)."""
    endpoint = f"https://api.telegram.org/bot{token}/{method}"
    data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        endpoint,
        data=data,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            result = json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        err_body = exc.read().decode("utf-8", errors="replace")
        raise RuntimeError(f"Telegram API {method} HTTP {exc.code}: {err_body}") from None
    except urllib.error.URLError as exc:
        raise RuntimeError(f"Telegram API {method} network error: {exc.reason}") from None
    if not result.get("ok"):
        raise RuntimeError(f"Telegram API {method} failed: {result}")
    return result


def resolve_targets(
    *,
    target_mode: str,
    channel_id: str | None,
    group_id: str | None,
    group_thread_id: int | None,
    linked_chat_id: int | None = None,
    force_duplicate: bool = False,
) -> list[dict[str, Any]]:
    """Resolve destination chat dicts, preventing duplicate sends to a linked discussion group."""
    targets: list[dict[str, Any]] = []
    if target_mode in ("channel", "both"):
        if not channel_id:
            raise ValueError("TELEGRAM_CHANNEL_ID is required when target is 'channel' or 'both'")
        targets.append({"kind": "channel", "chat_id": channel_id, "thread_id": None})

    if target_mode in ("group", "both"):
        if not group_id:
            if target_mode == "group":
                raise ValueError("TELEGRAM_GROUP_ID is required when target is 'group'")
        else:
            is_linked_dup = (
                target_mode == "both"
                and not force_duplicate
                and linked_chat_id is not None
                and str(linked_chat_id) == str(group_id).strip()
            )
            if not is_linked_dup:
                targets.append({"kind": "group", "chat_id": group_id, "thread_id": group_thread_id})
    return targets


def fetch_github_release(repo: str, tag: str, gh_token: str | None = None) -> dict[str, Any]:
    """Fetch release metadata from GitHub REST API by tag name."""
    url = f"https://api.github.com/repos/{repo}/releases/tags/{urllib.parse.quote(tag, safe='')}"
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": "opd2515-telegram-release-notifier",
    }
    if gh_token:
        headers["Authorization"] = f"Bearer {gh_token}"
    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=20.0) as resp:
        return json.loads(resp.read().decode("utf-8"))


def load_release_payload(args: argparse.Namespace) -> dict[str, Any]:
    if args.release_json:
        raw = json.loads(Path(args.release_json).read_text(encoding="utf-8"))
        return raw.get("release", raw)

    event_path = os.environ.get("GITHUB_EVENT_PATH")
    if not args.tag and event_path and Path(event_path).is_file():
        event = json.loads(Path(event_path).read_text(encoding="utf-8"))
        if isinstance(event.get("release"), dict):
            return event["release"]

    if not args.tag:
        raise SystemExit("ERROR: Provide --tag <vX.Y.Z>, --release-json, or run inside a GitHub release event.")
    return fetch_github_release(args.repo, args.tag, os.environ.get("GITHUB_TOKEN"))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description="Send GitHub Release announcement to Telegram channel/group.")
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY", DEFAULT_REPO))
    ap.add_argument("--tag", default="", help="Release tag to fetch via GitHub API (e.g. v0.5.2)")
    ap.add_argument("--release-json", default="", help="Optional local GitHub release/event JSON file")
    ap.add_argument("--target", choices=("channel", "group", "both"), default="channel")
    ap.add_argument("--pin", action="store_true", help="Pin the sent announcement message")
    ap.add_argument("--silent", action="store_true", help="Send with disable_notification=true")
    ap.add_argument("--force-duplicate", action="store_true", help="Send to group even if linked to channel")
    ap.add_argument("--dry-run", action="store_true", help="Print formatted HTML message without sending")
    args = ap.parse_args(argv)

    rel = load_release_payload(args)
    if rel.get("draft") and not args.dry_run:
        print("Skipping draft release.")
        return 0

    tag = str(rel.get("tag_name") or args.tag or "")
    name = str(rel.get("name") or tag)
    url = str(rel.get("html_url") or f"https://github.com/{args.repo}/releases/tag/{tag}")
    body = str(rel.get("body") or "")
    prerelease = bool(rel.get("prerelease", False))

    html_msg = format_release_html(
        tag=tag,
        name=name,
        url=url,
        body=body,
        prerelease=prerelease,
    )

    if args.dry_run:
        print(
            f"=== DRY RUN (target={args.target}, visible_len={tg_visible_len(html_msg)}/{TELEGRAM_MAX_LEN}, raw_html={len(html_msg)}) ==="
        )
        print(html_msg)
        return 0

    token = os.environ.get("TELEGRAM_BOT_TOKEN", "").strip()
    if not token:
        raise SystemExit("ERROR: TELEGRAM_BOT_TOKEN environment variable is not set.")

    channel_id = os.environ.get("TELEGRAM_CHANNEL_ID", "").strip() or None
    group_id = os.environ.get("TELEGRAM_GROUP_ID", "").strip() or None
    thread_raw = os.environ.get("TELEGRAM_GROUP_THREAD_ID", "").strip()
    group_thread_id = int(thread_raw) if thread_raw.isdigit() else None

    linked_chat_id: int | None = None
    if args.target == "both" and channel_id and group_id and not args.force_duplicate:
        try:
            chat_info = telegram_api_call(token, "getChat", {"chat_id": channel_id})
            linked_chat_id = chat_info.get("result", {}).get("linked_chat_id")
        except Exception as exc:
            print(f"WARN: getChat linked_chat_id check failed ({exc}); continuing.")

    targets = resolve_targets(
        target_mode=args.target,
        channel_id=channel_id,
        group_id=group_id,
        group_thread_id=group_thread_id,
        linked_chat_id=linked_chat_id,
        force_duplicate=args.force_duplicate,
    )

    for dest in targets:
        payload: dict[str, Any] = {
            "chat_id": dest["chat_id"],
            "text": html_msg,
            "parse_mode": "HTML",
            "disable_web_page_preview": False,
            "disable_notification": bool(args.silent),
        }
        if dest["thread_id"] is not None:
            payload["message_thread_id"] = dest["thread_id"]

        res = telegram_api_call(token, "sendMessage", payload)
        msg_id = res.get("result", {}).get("message_id")
        print(f"PASS: Sent {tag} announcement to {dest['kind']} (chat_id={dest['chat_id']}, message_id={msg_id})")

        if args.pin and msg_id is not None:
            try:
                telegram_api_call(
                    token,
                    "pinChatMessage",
                    {
                        "chat_id": dest["chat_id"],
                        "message_id": msg_id,
                        "disable_notification": True,
                    },
                )
                print(f"PASS: Pinned message_id={msg_id} in {dest['kind']}")
            except Exception as exc:
                print(f"WARN: pinChatMessage skipped for {dest['kind']}: {exc}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
