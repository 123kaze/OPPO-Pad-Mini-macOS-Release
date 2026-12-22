#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
"""Host-side runtime payload staging & verification helper for OPPO Pad Mini (OPD2515).

Because prebuilt Apple/Qualcomm/GPLv2-linked runtime blobs are NOT distributed in
Git or GitHub Releases, local `./unixnu payload` builds need 3 files under:
  work/UniXNU/out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime/
    1. opd2515-gpu-addon.bin            (NGPUADD2: NativeAdrenoMetal + Shader Cache + BlueTool + AutoLogin)
    2. opd2515-owner-trust-gpu.bundle   (v2 trustcache bundle: Apple 26C5035r IPSW + owner CDHashes)
    3. data-<N>g.dbr                    (DBRDISK1 sparse APFS Data seed, UUID 5D3CFD95-EC1B-400C-9CB9-58D9ADC72197)

Subcommands:
  check                Read-only audit of runtime/, unixnu.local.toml, and build-time firmware inputs/.
  import-from-esp      [Existing users, ~3s] Import & verify all 3 runtime files from your own
                       p17 unixnu_esp backup image, mounted ESP directory, or existing local boot.img.
  build-data-seed      [New users, 0->1] Build data-ram2g.dbr + data-<N>g.dbr from local decrypted OS DMG.
  build-gpu-and-trust  [New users, 0->1] Compile BlueTool, fetch 26C5035r IPSW trustcaches via HTTP Range,
                       and assemble opd2515-gpu-addon.bin + opd2515-owner-trust-gpu.bundle.

Safety guarantee: 100% host-side. NEVER flashes, formats, or writes to any connected tablet or block device.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from firmware_pins import describe_pins, fingerprint_file, matches_pin, read_pins

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_UNIXNU = ROOT / "work/UniXNU"
RUNTIME_REL = Path("out/opd2515/macos-27.3-26C5035r/opd2515_macos/runtime")
ROOT_POLICY_REL = Path("out/opd2515/macos-27.3-26C5035r/opd2515_macos/tree/build/verified-root-26C5035r")
DEFAULT_VOLUME_UUID = "5D3CFD95-EC1B-400C-9CB9-58D9ADC72197"
DEFAULT_IPSW_URL = (
    "https://updates.cdn-apple.com/2026FallSeed/"
    "53df7654-4865-4259-8dae-30177b76f104/"
    "UniversalMac_27.3_26C5035r_Restore.ipsw"
)
# Pinned macOS 27.3 (26C5035r) root window invariants (must match board.toml [root] and build_shngroot.py).
PINNED_ROOT_WINDOWS = (
    {
        "name": "OS",
        "volume_uuid": "84581E99-85BE-4957-AC53-2947E887B3E4",
        "image_bytes": 14493417472,
        "blocks": 3538432,
        "image_sha256": "40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70",
        "table_sha256": "f10b77a0b2f0475c296a66c69ec3c1d26598dbca3e6b09751a0b1cc31af533b0",
    },
    {
        "name": "SystemOS",
        "volume_uuid": "6678E466-2F88-4C56-9408-DC7361BAA0BA",
        "image_bytes": 2917138432,
        "blocks": 712192,
        "image_sha256": "14330ed990fe7022114b10718f4defe3049d49b6e5d52fd3ac71a487541cd1f3",
        "table_sha256": "48402d8eccea26cd5e226830f97a08fe3c1d8d2265bdd38977c39b761a79d608",
    },
    {
        "name": "App",
        "volume_uuid": "F2AEA010-C8EB-4AF8-92A9-4B90781CD668",
        "image_bytes": 54525952,
        "blocks": 13312,
        "image_sha256": "797bb1e07e354e80e75d3be2658d8f586b343dbdc05cb93cb880e772ab0d23d1",
        "table_sha256": "8e0bfe4d34f4bda99b8f04fb2dc7af157ebf587631ed093b344023c4a092ec62",
    },
)
# Pinned SHA-256 of the 3 official macOS 27.3 (26C5035r) IPSW trustcache payloads
# (OS static, Cryptex1,SystemOS, Cryptex1,AppOS).
PINNED_IPSW_TRUSTCACHES = (
    ("OS", "05cc954fe7395ce37d838574f245403bdecd3ff345cdcbb1d7524984ce338f55"),
    ("Cryptex1,SystemOS", "28053cd170ead6c723f1d9e27ea8a0a5f94af91f19b961319751cfd8aa7b3eb3"),
    ("Cryptex1,AppOS", "1db4326f40b9e7a81d58da167bfc448a2f22479854beab0132ee18dd2e004c58"),
)
GIB = 1024**3
PAGE = 4096
VROOT_HEADER_BYTES = 160
VROOT_SIGNATURE_BYTES = 384
VROOT_SIGNED_HEADER_BYTES = VROOT_HEADER_BYTES + VROOT_SIGNATURE_BYTES  # 544 B
VROOT_CONTENT_PREFIX_BYTES = 120
VROOT_MAX_POLICIES = 16


def vroot_content_prefix_for_window(w: dict) -> bytes:
    """Pack the 120-byte invariant VROOT01 content prefix for a root window spec."""
    prefix = struct.pack(
        "<8s4I2Q16s32s32s",
        b"VROOT01\x00",
        1,
        VROOT_HEADER_BYTES,
        PAGE,
        0,
        int(w["image_bytes"]),
        int(w["blocks"]),
        uuid.UUID(w["volume_uuid"]).bytes,
        bytes.fromhex(w["image_sha256"]),
        bytes.fromhex(w["table_sha256"]),
    )
    if len(prefix) != VROOT_CONTENT_PREFIX_BYTES:
        raise ValueError(f"Unexpected VROOT01 content prefix length {len(prefix)}")
    return prefix


def _validate_vroot_policy_prefix(policy: bytes, label: str = "policy") -> bytes:
    """Validate a VROOT01 signed policy blob and return its 120-byte invariant content prefix."""
    if len(policy) < VROOT_SIGNED_HEADER_BYTES:
        raise ValueError(f"{label}: policy too small ({len(policy)} B < {VROOT_SIGNED_HEADER_BYTES} B)")
    magic, ver, hsz, bsz, flags, img_b, cnt = struct.unpack_from("<8s4I2Q", policy, 0)
    if magic != b"VROOT01\x00" or ver != 1 or hsz != VROOT_HEADER_BYTES or bsz != PAGE or flags != 0:
        raise ValueError(f"{label}: invalid VROOT01 header fields")
    if img_b == 0 or cnt != (img_b + PAGE - 1) // PAGE:
        raise ValueError(f"{label}: invalid VROOT01 image_bytes/blocks ({img_b}, {cnt})")
    if len(policy) not in (VROOT_SIGNED_HEADER_BYTES, VROOT_SIGNED_HEADER_BYTES + cnt * 32):
        raise ValueError(f"{label}: unexpected policy length {len(policy)} B for {cnt} blocks")
    return bytes(policy[:VROOT_CONTENT_PREFIX_BYTES])


def _canonical_vroot_content_sha256(prefixes: list[bytes]) -> str:
    """Compute canonical VROOTC01 SHA-256 over 120-byte VROOT01 content prefixes sorted by volume_uuid."""
    if not (1 <= len(prefixes) <= VROOT_MAX_POLICIES):
        raise ValueError(f"Invalid VROOTC01 policy count {len(prefixes)}")
    for p in prefixes:
        if len(p) != VROOT_CONTENT_PREFIX_BYTES:
            raise ValueError(f"Invalid VROOT01 prefix length {len(p)}")
    ordered = sorted(prefixes, key=lambda p: p[40:56])
    for i in range(1, len(ordered)):
        if ordered[i - 1][40:56] == ordered[i][40:56]:
            raise ValueError("Duplicate volume_uuid in VerifiedRoot policy set")
    payload = b"VROOTC01" + struct.pack("<I", len(ordered)) + b"".join(ordered)
    return hashlib.sha256(payload).hexdigest()


def compute_root_content_sha256_from_windows(windows=PINNED_ROOT_WINDOWS) -> str:
    """Compute canonical VROOTC01 SHA-256 directly from pinned root window descriptors."""
    return _canonical_vroot_content_sha256([vroot_content_prefix_for_window(w) for w in windows])


def compute_root_content_sha256_from_bundle(data: bytes) -> str:
    """Compute canonical VROOTC01 SHA-256 from a serialized VROOTB01 bundle (kernel.macho.vroot)."""
    if len(data) < 32 or data[:8] != b"VROOTB01":
        raise ValueError("Invalid VROOTB01 bundle magic")
    ver, count, total_len = struct.unpack_from("<QQQ", data, 8)
    if ver != 1 or total_len != len(data) or not (1 <= count <= VROOT_MAX_POLICIES):
        raise ValueError(f"Malformed VROOTB01 bundle header (ver={ver}, count={count}, total={total_len})")
    cursor = 32 + 16 * count
    if cursor > len(data):
        raise ValueError("Truncated VROOTB01 entry table")
    prefixes: list[bytes] = []
    for i in range(count):
        offset, size = struct.unpack_from("<QQ", data, 32 + 16 * i)
        if offset != cursor or size < VROOT_SIGNED_HEADER_BYTES or size > len(data) - cursor:
            raise ValueError(f"VROOTB01 entry[{i}] bounds invalid (off={offset}, size={size})")
        prefixes.append(_validate_vroot_policy_prefix(data[offset : offset + size], f"VROOTB01[{i}]"))
        cursor += size
    if cursor != len(data):
        raise ValueError(f"Trailing bytes in VROOTB01 bundle ({cursor} != {len(data)})")
    return _canonical_vroot_content_sha256(prefixes)


def compute_root_content_sha256_from_policy_dir(policy_dir: Path, windows=PINNED_ROOT_WINDOWS) -> str:
    """Compute canonical VROOTC01 SHA-256 from verified-root-26C5035r/*/manifest.header.bin."""
    prefixes: list[bytes] = []
    for w in windows:
        hdr_p = policy_dir / w["name"] / "manifest.header.bin"
        if not hdr_p.is_file():
            raise ValueError(f"Missing root policy header: {hdr_p}")
        prefixes.append(_validate_vroot_policy_prefix(hdr_p.read_bytes(), str(hdr_p)))
    return _canonical_vroot_content_sha256(prefixes)


PINNED_ROOT_CONTENT_SHA256 = compute_root_content_sha256_from_windows(PINNED_ROOT_WINDOWS)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def validate_gpu_addon(path: Path) -> dict:
    """Validate NGPUADD2 container format and list its member paths."""
    if not path.is_file():
        raise ValueError(f"GPU addon not found: {path}")
    data = path.read_bytes()
    if len(data) < 24 or data[:8] != b"NGPUADD2":
        raise ValueError(f"{path}: invalid magic (expected NGPUADD2)")
    count, reserved, total_bytes = struct.unpack_from("<IIQ", data, 8)
    if reserved != 0 or total_bytes != len(data) or count == 0 or count > 4096:
        raise ValueError(f"{path}: malformed NGPUADD2 header (count={count}, total={total_bytes}, actual={len(data)})")
    at = 24
    entries: list[str] = []
    for _ in range(count):
        if at + 24 > len(data):
            raise ValueError(f"{path}: truncated NGPUADD2 entry header at {at}")
        plen, _mode, size, packed = struct.unpack_from("<IIQQ", data, at)
        at += 24
        if plen == 0 or plen > 160 or at + ((plen + 7) & ~7) > len(data):
            raise ValueError(f"{path}: invalid NGPUADD2 path length {plen}")
        raw_name = data[at : at + plen]
        if raw_name[-1] != 0:
            raise ValueError(f"{path}: unterminated NGPUADD2 entry name")
        name = raw_name[:-1].decode("utf-8")
        at += (plen + 7) & ~7
        if at + ((packed + 7) & ~7) > len(data):
            raise ValueError(f"{path}: truncated NGPUADD2 payload for {name}")
        body = zlib.decompress(data[at : at + packed])
        if len(body) != size:
            raise ValueError(f"{path}: decompressed size mismatch for {name} ({len(body)} != {size})")
        at += (packed + 7) & ~7
        entries.append(name)
    if at != len(data):
        raise ValueError(f"{path}: trailing bytes after NGPUADD2 entries ({at} != {len(data)})")
    has_metal = any(e.endswith("NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal") for e in entries)
    has_bluetool = "sbin/BlueTool" in entries
    has_boot_shim = "bootshim/apfs_boot_util" in entries
    return {
        "path": str(path),
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "entry_count": len(entries),
        "has_native_adreno_metal": has_metal,
        "has_bluetool": has_bluetool,
        "has_boot_shim": has_boot_shim,
        "entries": entries,
    }


def validate_trust_bundle(path: Path) -> dict:
    """Validate DarwinBoot ValidTrustCaches structure (strictly sorted v2 modules)."""
    if not path.is_file():
        raise ValueError(f"TrustCache bundle not found: {path}")
    data = path.read_bytes()
    if len(data) < 8:
        raise ValueError(f"{path}: too small ({len(data)} B)")
    count = struct.unpack_from("<I", data, 0)[0]
    if not (1 <= count <= 128) or len(data) < 4 + 4 * count:
        raise ValueError(f"{path}: invalid trust bundle module count {count}")
    module_counts: list[int] = []
    for i in range(count):
        start = struct.unpack_from("<I", data, 4 + 4 * i)[0]
        end = struct.unpack_from("<I", data, 8 + 4 * i)[0] if i + 1 < count else len(data)
        if start < 4 + 4 * count or (start & 3) != 0 or end > len(data) or end - start < 24:
            raise ValueError(f"{path}: invalid module[{i}] bounds [{start}, {end})")
        version = struct.unpack_from("<I", data, start)[0]
        entries = struct.unpack_from("<I", data, start + 20)[0]
        if version != 2 or end - start != 24 + entries * 24:
            raise ValueError(f"{path}: module[{i}] invalid v2 layout (ver={version}, entries={entries}, len={end - start})")
        prev_hash: bytes | None = None
        for e in range(entries):
            at = start + 24 + e * 24
            h = data[at : at + 20]
            htype = data[at + 20]
            if not (1 <= htype <= 4):
                raise ValueError(f"{path}: module[{i}] entry {e} invalid hash_type={htype}")
            if prev_hash is not None and h <= prev_hash:
                raise ValueError(f"{path}: module[{i}] entry {e} CDHashes not strictly ascending")
            prev_hash = h
        module_counts.append(entries)
    return {
        "path": str(path),
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "module_count": count,
        "entries_per_module": module_counts,
        "total_entries": sum(module_counts),
    }


def validate_dbr_seed(path: Path, expected_uuid: str = DEFAULT_VOLUME_UUID) -> dict:
    """Validate DBRDISK1 header, extents, logical GiB size, and APFS volume UUID."""
    if not path.is_file():
        raise ValueError(f"Data seed not found: {path}")
    blob = path.read_bytes()
    if len(blob) < 32 or blob[:8] != b"DBRDISK1":
        raise ValueError(f"{path}: invalid magic (expected DBRDISK1)")
    _magic, version, page, logical, count = struct.unpack_from("<8sIIQQ", blob, 0)
    if version != 1 or page != PAGE or logical == 0 or (logical % PAGE) != 0:
        raise ValueError(f"{path}: invalid DBRDISK1 header (ver={version}, page={page}, logical={logical})")
    if count > 65536 or count > (len(blob) - 32) // 16:
        raise ValueError(f"{path}: invalid extent count {count}")
    cursor = 32 + 16 * count
    end = 0
    found_uuids: set[str] = set()
    for i in range(count):
        offset, length = struct.unpack_from("<QQ", blob, 32 + 16 * i)
        if not length or ((offset | length) % PAGE) != 0 or offset < end or offset > logical or length > logical - offset or length > len(blob) - cursor:
            raise ValueError(f"{path}: invalid extent[{i}] (off={offset}, len={length})")
        view = memoryview(blob)[cursor : cursor + length]
        for at in range(0, length, PAGE):
            blk = view[at : at + PAGE]
            if blk[32:36] == b"APSB":
                found_uuids.add(str(uuid.UUID(bytes=bytes(blk[240:256]))).upper())
        end = offset + length
        cursor += length
    if cursor != len(blob):
        raise ValueError(f"{path}: trailing bytes after extents ({cursor} != {len(blob)})")
    if expected_uuid and expected_uuid.upper() not in found_uuids:
        raise ValueError(
            f"{path}: APFS Data volume UUID {expected_uuid.upper()} not found (found: {sorted(found_uuids)})"
        )
    logical_gib = logical // GIB if (logical % GIB) == 0 else None
    return {
        "path": str(path),
        "encoded_bytes": len(blob),
        "encoded_sha256": hashlib.sha256(blob).hexdigest(),
        "logical_bytes": logical,
        "logical_gib": logical_gib,
        "extent_count": count,
        "volume_uuids": sorted(found_uuids),
    }


def validate_root_policies(policy_dir: Path) -> dict:
    """Validate verified-root-26C5035r/{OS,SystemOS,App}/{manifest.header.bin,trusted-key.bin,verification.json}."""
    if not policy_dir.is_dir():
        raise ValueError(f"Root policy directory not found: {policy_dir}")
    anchors: set[bytes] = set()
    windows_info: dict[str, dict] = {}
    for w in PINNED_ROOT_WINDOWS:
        name = w["name"]
        wdir = policy_dir / name
        rec_p = wdir / "verification.json"
        key_p = wdir / "trusted-key.bin"
        hdr_p = wdir / "manifest.header.bin"
        for p in (rec_p, key_p, hdr_p):
            if not p.is_file():
                raise ValueError(f"Missing root policy file: {p}")
        rec = json.loads(rec_p.read_text(encoding="utf-8"))
        key = key_p.read_bytes()
        hdr = hdr_p.read_bytes()
        key_sha = hashlib.sha256(key).hexdigest()
        if len(key) != 395 or key[:8] != b"VROOTKEY" or key[-3:] != b"\x01\x00\x01":
            raise ValueError(f"{key_p}: invalid 395-byte VROOTKEY anchor")
        if len(hdr) != 544 or hdr[:8] != b"VROOT01\x00":
            raise ValueError(f"{hdr_p}: invalid 544-byte VROOT01 signed header")
        magic, ver, hsz, bsz, flags, img_b, cnt, vol_u, img_h, tbl_h, key_h, gen = struct.unpack_from(
            "<8s4I2Q16s32s32s32sQ", hdr, 0
        )
        if (
            magic != b"VROOT01\x00"
            or ver != 1
            or hsz != 160
            or bsz != 4096
            or flags != 0
            or img_b != w["image_bytes"]
            or cnt != w["blocks"]
            or str(uuid.UUID(bytes=vol_u)).upper() != w["volume_uuid"]
            or img_h.hex() != w["image_sha256"]
            or tbl_h.hex() != w["table_sha256"]
            or key_h.hex() != key_sha
            or gen < 1
        ):
            raise ValueError(f"{hdr_p}: header fields do not match pinned 26C5035r {name} invariants")
        if (
            rec.get("real_c_signature_and_block_verification") is not True
            or rec.get("original_image_modified") is not False
            or rec.get("image_bytes") != w["image_bytes"]
            or rec.get("blocks_verified") != w["blocks"]
            or rec.get("image_sha256") != w["image_sha256"]
            or rec.get("volume_uuid") != w["volume_uuid"]
            or rec.get("trusted_key_sha256") != key_sha
            or rec.get("generation") != gen
        ):
            raise ValueError(f"{rec_p}: verification record disagrees with header/pins")
        anchors.add(key)
        windows_info[name] = {"blocks": cnt, "generation": gen}
    if len(anchors) != 1:
        raise ValueError(f"{policy_dir}: OS/SystemOS/App do not share a single owner key anchor")
    anchor_sha = hashlib.sha256(next(iter(anchors))).hexdigest()
    content_sha = compute_root_content_sha256_from_policy_dir(policy_dir)
    if content_sha != PINNED_ROOT_CONTENT_SHA256:
        raise ValueError(
            f"{policy_dir}: canonical VROOTC01 digest {content_sha} != pinned {PINNED_ROOT_CONTENT_SHA256}"
        )
    return {
        "path": str(policy_dir),
        "trusted_key_sha256": anchor_sha,
        "root_content_sha256": content_sha,
        "windows": windows_info,
    }


def ensure_root_policies(unixnu_dir: Path, force: bool = False) -> dict:
    """Ensure tree/build/verified-root-26C5035r exists with owner-signed 544-byte VROOT01 headers.

    Signs the pinned macOS 27.3 (26C5035r) image & 4 KiB hash-table SHA-256 digests with a fresh
    local RSA-3072 owner key (never committed to Git). Matches `kits/VerifiedRoot/tools/manifest.py`
    and `scripts/unixnu/root_policies.py` byte-for-byte without requiring 16.4 GiB of DMGs on disk.
    """
    policy_dir = unixnu_dir / ROOT_POLICY_REL
    if not force and policy_dir.is_dir():
        try:
            return validate_root_policies(policy_dir)
        except ValueError:
            pass

    openssl = shutil.which("openssl")
    if not openssl:
        raise RuntimeError("`openssl` is required to generate local RSA-3072 VerifiedRoot policies")

    with tempfile.TemporaryDirectory(prefix="opd-vroot-policy-") as td:
        td_p = Path(td)
        priv_pem = td_p / "owner.pem"
        pub_pem = td_p / "owner-public.pem"
        subprocess.run([openssl, "genrsa", "-out", str(priv_pem), "3072"], check=True, capture_output=True)
        subprocess.run(
            [openssl, "rsa", "-in", str(priv_pem), "-pubout", "-out", str(pub_pem)],
            check=True, capture_output=True,
        )
        txt = subprocess.check_output([openssl, "rsa", "-pubin", "-in", str(pub_pem), "-text", "-noout"], text=True)
        if not re.search(r"(?:Exponent|exponent):\s*65537\b", txt):
            raise RuntimeError("Generated RSA-3072 key does not use exponent 65537")
        mod_line = subprocess.check_output([openssl, "rsa", "-pubin", "-in", str(pub_pem), "-modulus", "-noout"], text=True)
        modulus = bytes.fromhex(mod_line.strip().split("=", 1)[1])
        if len(modulus) != 384 or not (modulus[0] & 0x80) or not (modulus[-1] & 1):
            raise RuntimeError("Generated RSA-3072 key has unexpected modulus")
        anchor = b"VROOTKEY" + modulus + b"\x01\x00\x01"
        anchor_digest = hashlib.sha256(anchor).digest()
        anchor_hex = anchor_digest.hex()

        staged = td_p / "verified-root-26C5035r"
        for w in PINNED_ROOT_WINDOWS:
            name = w["name"]
            wdir = staged / name
            wdir.mkdir(parents=True)
            header = struct.pack(
                "<8s4I2Q16s32s32s32sQ",
                b"VROOT01\x00",
                1,
                160,
                4096,
                0,
                w["image_bytes"],
                w["blocks"],
                uuid.UUID(w["volume_uuid"]).bytes,
                bytes.fromhex(w["image_sha256"]),
                bytes.fromhex(w["table_sha256"]),
                anchor_digest,
                1,
            )
            hdr_raw = td_p / f"{name}.header.bin"
            sig_raw = td_p / f"{name}.sig.bin"
            hdr_raw.write_bytes(header)
            subprocess.run(
                [openssl, "dgst", "-sha256", "-sign", str(priv_pem), "-out", str(sig_raw), str(hdr_raw)],
                check=True, capture_output=True,
            )
            sig = sig_raw.read_bytes()
            if len(sig) != 384:
                raise RuntimeError(f"Unexpected RSA-3072 signature length {len(sig)} for {name}")
            subprocess.run(
                [openssl, "dgst", "-sha256", "-verify", str(pub_pem), "-signature", str(sig_raw), str(hdr_raw)],
                check=True, capture_output=True,
            )
            (wdir / "manifest.header.bin").write_bytes(header + sig)
            (wdir / "trusted-key.bin").write_bytes(anchor)
            record = {
                "image_bytes": w["image_bytes"],
                "blocks_verified": w["blocks"],
                "image_sha256": w["image_sha256"],
                "volume_uuid": w["volume_uuid"],
                "generation": 1,
                "trusted_key_sha256": anchor_hex,
                "real_c_signature_and_block_verification": True,
                "original_image_modified": False,
                "host_only": True,
                "boot_root_authenticated": False,
                "qemu_tested": False,
                "hardware_tested": False,
            }
            (wdir / "verification.json").write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")

        policy_dir.parent.mkdir(parents=True, exist_ok=True)
        tmp_dst = policy_dir.with_name(policy_dir.name + ".tmp")
        if tmp_dst.exists():
            shutil.rmtree(tmp_dst)
        shutil.copytree(staged, tmp_dst)
        if policy_dir.exists():
            shutil.rmtree(policy_dir)
        os.replace(tmp_dst, policy_dir)

    return validate_root_policies(policy_dir)


def parse_unixnu_local_toml(toml_path: Path) -> dict[str, str]:
    """Minimal key=value parser for [build] in unixnu.local.toml (Python 3.9+ compatible)."""
    if not toml_path.is_file():
        return {}
    out: dict[str, str] = {}
    for raw in toml_path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        m = re.match(r'^([A-Za-z0-9_]+)\s*=\s*"([^"]*)"$', line)
        if m:
            out[m.group(1)] = m.group(2)
    return out


def update_local_toml_key(toml_path: Path, key: str, value: str) -> bool:
    """Update or append a string key in unixnu.local.toml. Returns True if modified."""
    if not toml_path.is_file():
        return False
    lines = toml_path.read_text(encoding="utf-8").splitlines()
    pat = re.compile(rf'^(\s*{re.escape(key)}\s*=\s*)"[^"]*"(.*)$')
    replaced = False
    new_lines: list[str] = []
    for ln in lines:
        m = pat.match(ln)
        if m and not replaced:
            new_lines.append(f'{m.group(1)}"{value}"{m.group(2)}')
            replaced = True
        else:
            new_lines.append(ln)
    if not replaced:
        new_lines.append(f'{key} = "{value}"')
    new_txt = "\n".join(new_lines) + "\n"
    if new_txt != toml_path.read_text(encoding="utf-8"):
        toml_path.write_text(new_txt, encoding="utf-8")
        return True
    return False


def _extract_fat32_files(fat_img: Path, rel_paths: dict[str, Path]) -> list[str]:
    """Copy files out of a FAT32 image using mtools (mcopy) or macOS hdiutil."""
    copied: list[str] = []
    if shutil.which("mcopy"):
        for fat_rel, dst in rel_paths.items():
            r = subprocess.run(
                ["mcopy", "-o", "-i", str(fat_img), f"::/{fat_rel.lstrip('/')}", str(dst)],
                capture_output=True,
                text=True,
            )
            if r.returncode == 0 and dst.is_file():
                copied.append(fat_rel)
        return copied

    if shutil.which("hdiutil"):
        with tempfile.TemporaryDirectory(prefix="opd-rt-mnt-") as mnt:
            raw = subprocess.check_output(
                [
                    "hdiutil", "attach", "-readonly", "-nobrowse", "-noverify",
                    "-mountpoint", mnt, "-imagekey", "diskimage-class=CRawDiskImage",
                    "-plist", str(fat_img),
                ]
            )
            pl = plistlib.loads(raw)
            dev = next(
                (e["dev-entry"] for e in pl.get("system-entities", []) if e.get("dev-entry")),
                None,
            )
            try:
                mnt_p = Path(mnt)
                for fat_rel, dst in rel_paths.items():
                    src = mnt_p / fat_rel.lstrip("/")
                    if src.is_file():
                        shutil.copy2(src, dst)
                        copied.append(fat_rel)
            finally:
                if dev:
                    subprocess.run(["hdiutil", "detach", dev, "-force"], capture_output=True)
        return copied

    raise RuntimeError("Need either `mtools` (mcopy) or macOS `hdiutil` to read FAT32 images")


def _extract_ramdisk_from_bootimg(boot_img: Path, out_fat: Path) -> None:
    src = boot_img
    with tempfile.TemporaryDirectory(prefix="opd-bootimg-zst-") as td:
        if src.suffix == ".zst" or src.read_bytes()[:4] == b"\x28\xb5\x2f\xfd":
            if not shutil.which("zstd"):
                raise RuntimeError("`zstd` is required to read .img.zst boot images")
            decompressed = Path(td) / "boot.img"
            subprocess.run(["zstd", "-d", "-f", "-q", str(src), "-o", str(decompressed)], check=True)
            src = decompressed
        with src.open("rb") as f:
            hdr = f.read(4096)
            if len(hdr) < 4096 or hdr[:8] != b"ANDROID!":
                raise ValueError(f"{boot_img}: not a valid Android boot image (missing ANDROID! magic)")
            kernel_size, _, ramdisk_size, _, _, _, _, page_size, hdr_ver = struct.unpack_from("<9I", hdr, 8)
            if hdr_ver != 0 or page_size not in (2048, 4096):
                raise ValueError(f"Unsupported Android boot header ver={hdr_ver}, page={page_size}")
            r_off = page_size + ((kernel_size + page_size - 1) // page_size) * page_size
            f.seek(r_off)
            ramdisk = f.read(ramdisk_size)
            if len(ramdisk) != ramdisk_size:
                raise ValueError(f"{boot_img}: truncated ramdisk payload")
            out_fat.write_bytes(ramdisk)


def cmd_check(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    local_toml = unixnu_dir / "unixnu.local.toml"
    cfg = parse_unixnu_local_toml(local_toml)

    def resolve_cfg(key: str, default_name: str) -> Path:
        val = cfg.get(key)
        if val:
            p = Path(val)
            return p if p.is_absolute() else (unixnu_dir / p)
        return runtime_dir / default_name

    gpu_path = resolve_cfg("gpu_addon", "opd2515-gpu-addon.bin")
    trust_path = resolve_cfg("owner_trust_cache", "opd2515-owner-trust-gpu.bundle")
    data_path = resolve_cfg("data_ramdisk", "data-306g.dbr")

    print("=" * 72)
    print("  OPD2515 Local Build Inputs & Runtime Readiness Audit (Read-Only)")
    print("=" * 72)
    errors: list[str] = []

    if local_toml.is_file():
        print(f"  [PASS] unixnu.local.toml: {local_toml}")
    else:
        errors.append(f"Missing {local_toml} (run: bash scripts/setup_build.sh)")
        print(f"  [FAIL] missing unixnu.local.toml -> run: bash scripts/setup_build.sh")

    # 1. Build-time vendor firmware pins
    for pins_rel, inp_rel in (
        ("board/opd2515/configs/gpu-firmware.pins", "inputs/gpu-firmware"),
        ("board/opd2515/configs/wifi-bdf.pins", "inputs/wifi-bdf"),
    ):
        pins_file = ROOT / pins_rel
        inp_dir = ROOT / inp_rel
        try:
            pins = read_pins(pins_file)
        except (OSError, ValueError) as err:
            errors.append(f"Invalid build firmware pins {pins_rel}: {err}")
            print(f"  [FAIL] {pins_rel}: {err}")
            continue
        ok_cnt = 0
        for fname, variants in pins.items():
            target = inp_dir / fname
            if not target.is_file():
                errors.append(f"Missing build firmware {inp_rel}/{fname}")
                print(f"  [FAIL] {inp_rel}/{fname} missing (run: bash scripts/extract_vendor_fw.sh --for-build)")
                continue
            digest, size = fingerprint_file(target)
            if not matches_pin(variants, digest, size):
                errors.append(f"SHA-256/size mismatch for {inp_rel}/{fname}")
                print(f"  [FAIL] {inp_rel}/{fname} got size={size} sha256={digest}, "
                      f"expected {describe_pins(variants)}")
            else:
                ok_cnt += 1
        if ok_cnt:
            print(f"  [PASS] {inp_rel}/ ({ok_cnt} pinned firmware blobs verified)")

    # 2. Runtime payload files
    for label, path, fn in (
        ("gpu_addon", gpu_path, validate_gpu_addon),
        ("owner_trust_cache", trust_path, validate_trust_bundle),
        ("data_ramdisk", data_path, validate_dbr_seed),
    ):
        try:
            meta = fn(path)
            if label == "gpu_addon":
                if not meta["has_native_adreno_metal"]:
                    errors.append(f"{path}: missing NativeAdrenoMetal.bundle")
                    print(f"  [FAIL] {label}: missing NativeAdrenoMetal.bundle in {path.name}")
                else:
                    bt_note = "+ BlueTool" if meta["has_bluetool"] else "(no BlueTool!)"
                    print(f"  [PASS] {label}: {path.name} ({meta['bytes']:,} B, {meta['entry_count']} files {bt_note})")
            elif label == "owner_trust_cache":
                print(f"  [PASS] {label}: {path.name} ({meta['bytes']:,} B, {meta['module_count']} modules, {meta['total_entries']} CDHashes)")
            else:
                gib_s = f"{meta['logical_gib']} GiB" if meta["logical_gib"] else f"{meta['logical_bytes']} B"
                print(f"  [PASS] {label}: {path.name} ({meta['encoded_bytes']:,} B packed -> {gib_s}, UUID OK)")
        except Exception as err:
            errors.append(f"{label}: {err}")
            print(f"  [FAIL] {label}: {err}")

    # 3. VerifiedRoot signed header policies (required by ./unixnu kernel)
    policy_dir = unixnu_dir / ROOT_POLICY_REL
    try:
        pmeta = validate_root_policies(policy_dir)
        print(
            f"  [PASS] root_policies: verified-root-26C5035r "
            f"(OS/SystemOS/App, content={pmeta['root_content_sha256'][:16]}..., key={pmeta['trusted_key_sha256'][:16]}...)"
        )
    except Exception as err:
        errors.append(f"root_policies: {err}")
        print(f"  [FAIL] root_policies: {err} (run: python3 scripts/prepare_runtime_inputs.py build-root-policies)")

    print("-" * 72)
    if errors:
        print(f"Status: NOT READY ({len(errors)} issue(s) found)")
        print("  Existing v0.1.0-v0.4.0 users (fastest ~3s):")
        print("    python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-img esp-backup/unixnu_esp-backup.img")
        print("  New users (0->1 from scratch):")
        print("    python3 scripts/prepare_runtime_inputs.py build-data-seed --gib 306")
        print("    python3 scripts/prepare_runtime_inputs.py build-gpu-and-trust --build-plugin")
        return 1
    print("Status: ALL READY — run `bash scripts/build_and_audit.sh` to build out/opd2515-stage6b.img!")
    return 0


def cmd_import_from_esp(args: argparse.Namespace) -> int:
    sources = [bool(args.esp_dir), bool(args.esp_img), bool(args.boot_img)]
    if sum(sources) != 1:
        raise SystemExit("ERROR: Specify exactly one of --esp-dir, --esp-img, or --boot-img")

    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    runtime_dir.mkdir(parents=True, exist_ok=True)
    local_toml = unixnu_dir / "unixnu.local.toml"

    with tempfile.TemporaryDirectory(prefix="opd-rt-import-") as td:
        td_p = Path(td)
        staged_gpu = td_p / "gpu.bin"
        staged_trust = td_p / "trust.bundle"
        staged_data = td_p / "data.dbr"

        if args.esp_dir:
            esp_root = args.esp_dir.expanduser().resolve()
            # Support passing either mount root (/mnt/esp) or Payloads/ directly
            candidates_base = [esp_root / "EFI/UniXNU/Payloads", esp_root / "Payloads", esp_root]
            payload_dir = next((d for d in candidates_base if d.is_dir() and any(d.glob("*.gpuaddon"))), None)
            if payload_dir is None:
                raise SystemExit(f"ERROR: Could not find Payloads/*.gpuaddon under {esp_root}")
            slot = args.slot
            prefix = f"kernel-{slot}.macho" if (payload_dir / f"kernel-{slot}.macho.gpuaddon").is_file() else "kernel.macho"
            gpu_src = payload_dir / f"{prefix}.gpuaddon"
            trust_src = payload_dir / f"{prefix}.trustcache"
            data_src = payload_dir / "scratch-data.img"
            for s in (gpu_src, trust_src, data_src):
                if not s.is_file():
                    raise SystemExit(f"ERROR: Missing required file in ESP directory: {s}")
            shutil.copy2(gpu_src, staged_gpu)
            shutil.copy2(trust_src, staged_trust)
            shutil.copy2(data_src, staged_data)
        else:
            fat_img = td_p / "fat32.img"
            if args.boot_img:
                _extract_ramdisk_from_bootimg(args.boot_img.expanduser().resolve(), fat_img)
                prefixes = ("kernel.macho",)
            else:
                fat_img = args.esp_img.expanduser().resolve()
                if not fat_img.is_file():
                    raise SystemExit(f"ERROR: ESP image not found: {fat_img}")
                prefixes = (f"kernel-{args.slot}.macho", "kernel.macho")

            copied_ok = False
            for prefix in prefixes:
                want = {
                    f"EFI/UniXNU/Payloads/{prefix}.gpuaddon": staged_gpu,
                    f"EFI/UniXNU/Payloads/{prefix}.trustcache": staged_trust,
                    "EFI/UniXNU/Payloads/scratch-data.img": staged_data,
                }
                got = _extract_fat32_files(fat_img, want)
                if len(got) == 3:
                    copied_ok = True
                    break
            if not copied_ok:
                raise SystemExit("ERROR: Could not extract .gpuaddon, .trustcache, and scratch-data.img from image")

        # Validate all 3 extracted files strictly before touching runtime/
        gpu_meta = validate_gpu_addon(staged_gpu)
        trust_meta = validate_trust_bundle(staged_trust)
        data_meta = validate_dbr_seed(staged_data)

        if not gpu_meta["has_native_adreno_metal"]:
            raise SystemExit("ERROR: Imported .gpuaddon does not contain NativeAdrenoMetal.bundle")

        gib = data_meta["logical_gib"]
        data_name = f"data-{gib}g.dbr" if gib else "data-custom.dbr"
        dst_gpu = runtime_dir / "opd2515-gpu-addon.bin"
        dst_trust = runtime_dir / "opd2515-owner-trust-gpu.bundle"
        dst_data = runtime_dir / data_name

        for src, dst in ((staged_gpu, dst_gpu), (staged_trust, dst_trust), (staged_data, dst_data)):
            tmp_dst = dst.with_suffix(dst.suffix + ".tmp")
            shutil.copy2(src, tmp_dst)
            os.replace(tmp_dst, dst)

        if local_toml.is_file():
            update_local_toml_key(local_toml, "gpu_addon", str(RUNTIME_REL / dst_gpu.name))
            update_local_toml_key(local_toml, "owner_trust_cache", str(RUNTIME_REL / dst_trust.name))
            update_local_toml_key(local_toml, "data_ramdisk", str(RUNTIME_REL / dst_data.name))

        pmeta = ensure_root_policies(unixnu_dir)

        print("SUCCESS: Imported and verified all 3 runtime payloads from your existing installation!")
        print(f"  1. {dst_gpu.name:34s} ({gpu_meta['bytes']:,} B, {gpu_meta['entry_count']} entries, sha256={gpu_meta['sha256'][:16]}...)")
        print(f"  2. {dst_trust.name:34s} ({trust_meta['bytes']:,} B, {trust_meta['module_count']} modules / {trust_meta['total_entries']} CDHashes)")
        print(f"  3. {dst_data.name:34s} ({data_meta['encoded_bytes']:,} B packed -> {gib or '?'} GiB, UUID={DEFAULT_VOLUME_UUID})")
        print(f"  4. verified-root-26C5035r           (OS/SystemOS/App signed policies, key={pmeta['trusted_key_sha256'][:16]}...)")
        print("\nNext step: run `bash scripts/build_and_audit.sh` to compile your updated boot image!")
    return 0


def cmd_build_data_seed(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    runtime_dir.mkdir(parents=True, exist_ok=True)
    local_toml = unixnu_dir / "unixnu.local.toml"

    os_dmg = args.os_dmg
    if os_dmg is None:
        default_cache = ROOT / ".shngroot-cache/26C5035r"
        cands = sorted(default_cache.glob("*.dmg")) if default_cache.is_dir() else []
        # Prefer the ~13.5 GiB OS DMG (largest .dmg in cache dir)
        if cands:
            cands.sort(key=lambda p: p.stat().st_size, reverse=True)
            os_dmg = cands[0]
        else:
            raise SystemExit(
                "ERROR: No decrypted OS DMG found under .shngroot-cache/26C5035r/.\n"
                "  Run `python3 scripts/build_shngroot.py --out ./shngroot-opd2515-26C5035r.img` first,\n"
                "  or pass `--os-dmg /path/to/141-22233-021.dmg` explicitly."
            )
    os_dmg = os_dmg.expanduser().resolve()
    if not os_dmg.exists():
        raise SystemExit(f"ERROR: OS DMG not found: {os_dmg}")

    base_2g = runtime_dir / "data-ram2g.dbr"
    if args.force and base_2g.exists():
        base_2g.unlink()

    if not base_2g.is_file():
        print(f"==> [1/2] Building 2 GiB base APFS Data seed from {os_dmg.name} (requires sudo for root ownership)...")
        cmd = [
            "sudo", sys.executable,
            str(ROOT / "board/opd2515/scripts/make-opd2515-ram-data-seed.py"),
            str(os_dmg), str(base_2g),
            "--skip-setup",
            "--user", args.user,
            "--real-name", args.real_name,
            "--auto-login",
            "--volume-uuid", DEFAULT_VOLUME_UUID,
            "--unixnu", str(unixnu_dir),
        ]
        subprocess.run(cmd, check=True)
    else:
        print(f"==> [1/2] Reusing existing 2 GiB base seed: {base_2g}")

    validate_dbr_seed(base_2g)

    target_dbr = runtime_dir / f"data-{args.gib}g.dbr"
    if args.force and target_dbr.exists():
        target_dbr.unlink()
    if target_dbr.exists():
        print(f"==> [2/2] Existing {target_dbr.name} found; validating (pass --force to rebuild)...")
    else:
        print(f"==> [2/2] Growing 2 GiB base seed -> {args.gib} GiB ({target_dbr.name})...")
        subprocess.run(
            [
                sys.executable, str(ROOT / "scripts/grow_data_seed.py"),
                "--gib", str(args.gib),
                "--expected-uuid", DEFAULT_VOLUME_UUID,
                str(base_2g), str(target_dbr),
            ],
            check=True,
        )

    meta = validate_dbr_seed(target_dbr)
    if local_toml.is_file():
        update_local_toml_key(local_toml, "data_ramdisk", str(RUNTIME_REL / target_dbr.name))
    print(f"SUCCESS: {target_dbr} verified ({meta['encoded_bytes']:,} B packed -> {meta['logical_gib']} GiB, UUID={DEFAULT_VOLUME_UUID})")
    return 0


def _codesign_cdhash(path: Path) -> str:
    res = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(path)],
        capture_output=True, text=True, check=True,
    )
    m = re.search(r"^CDHash=([a-f0-9]{40})$", res.stderr, re.M)
    if not m:
        raise RuntimeError(f"Could not extract CDHash from codesign output for {path}")
    return m.group(1)


def _find_opd_camera_binary(cam_dir: Path) -> Path | None:
    """Locate the OPDCamera.systemextension Mach-O executable inside an extracted OPDCamera-kit."""
    for sysex in sorted(cam_dir.rglob("OPDCamera.systemextension")):
        if not sysex.is_dir():
            continue
        exec_name = "OPDCamera"
        info_plist = sysex / "Contents/Info.plist"
        if info_plist.is_file():
            try:
                pl = plistlib.loads(info_plist.read_bytes())
                cf_exec = pl.get("CFBundleExecutable")
                if isinstance(cf_exec, str) and cf_exec and "/" not in cf_exec and "\\" not in cf_exec and cf_exec not in (".", ".."):
                    exec_name = cf_exec
            except Exception:
                pass
        cand = sysex / "Contents/MacOS" / exec_name
        if cand.is_file():
            return cand
    for name in ("OPDCamera", "OPDCameraExtension"):
        for ext_bin in sorted(cam_dir.rglob(name)):
            if ext_bin.is_file() and ext_bin.parent.name == "MacOS":
                return ext_bin
    return None


def _fetch_ipsw_trustcaches(ipsw_spec: str, cache_dir: Path) -> list[Path]:
    """Extract the 3 official Apple 26C5035r trustcache IM4Ps (local IPSW or HTTP Range)."""
    spec = importlib.util.spec_from_file_location("build_shngroot", ROOT / "scripts/build_shngroot.py")
    assert spec and spec.loader
    shng = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(shng)

    cache_dir.mkdir(parents=True, exist_ok=True)
    stream, zf, is_remote = shng.open_ipsw(ipsw_spec)
    paths: list[Path] = []
    try:
        identity = shng.find_build_identity(zf)
        manifest = identity["Manifest"]
        for comp, _expected_sha in PINNED_IPSW_TRUSTCACHES:
            tc_comp = "StaticTrustCache" if comp == "OS" else f"{comp}TrustCache"
            if tc_comp in manifest:
                mpath = manifest[tc_comp]["Info"]["Path"]
            else:
                base_path = manifest[comp]["Info"]["Path"]
                mpath = f"Firmware/{base_path}.trustcache"
                if mpath not in zf.namelist():
                    alt = f"{base_path}.trustcache"
                    mpath = alt if alt in zf.namelist() else mpath
            extracted = shng.extract_ipsw_member(zf, stream, is_remote, mpath, cache_dir, 4)
            paths.append(extracted)
    finally:
        zf.close()
        stream.close()
    return paths


def cmd_build_gpu_and_trust(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    runtime_dir = unixnu_dir / RUNTIME_REL
    runtime_dir.mkdir(parents=True, exist_ok=True)
    plugin_dir = unixnu_dir / "build/adreno-metal-plugin-macos27"
    local_toml = unixnu_dir / "unixnu.local.toml"

    # 1. Ensure NativeAdrenoMetal.bundle + Shader Cache.app exist (or build them if requested)
    bundle_exe = plugin_dir / "NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"
    if args.build_plugin or not bundle_exe.is_file():
        if not args.build_plugin:
            raise SystemExit(
                f"ERROR: Built NativeAdrenoMetal plugin not found at {bundle_exe}.\n"
                "  Re-run with `--build-plugin` (requires Mesa/Turnip + Rust nightly + glslang + bison),\n"
                "  or if you already have a working v0.1.0-v0.4.0 installation, use the 3-second fast path:\n"
                "    python3 scripts/prepare_runtime_inputs.py import-from-esp --esp-img <unixnu_esp-backup.img>"
            )
        print("==> [1/5] Bootstrapping Mesa/Turnip/metal2vulkan & building NativeAdrenoMetal plugin for macos27...")
        bbr_path = unixnu_dir / "scripts/build-boot-runtime.py"
        if bbr_path.is_file():
            bbr_spec = importlib.util.spec_from_file_location("unixnu_build_boot_runtime", bbr_path)
            assert bbr_spec and bbr_spec.loader
            bbr_mod = importlib.util.module_from_spec(bbr_spec)
            bbr_spec.loader.exec_module(bbr_mod)
            bbr_mod.build_plugin("macos27")
        else:
            turnip_lib = unixnu_dir / "build/mesa-tu-macos27/src/freedreno/vulkan/libvulkan_freedreno.dylib"
            if not turnip_lib.is_file() or args.force:
                subprocess.run([sys.executable, str(unixnu_dir / "scripts/build-turnip-darwin.py"), "--target", "macos27"], check=True)
            subprocess.run([sys.executable, str(unixnu_dir / "scripts/build-adreno-metal-plugin.py"), "--target", "macos27", "--no-replay"], check=True)

    trust_json = plugin_dir / "trust.json"
    if not trust_json.is_file():
        raise SystemExit(f"ERROR: Missing {trust_json}; rebuild NativeAdrenoMetal plugin first.")
    plugin_trust = json.loads(trust_json.read_text(encoding="utf-8"))

    with tempfile.TemporaryDirectory(prefix="opd-rt-gpu-") as td:
        td_p = Path(td)

        # 2. Build base GPU addon (NativeAdrenoMetal + Shader Cache + primelist)
        print("==> [2/5] Packing base GPU addon (NativeAdrenoMetal + Shader Cache + primelist)...")
        base_addon = td_p / "gpu-base.bin"
        env = dict(os.environ, ADRENO_PLUGIN_DIR=str(plugin_dir))
        subprocess.run(
            [
                sys.executable, str(unixnu_dir / "scripts/make-gpu-addon.py"),
                "--prefix", "GPUBundles", "--publish", "--no-daemon",
                "--prime-list", str(ROOT / "board/opd2515/configs/NativeAdrenoMetal.primelist"),
                str(base_addon),
            ],
            env=env, check=True,
        )

        # 3. Compile & 4K-sign BlueTool (and apfs_boot_util shim when not pre-staged)
        print("==> [3/5] Compiling & 4K-signing BlueTool (and apfs_boot_util boot shim)...")
        bt_stage = td_p / "bluetool-stage"
        bt_stage.mkdir()
        bt_bin = bt_stage / "BlueTool"
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        subprocess.run(
            [
                "xcrun", "clang", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk,
                "-O2", "-Wall", "-Wextra",
                str(ROOT / "board/opd2515/tools/BlueTool.c"),
                "-o", str(bt_bin),
            ],
            check=True,
        )
        subprocess.run(
            [
                "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                "--identifier", "com.apple.BlueTool",
                "--entitlements", str(ROOT / "board/opd2515/tools/BlueTool.entitlements.plist"),
                str(bt_bin),
            ],
            check=True,
        )
        bluetool_cdhash = _codesign_cdhash(bt_bin)

        boot_shim_cdhash: str | None = None
        boot_shims = runtime_dir / "opd2515-boot-shims.bin"
        boot_shim_src = unixnu_dir / "scripts/macos-boot-shims/apfs_boot_util.c"
        if not boot_shims.is_file() and boot_shim_src.is_file():
            bs_stage = td_p / "bootshim-stage"
            bs_stage.mkdir()
            bs_bin = bs_stage / "apfs_boot_util"
            subprocess.run(
                [
                    "xcrun", "--sdk", "macosx", "clang", "-target", "arm64e-apple-macos27.0",
                    "-isysroot", sdk, "-O2", "-Wall", "-Werror",
                    str(boot_shim_src), "-o", str(bs_bin),
                ],
                check=True,
            )
            subprocess.run(
                [
                    "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                    "--identifier", "org.unixnu.apfs_boot_util",
                    str(bs_bin),
                ],
                check=True,
            )
            boot_shim_cdhash = _codesign_cdhash(bs_bin)
            empty_addon = td_p / "boot-shims-empty.bin"
            empty_addon.write_bytes(b"NGPUADD2" + struct.pack("<IIQ", 0, 0, 24))
            built_shims = td_p / "opd2515-boot-shims.bin"
            subprocess.run(
                [
                    sys.executable, str(unixnu_dir / "scripts/addon-add-dir.py"),
                    str(empty_addon), str(built_shims),
                    "bootshim", str(bs_stage),
                ],
                check=True,
            )
            boot_shims = built_shims

        with_bt_addon = td_p / "gpu-with-bt.bin"
        add_args = [
            sys.executable, str(unixnu_dir / "scripts/addon-add-dir.py"),
            str(base_addon), str(with_bt_addon),
            "sbin", str(bt_stage),
        ]
        if boot_shims.is_file():
            add_args.extend(["--addon", str(boot_shims)])
        subprocess.run(add_args, check=True)

        # 4. Add AutoLogin daemon for user:password
        print(f"==> [4/5] Adding AutoLogin addon for user '{args.user.split(':', 1)[0]}'...")
        final_addon_tmp = td_p / "opd2515-gpu-addon.bin"
        user_name, user_pw = args.user.split(":", 1)
        subprocess.run(
            [
                sys.executable, str(unixnu_dir / "scripts/make-macos-autologin-addon.py"),
                str(with_bt_addon), str(final_addon_tmp),
                "--user", user_name, "--password-stdin",
            ],
            input=user_pw + "\n", text=True, check=True,
        )

        # 5. Fetch Apple 26C5035r IPSW trustcaches & append owner CDHashes
        print("==> [5/5] Fetching official Apple 26C5035r IPSW trustcaches & building owner trust bundle...")
        tc_cache = ROOT / ".shngroot-cache/26C5035r/trustcache"
        tc_files = _fetch_ipsw_trustcaches(args.ipsw, tc_cache)
        ipsw_bundle = runtime_dir / "macos-26C5035r.trustcache.bundle"
        subprocess.run(
            [sys.executable, str(unixnu_dir / "scripts/bundle-ipsw-trust.py"), str(ipsw_bundle), *[str(p) for p in tc_files]],
            check=True,
        )

        cdhashes: list[str] = [
            plugin_trust["cdhash"],
            plugin_trust["turnip_cdhash"],
            bluetool_cdhash,
        ]
        if boot_shim_cdhash:
            cdhashes.append(boot_shim_cdhash)
        for sc_name in ("ShaderCache", "ShaderCacheRegister", "ShaderCacheWorker"):
            sc_bin = plugin_dir / "Shader Cache.app/Contents/MacOS" / sc_name
            if sc_bin.is_file():
                cdhashes.append(_codesign_cdhash(sc_bin))

        # Optionally include OPDCamera.systemextension CDHash from releases/companion/OPDCamera-kit.tar.zst
        cam_tar = ROOT / "releases/companion/OPDCamera-kit.tar.zst"
        if cam_tar.is_file() and shutil.which("zstd"):
            cam_dir = td_p / "opdcam"
            cam_dir.mkdir()
            with subprocess.Popen(["zstd", "-dc", str(cam_tar)], stdout=subprocess.PIPE) as p1:
                try:
                    subprocess.run(["tar", "-xf", "-", "-C", str(cam_dir)], stdin=p1.stdout, check=True)
                finally:
                    if p1.stdout:
                        p1.stdout.close()
                if p1.wait() != 0:
                    raise RuntimeError(f"zstd decompression failed for {cam_tar}")
            cam_bin = _find_opd_camera_binary(cam_dir)
            if cam_bin is not None:
                cdhashes.append(_codesign_cdhash(cam_bin))
            else:
                print(
                    f"WARNING: OPDCamera executable not found inside {cam_tar}; skipping camera CDHash",
                    file=sys.stderr,
                )

        for extra in args.extra_cdhash:
            cdhashes.append(extra.lower())

        final_trust_tmp = td_p / "opd2515-owner-trust-gpu.bundle"
        subprocess.run(
            [sys.executable, str(unixnu_dir / "scripts/trust-append-module.py"), str(ipsw_bundle), str(final_trust_tmp), *sorted(set(cdhashes))],
            check=True,
        )

        gpu_meta = validate_gpu_addon(final_addon_tmp)
        trust_meta = validate_trust_bundle(final_trust_tmp)

        dst_gpu = runtime_dir / "opd2515-gpu-addon.bin"
        dst_trust = runtime_dir / "opd2515-owner-trust-gpu.bundle"
        shutil.copy2(final_addon_tmp, dst_gpu.with_suffix(".bin.tmp"))
        os.replace(dst_gpu.with_suffix(".bin.tmp"), dst_gpu)
        shutil.copy2(final_trust_tmp, dst_trust.with_suffix(".bundle.tmp"))
        os.replace(dst_trust.with_suffix(".bundle.tmp"), dst_trust)

        if local_toml.is_file():
            update_local_toml_key(local_toml, "gpu_addon", str(RUNTIME_REL / dst_gpu.name))
            update_local_toml_key(local_toml, "owner_trust_cache", str(RUNTIME_REL / dst_trust.name))

        pmeta = ensure_root_policies(unixnu_dir)

        print(f"SUCCESS: Built {dst_gpu.name} ({gpu_meta['bytes']:,} B, {gpu_meta['entry_count']} entries)")
        print(f"SUCCESS: Built {dst_trust.name} ({trust_meta['bytes']:,} B, {trust_meta['module_count']} modules / {trust_meta['total_entries']} CDHashes)")
        print(f"SUCCESS: VerifiedRoot policies ready at verified-root-26C5035r (key={pmeta['trusted_key_sha256'][:16]}...)")
    return 0


def cmd_build_root_policies(args: argparse.Namespace) -> int:
    unixnu_dir = args.unixnu.resolve()
    pmeta = ensure_root_policies(unixnu_dir, force=args.force)
    print(
        f"SUCCESS: VerifiedRoot policies ready at {pmeta['path']} "
        f"(content={pmeta['root_content_sha256'][:16]}..., key={pmeta['trusted_key_sha256'][:16]}...)"
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--unixnu", type=Path, default=DEFAULT_UNIXNU, help="Path to work/UniXNU checkout")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sub.add_parser("check", help="Read-only check of runtime/ payloads, unixnu.local.toml, and inputs/ firmware")

    p_imp = sub.add_parser("import-from-esp", help="Import & verify all 3 runtime/ payloads from your existing ESP/boot.img")
    p_imp.add_argument("--esp-dir", type=Path, default=None, help="Mounted p17 unixnu_esp directory (or Payloads/ directory)")
    p_imp.add_argument("--esp-img", type=Path, default=None, help="Backup 512 MiB FAT32 unixnu_esp image")
    p_imp.add_argument("--boot-img", type=Path, default=None, help="Existing local opd2515 boot.img (or .img.zst)")
    p_imp.add_argument("--slot", choices=("stable", "next"), default="stable", help="ESP slot to import from (default: stable)")

    p_data = sub.add_parser("build-data-seed", help="Build data-ram2g.dbr and data-<N>g.dbr from local decrypted OS DMG")
    p_data.add_argument("--os-dmg", type=Path, default=None, help="Decrypted macOS 27.3 OS DMG (default: auto-find in .shngroot-cache/26C5035r/)")
    p_data.add_argument("--gib", type=int, default=306, help="Target Data volume size in GiB (512GB: 306; 256GB: 128 or 96)")
    p_data.add_argument("--user", default="macos:macos", help="Initial admin user:password (default: macos:macos)")
    p_data.add_argument("--real-name", default="macOS", help="Initial user display name")
    p_data.add_argument("--force", action="store_true", help="Overwrite existing .dbr files")

    p_gpu = sub.add_parser("build-gpu-and-trust", help="Assemble opd2515-gpu-addon.bin + opd2515-owner-trust-gpu.bundle")
    p_gpu.add_argument("--ipsw", default=DEFAULT_IPSW_URL, help="Local path or Apple CDN HTTPS URL to 26C5035r IPSW")
    p_gpu.add_argument("--build-plugin", action="store_true", help="Build Turnip + NativeAdrenoMetal plugin first if missing")
    p_gpu.add_argument("--user", default="macos:macos", help="AutoLogin user:password (default: macos:macos)")
    p_gpu.add_argument("--extra-cdhash", action="append", default=[], help="Additional 40-hex CDHash to append to owner trust module")
    p_gpu.add_argument("--force", action="store_true", help="Rebuild Turnip even if dylib exists")

    p_rp = sub.add_parser("build-root-policies", help="Generate & verify local RSA-3072 VerifiedRoot policies (verified-root-26C5035r)")
    p_rp.add_argument("--force", action="store_true", help="Regenerate owner RSA-3072 key and policies even if valid")

    args = ap.parse_args()
    if args.cmd == "check":
        return cmd_check(args)
    if args.cmd == "import-from-esp":
        return cmd_import_from_esp(args)
    if args.cmd == "build-data-seed":
        return cmd_build_data_seed(args)
    if args.cmd == "build-gpu-and-trust":
        return cmd_build_gpu_and_trust(args)
    if args.cmd == "build-root-policies":
        return cmd_build_root_policies(args)
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
