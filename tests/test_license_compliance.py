#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Gate C compliance guardrails: licenses, upstream notices, source headers, and clean releases/."""

import hashlib
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class LicenseComplianceTests(unittest.TestCase):
    def test_root_license_has_verbatim_bsd2_patent_and_unixnu_copyright(self):
        text = (ROOT / "LICENSE").read_text(encoding="utf-8")
        self.assertIn("Copyright (c) 2026, UniXNU contributors. All rights reserved.", text)
        self.assertIn("SPDX-License-Identifier: BSD-2-Clause-Patent", text)
        self.assertIn(
            "Subject to the terms and conditions of this license, each copyright holder",
            text,
        )
        self.assertIn("DISCLAIMER", text)
        self.assertIn(
            'THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"',
            text,
        )
        self.assertIn("POSSIBILITY OF SUCH DAMAGE.", text)

    def test_third_party_notices_contains_bsd2_patent_and_all_mit_notices(self):
        notices = (ROOT / "THIRD_PARTY_NOTICES.md").read_text(encoding="utf-8")
        for required in (
            "Copyright (c) 2026, UniXNU contributors. All rights reserved.",
            "Copyright (c) 2026, DarwinBoot contributors. All rights reserved.",
            "Copyright (c) 2026 NativeMetal contributors",
            "Copyright (c) 2026 NativeAdreno contributors",
            "Copyright (c) 2026 ArmSmmu4K contributors",
            "Copyright (c) 2026 AdrenoPM4 contributors",
            "Copyright (c) 2026 AirNir contributors",
            "Permission is hereby granted, free of charge, to any person obtaining a copy",
            "Subject to the terms and conditions of this license, each copyright holder",
            'THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"',
            "UniXNURamDiskDxe",
            "GPL-2.0-only",
        ):
            self.assertIn(required, notices, f"Missing required notice in THIRD_PARTY_NOTICES.md: {required}")

    def test_licenses_directory_complete(self):
        licenses_dir = ROOT / "LICENSES"
        for name in (
            "BSD-2-Clause-Patent.txt",
            "MIT.txt",
            "BSD-2-Clause.txt",
            "GPL-2.0-only.txt",
            "APSL-2.0.txt",
            "GPL-3.0-only.txt",
        ):
            p = licenses_dir / name
            self.assertTrue(p.is_file(), f"Missing license text: {p}")
            self.assertGreater(p.stat().st_size, 500, f"License file unexpectedly small: {p}")
        self.assertTrue((ROOT / "board/opd2515/package/qcom_iris/LICENSE").is_file())

    def test_releases_has_no_proprietary_or_kernel_binaries_and_bundles_notices(self):
        rel = ROOT / "releases"
        self.assertTrue((rel / "LICENSE").is_file())
        self.assertTrue((rel / "THIRD_PARTY_NOTICES.md").is_file())
        self.assertTrue((rel / "efi/LICENSE").is_file())
        self.assertEqual(
            (ROOT / "LICENSE").read_text(encoding="utf-8"),
            (rel / "LICENSE").read_text(encoding="utf-8"),
        )
        self.assertEqual(
            (ROOT / "THIRD_PARTY_NOTICES.md").read_text(encoding="utf-8"),
            (rel / "THIRD_PARTY_NOTICES.md").read_text(encoding="utf-8"),
        )
        forbidden = re.compile(
            r"(boot\.img|kernel\.macho|\.opdpkg|\.dbr(\.zst)?$|\.trustcache|\.gpuaddon|\.mbn$|\.fw$|\.elf$|OPDInputMethod)",
            re.IGNORECASE,
        )
        for p in rel.rglob("*"):
            if p.is_file():
                rel_s = str(p.relative_to(rel))
                self.assertIsNone(forbidden.search(rel_s), f"Forbidden artifact in releases/: {rel_s}")

        # Verify SHA256SUMS.txt matches every listed file
        sums_path = rel / "SHA256SUMS.txt"
        entries = 0
        for raw in sums_path.read_text(encoding="utf-8").splitlines():
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            digest, fname = line.split(None, 1)
            target = rel / fname.strip()
            self.assertTrue(target.is_file(), f"SHA256SUMS entry missing: {fname}")
            got = hashlib.sha256(target.read_bytes()).hexdigest()
            self.assertEqual(got, digest, f"SHA256 mismatch for releases/{fname}")
            entries += 1
        self.assertGreaterEqual(entries, 8)

    def test_adapted_qcom_and_iris_files_have_spdx_and_copyright(self):
        for subdir in ("board/opd2515/package/qcom", "board/opd2515/package/qcom_iris"):
            for p in sorted((ROOT / subdir).rglob("*")):
                if not p.is_file() or p.suffix not in (".c", ".cpp", ".h"):
                    continue
                head = "".join(p.read_text(encoding="utf-8").splitlines(keepends=True)[:25])
                self.assertIn("SPDX-License-Identifier:", head, f"Missing SPDX in {p}")
                self.assertRegex(head, r"(?i)copyright", f"Missing Copyright notice in {p}")

    def test_private_personal_build_workflow_enforces_private_repo_guard(self):
        wf = ROOT / ".github/workflows/private-personal-build.yml"
        self.assertTrue(wf.is_file(), "Missing private-personal-build.yml workflow")
        text = wf.read_text(encoding="utf-8")
        # Must NEVER trigger on push or pull_request automatically
        self.assertIn("workflow_dispatch:", text)
        self.assertNotRegex(text, r"(?m)^\s*(push|pull_request|pull_request_target|schedule)\s*:")
        # Must enforce BOTH GitHub event payload and live API private-repo checks
        self.assertIn("github.event.repository.private", text)
        self.assertIn("gh api", text)
        self.assertIn(".private", text)
        self.assertIn("retention-days: 3", text)
        # Required GPU shader/bridge toolchain dependencies (prevent regressions)
        for dep in ("shaderc", "spirv-tools", "1.98.0", "rust-src"):
            self.assertIn(dep, text, f"Missing required build dependency '{dep}' in private-personal-build.yml")


if __name__ == "__main__":
    unittest.main()
