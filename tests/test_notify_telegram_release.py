#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for scripts/notify_telegram_release.py."""

from __future__ import annotations

import json
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

import notify_telegram_release as ntr  # noqa: E402


SAMPLE_RELEASE_BODY = """# v0.5.2 — OPPO Pad Mini (OPD2515) 原生 macOS 27.3

## 本次更新内容（What's New）

### 1. 系统稳定性与应用兼容性提升
- **修复 Go 类程序偶发闪退**（[#51](https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/pull/51) & [`UniXNU#1`](https://github.com/GuangYiDing/UniXNU/pull/1) by [@NEORUAA](https://github.com/NEORUAA)）：解决 Go 语言程序崩溃问题。
- **修复 `<tag>` 与 `&` 转义**：测试 `a < b & c > d`。

### 2. 无线适配
- **更稳的 Wi-Fi**：适配 ColorOS `16.0.10.500`。

---

## 贡献者（Contributors & PRs）

- **[@NEORUAA](https://github.com/NEORUAA)** — #51
- **[@kogekiplay](https://github.com/kogekiplay)** — #46
- **[@NEORUAA](https://github.com/NEORUAA)** — duplicate should dedup
"""


class TestNotifyTelegramRelease(unittest.TestCase):
    def test_md_inline_to_tg_html_escapes_and_links(self) -> None:
        out = ntr.md_inline_to_tg_html(
            "**粗体** [`AdrenoMetal#7`](https://github.com/GuangYiDing/AdrenoMetal/pull/7) `a < b & c` <script>"
        )
        self.assertIn("<b>粗体</b>", out)
        self.assertIn(
            '<a href="https://github.com/GuangYiDing/AdrenoMetal/pull/7"><code>AdrenoMetal#7</code></a>',
            out,
        )
        self.assertIn("<code>a &lt; b &amp; c</code>", out)
        self.assertIn("&lt;script&gt;", out)
        self.assertNotIn("<script>", out)

    def test_format_release_html_extracts_highlights_and_contributors(self) -> None:
        msg = ntr.format_release_html(
            tag="v0.5.2",
            name="v0.5.2 — OPPO Pad Mini (OPD2515) Native macOS 27.3",
            url="https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.5.2",
            body=SAMPLE_RELEASE_BODY,
        )
        self.assertIn("🎉 <b>OPPO Pad Mini (OPD2515) 原生 macOS 27.3 — v0.5.2 正式发布！</b>", msg)
        self.assertIn("<b>系统稳定性与应用兼容性提升</b>", msg)
        self.assertIn('<a href="https://github.com/GuangYiDing/UniXNU/pull/1"><code>UniXNU#1</code></a>', msg)
        self.assertIn("<code>a &lt; b &amp; c &gt; d</code>", msg)
        self.assertIn("@NEORUAA", msg)
        self.assertIn("@kogekiplay", msg)
        self.assertEqual(msg.count("@NEORUAA"), 2)  # once in bullet, once in contributors
        self.assertLessEqual(len(msg), ntr.TELEGRAM_MAX_LEN)

    def test_format_release_html_respects_max_len_budget(self) -> None:
        long_bullets = "\n".join(f"- **条目 {i}**：{'内容测试' * 60}" for i in range(40))
        body = f"## 本次更新内容（What's New）\n\n### 1. 很多更新\n{long_bullets}\n"
        msg = ntr.format_release_html(
            tag="v0.9.0",
            name="v0.9.0",
            url="https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.9.0",
            body=body,
            max_len=1200,
        )
        self.assertLessEqual(ntr.tg_visible_len(msg), 1200)
        self.assertIn("releases/tag/v0.9.0", msg)

    def test_resolve_targets_skips_linked_group_duplicate(self) -> None:
        targets = ntr.resolve_targets(
            target_mode="both",
            channel_id="-1005678705965",
            group_id="-1005701232494",
            group_thread_id=None,
            linked_chat_id=-1005701232494,
            force_duplicate=False,
        )
        self.assertEqual(len(targets), 1)
        self.assertEqual(targets[0]["kind"], "channel")

        forced = ntr.resolve_targets(
            target_mode="both",
            channel_id="-1005678705965",
            group_id="-1005701232494",
            group_thread_id=42,
            linked_chat_id=-1005701232494,
            force_duplicate=True,
        )
        self.assertEqual(len(forced), 2)
        self.assertEqual(forced[1]["thread_id"], 42)

    def test_cli_dry_run_from_json(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "rel.json"
            p.write_text(
                json.dumps(
                    {
                        "tag_name": "v0.5.2",
                        "name": "v0.5.2 — Test",
                        "html_url": "https://github.com/GuangYiDing/OPPO-Pad-Mini-macOS-Release/releases/tag/v0.5.2",
                        "body": SAMPLE_RELEASE_BODY,
                        "prerelease": False,
                        "draft": False,
                    }
                ),
                encoding="utf-8",
            )
            rc = ntr.main(["--release-json", str(p), "--dry-run"])
            self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main()
