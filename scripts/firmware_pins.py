#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Read and verify firmware SHA-256/size pins, with explicit per-file alternatives."""
from __future__ import annotations

import argparse
import hashlib
import re
import sys
from pathlib import Path, PurePosixPath
from typing import Optional

Pin = tuple[str, Optional[int]]


def read_pins(path: Path, *, allow_legacy: bool = False) -> dict[str, list[Pin]]:
    """Group canonical '<sha256> <bytes> <filename>' rows by filename.

    A repeated filename represents another exact digest/size pair. The diagnostic
    collector may also read older path-first manifests that omit the byte count.
    Build callers always require the canonical format and byte count.
    """
    entries: dict[str, list[Pin]] = {}
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        parts = raw.split("#", 1)[0].split()
        if not parts:
            continue
        if len(parts) == 3 and parts[1].isdecimal():
            digest, size_text, name = parts
        elif allow_legacy and len(parts) in (2, 3):
            if re.fullmatch(r"[0-9a-fA-F]{64}", parts[0]):
                digest, name = parts[:2]
            else:
                name, digest = parts[:2]
            size_text = parts[2] if len(parts) == 3 else None
        else:
            raise ValueError(f"{path.name}:{lineno}: expected <sha256> <bytes> <filename>")
        rel = PurePosixPath(name)
        if (not re.fullmatch(r"[0-9a-fA-F]{64}", digest)
                or (size_text is not None and (not size_text.isdecimal() or int(size_text) <= 0))
                or rel.is_absolute() or not rel.parts or ".." in rel.parts or "\\" in name or ":" in name):
            raise ValueError(f"{path.name}:{lineno}: invalid firmware pin")
        pin = (digest.lower(), int(size_text) if size_text is not None else None)
        variants = entries.setdefault(name, [])
        if pin not in variants:
            variants.append(pin)
    if not entries:
        raise ValueError(f"{path.name}: no firmware pins")
    return entries


def matches_pin(variants: list[Pin], digest: str, size: int) -> bool:
    return any(digest == expected_sha and (expected_size is None or size == expected_size)
               for expected_sha, expected_size in variants)


def describe_pins(variants: list[Pin]) -> str:
    return " or ".join(f"size={size if size is not None else '?'} sha256={digest}"
                       for digest, size in variants)


def fingerprint_file(path: Path) -> tuple[str, int]:
    h = hashlib.sha256()
    size = 0
    with path.open("rb") as f:
        while chunk := f.read(1 << 20):
            h.update(chunk)
            size += len(chunk)
    return h.hexdigest(), size


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("pins", type=Path)
    ap.add_argument("directory", type=Path)
    args = ap.parse_args(argv)
    try:
        pins = read_pins(args.pins)
    except (OSError, ValueError) as err:
        print(f"ERROR: {err}", file=sys.stderr)
        return 1
    failed = False
    for name, variants in pins.items():
        path = args.directory / name
        try:
            digest, size = fingerprint_file(path)
        except OSError as err:
            print(f"ERROR: Missing/unreadable firmware {name}: {err}", file=sys.stderr)
            failed = True
            continue
        if matches_pin(variants, digest, size):
            print(f"  [PASS] {name} ({size} B, sha256={digest[:16]}...)")
        else:
            print(f"ERROR: Firmware pin mismatch for {name}: got size={size} sha256={digest}, "
                  f"expected {describe_pins(variants)}", file=sys.stderr)
            failed = True
    return int(failed)


if __name__ == "__main__":
    raise SystemExit(main())
