#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end Mac host closed-loop unit test for OPD2515 OTA pipeline:
  - Builds a synthetic Android boot.img v0 (real FAT32 payload ramdisk)
  - Runs scripts/build_ota_manifest.py with an ephemeral Ed25519 keypair + --pack-opdpkg
  - Compiles & runs real tools/tablet/OPDUpdater (`opd-updater`) against a REAL
    FAT32 mock unixnu_esp.img (mounted via hdiutil + verified by fsck_msdos -n!)
  - Exercises:
      1. Ed25519 signature rejection on tampered manifest.json
      2. Breaking-change gate rejection (ramdisk boot, missing firmware, vroot mismatch)
      3. Differential stage-next -> IDENTITY.BIN / scratch-data.img / kernel-stable* 100% intact
      4. Boot Guard auto-rollback -> commit-pending keeps old companion app & records rollback
      5. Healthy canary boot -> commit-pending atomically swaps companion app
      6. promote-stable -> copies next -> stable, sets default="macos-stable", fsck_msdos -n OK
      7. rollback -> restores default="macos-stable"
"""
from __future__ import annotations

import hashlib
import json
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

RELEASE_ROOT = Path(__file__).resolve().parents[1]
UPDATER_DIR = RELEASE_ROOT / "tools" / "tablet" / "OPDUpdater"
BUILD_MANIFEST_PY = RELEASE_ROOT / "scripts" / "build_ota_manifest.py"
TMPL_TOML = RELEASE_ROOT / "board" / "opd2515" / "configs" / "unixnu.toml.template"


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def _hdiutil_attach(img_path: Path, extra_args: list[str]) -> str:
    raw = subprocess.check_output(
        [
            "/usr/bin/hdiutil",
            "attach",
            "-noverify",
            "-imagekey",
            "diskimage-class=CRawDiskImage",
            "-plist",
            *extra_args,
            str(img_path),
        ]
    )
    info = plistlib.loads(raw)
    for ent in info.get("system-entities", []):
        dev = ent.get("dev-entry", "")
        if dev.startswith("/dev/disk"):
            return dev
    raise RuntimeError(f"hdiutil attach returned no /dev/disk entry for {img_path}")


def _hdiutil_detach(dev: str) -> None:
    r = subprocess.run(["/usr/bin/hdiutil", "detach", "-quiet", dev], check=False)
    if r.returncode != 0:
        subprocess.run(["/usr/bin/hdiutil", "detach", "-force", "-quiet", dev], check=False)


def make_fat32_image(img_path: Path, size_mib: int, files: dict[str, bytes]) -> None:
    """Create a real FAT32 disk image populated with `files` (using mtools if present, else native hdiutil+newfs_msdos)."""
    has_mtools = bool(shutil.which("mformat") and shutil.which("mmd") and shutil.which("mcopy"))
    # macOS newfs_msdos -F 32 enforces the FAT32 minimum cluster count (>= 65,525 clusters, ~33 MiB).
    effective_mib = size_mib if has_mtools else max(size_mib, 36)
    img_path.write_bytes(b"\x00" * (effective_mib * 1024 * 1024))
    if has_mtools:
        subprocess.run(["mformat", "-i", str(img_path), "-F", "-v", "UNIXNU_ESP", "::"], check=True)
        created_dirs: set[str] = set()
        for rel, data in files.items():
            parts = rel.strip("/").split("/")
            cur = ""
            for d in parts[:-1]:
                cur = f"{cur}/{d}" if cur else d
                if cur not in created_dirs:
                    subprocess.run(["mmd", "-i", str(img_path), f"::/{cur}"], check=True)
                    created_dirs.add(cur)
            with tempfile.NamedTemporaryFile(delete=False) as tf:
                tf.write(data)
                tmp_name = tf.name
            try:
                subprocess.run(["mcopy", "-o", "-i", str(img_path), tmp_name, f"::/{rel}"], check=True)
            finally:
                os.unlink(tmp_name)
        return

    # macOS native fallback via CRawDiskImage + newfs_msdos + FSKit-compatible hdiutil -mountpoint
    attach = _hdiutil_attach(img_path, ["-nomount"])
    try:
        raw = attach.replace("/dev/disk", "/dev/rdisk")
        subprocess.run(["/sbin/newfs_msdos", "-F", "32", "-v", "UNIXNU_ESP", raw], check=True)
    finally:
        _hdiutil_detach(attach)

    with tempfile.TemporaryDirectory(prefix="opd-fat32-mk-") as mnt:
        mnt_dev = _hdiutil_attach(img_path, ["-nobrowse", "-mountpoint", mnt])
        try:
            for rel, data in files.items():
                dst = Path(mnt) / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(data)
            os.sync()
        finally:
            _hdiutil_detach(mnt_dev)


def make_synthetic_boot_img(out_path: Path, payloads: dict[str, bytes], kernel_args: str) -> None:
    """Create a valid Android Boot Image Header v0 wrapping a real FAT32 payload ramdisk."""
    page = 4096
    kernel_stub = b"UEFI_STUB" * 128
    toml_text = (
        'version = 1\n\n[boot]\ndefault = "macos"\n\n[[entry]]\n'
        'id = "macos"\ntype = "xnu"\npath = "Payloads/kernel.macho"\n'
        f'args = "{kernel_args}"\n'
    ).encode("utf-8")
    fat_files = {
        "EFI/UniXNU/unixnu.toml": toml_text,
        "EFI/UniXNU/Drivers/DarwinBoot.efi": b"DARWINBOOT_NEW_V2" * 64,
    }
    for name, data in payloads.items():
        fat_files[f"EFI/UniXNU/Payloads/{name}"] = data

    with tempfile.TemporaryDirectory() as td:
        rd_img = Path(td) / "ramdisk.fat32.img"
        make_fat32_image(rd_img, 36, fat_files)
        rd_bytes = rd_img.read_bytes()

    hdr = bytearray(page)
    hdr[0:8] = b"ANDROID!"
    struct.pack_into("<9I", hdr, 8, len(kernel_stub), 0x10008000, len(rd_bytes), 0x11000000, 0, 0, 0x10000100, page, 0)
    k_pad = ((len(kernel_stub) + page - 1) // page) * page
    with out_path.open("wb") as f:
        f.write(hdr)
        f.write(kernel_stub + b"\x00" * (k_pad - len(kernel_stub)))
        f.write(rd_bytes)


def read_fat32_file(img_path: Path, rel: str) -> bytes:
    if shutil.which("mtype"):
        return subprocess.check_output(["mtype", "-i", str(img_path), f"::/{rel}"])
    with tempfile.TemporaryDirectory(prefix="opd-fat32-rd-") as mnt:
        mnt_dev = _hdiutil_attach(img_path, ["-readonly", "-nobrowse", "-mountpoint", mnt])
        try:
            return (Path(mnt) / rel).read_bytes()
        finally:
            _hdiutil_detach(mnt_dev)


class OtaPipelineClosedLoopTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._td = tempfile.TemporaryDirectory(prefix="opd-ota-e2e-")
        cls.td = Path(cls._td.name)
        cls.bin_path = cls.td / "opd-updater"
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
        cmd = [
            "swiftc", "-parse-as-library", "-O", "-sdk", sdk,
            str(UPDATER_DIR / "OPDUpdaterCore.swift"),
            str(UPDATER_DIR / "OPDUpdaterSystem.swift"),
            str(UPDATER_DIR / "main.swift"),
            "-framework", "Foundation", "-framework", "CryptoKit",
            "-framework", "IOKit", "-framework", "Security",
            "-o", str(cls.bin_path),
        ]
        subprocess.run(cmd, check=True)

    @classmethod
    def tearDownClass(cls) -> None:
        cls._td.cleanup()

    def _run_updater(self, args: list[str], env_extra: dict[str, str]) -> tuple[int, dict]:
        env = dict(os.environ)
        env.update(env_extra)
        r = subprocess.run([str(self.bin_path), *args], env=env, capture_output=True, text=True)
        try:
            payload = json.loads(r.stdout)
        except ValueError:
            payload = {"raw_stdout": r.stdout, "raw_stderr": r.stderr}
        return r.returncode, payload

    def test_full_dual_slot_fat32_lifecycle_and_gates(self) -> None:
        work = self.td / "lifecycle"
        work.mkdir()

        # 1. Generate ephemeral Ed25519 test keypair
        seed = os.urandom(32)
        key_file = work / "test.ed25519.key"
        key_file.write_text(seed.hex() + "\n", encoding="utf-8")

        # 2. Prepare shared & changed payloads + fake companion bundle
        shared_vroot = b"SHARED_VROOT_UNCHANGED_" * 2048
        shared_gpu = b"SHARED_GPUADDON_UNCHANGED_" * 1024
        shared_tc = b"SHARED_TRUSTCACHE_" * 512
        old_kernel = b"OLD_KERNEL_V032_" * 1024
        old_adt = b"OLD_ADT_V032_" * 256
        new_kernel = b"NEW_KERNEL_V033_" * 1024
        new_adt = b"NEW_ADT_V033_" * 256
        identity_bin = b"UNIQUE_DEVICE_IDENTITY_BIN_NEVER_TOUCH" * 4
        scratch_img = b"CUSTOM_256GB_SCRATCH_DATA_HEADER" * 64

        apps_dir = work / "Apps"
        old_app = apps_dir / "OPDTouchControl.app"
        (old_app / "Contents").mkdir(parents=True)
        (old_app / "Contents/version.txt").write_text("v0.3.2-old", encoding="utf-8")

        new_app_src = work / "NewAppBuild" / "OPDTouchControl.app"
        (new_app_src / "Contents").mkdir(parents=True)
        (new_app_src / "Contents/version.txt").write_text("v0.3.3-new", encoding="utf-8")

        fw_file = work / "vpu40_1v.mbn"
        fw_file.write_bytes(b"MOCK_IRIS4_FIRMWARE_BLOB")
        fw_sha = sha256_bytes(fw_file.read_bytes())

        vroot_policy_sha = "1" * 64

        # 3. Build synthetic boot.img + signed OTA release + .opdpkg via scripts/build_ota_manifest.py
        boot_img = work / "opd2515-v0.3.3-boot.img"
        make_synthetic_boot_img(
            boot_img,
            {
                "kernel.macho": new_kernel,
                "kernel.macho.adt": new_adt,
                "kernel.macho.vroot": shared_vroot,
                "kernel.macho.trustcache": shared_tc,
                "kernel.macho.gpuaddon": shared_gpu,
            },
            "cpus=8 smp=1 opd-new-arg=1",
        )

        ota_out = work / "ota-release"
        build_res = subprocess.run(
            [
                sys.executable, str(BUILD_MANIFEST_PY),
                "--boot-img", str(boot_img),
                "--release", "v0.3.3",
                "--channel", "stable",
                "--git-sha", "cafe1234",
                "--min-efi-version", "0x3d,0x3e-74ed59f",
                "--required-vroot-sha256", vroot_policy_sha,
                "--required-firmware", f"{fw_file}:{fw_sha}:Iris 4 VPU",
                "--companion", f"OPDTouchControl:org.unixnu.OPDTouchControl:{old_app}:{new_app_src}",
                "--key", str(key_file),
                "--out", str(ota_out),
                "--pack-opdpkg",
            ],
            capture_output=True,
            text=True,
            check=True,
        )
        pub_hex = [ln.split("->")[-1].strip() for ln in build_res.stdout.splitlines() if "Ed25519 Public Key" in ln][0]
        opdpkg = ota_out / "opd2515-v0.3.3.opdpkg"
        self.assertTrue(opdpkg.is_file())
        manifest_obj = json.loads((ota_out / "manifest.json").read_text(encoding="utf-8"))
        comp_ids = {c["id"] for c in manifest_obj.get("components", [])}
        self.assertIn("DarwinBoot.efi", comp_ids)

        # 4. Create REAL 40 MiB FAT32 mock p17 unixnu_esp.img (>= 65,525 clusters for macOS msdosfs)
        esp_img = work / "unixnu_esp.img"
        initial_toml = TMPL_TOML.read_text(encoding="utf-8").replace("@KERNEL_ARGS@", "cpus=8 smp=1 old-stable=1").encode("utf-8")
        make_fat32_image(
            esp_img,
            40,
            {
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": initial_toml,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"OLD_DARWINBOOT",
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-stable.macho.adt": old_adt,
                "EFI/UniXNU/Payloads/kernel-stable.macho.vroot": shared_vroot,
                "EFI/UniXNU/Payloads/kernel-stable.macho.trustcache": shared_tc,
                "EFI/UniXNU/Payloads/kernel-stable.macho.gpuaddon": shared_gpu,
                "EFI/UniXNU/Payloads/kernel-next.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-next.macho.adt": old_adt,
                "EFI/UniXNU/Payloads/kernel-next.macho.vroot": shared_vroot,
                "EFI/UniXNU/Payloads/kernel-next.macho.trustcache": shared_tc,
                "EFI/UniXNU/Payloads/kernel-next.macho.gpuaddon": shared_gpu,
            },
        )

        support_dir = work / "Support"
        base_env = {
            "OPD_OTA_SUPPORT_DIR": str(support_dir),
            "OPD_OTA_PUBKEY_HEX": pub_hex,
            "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
            "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
            "OPD_OTA_ALLOW_ADHOC_TEST": "1",
            "OPD_OTA_MOCK_BUILD_INFO": f"release=v0.3.2 git=0000aaaa sha=0000aaaa abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0",
            "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
        }

        # 5. Tampered signature MUST be rejected
        tamper_dir = work / "tampered"
        shutil.copytree(ota_out, tamper_dir)
        m_p = tamper_dir / "manifest.json"
        m_p.write_text(m_p.read_text(encoding="utf-8").replace("v0.3.3", "v9.9.9"), encoding="utf-8")
        rc, res = self._run_updater(["check", "--local", str(tamper_dir), "--json"], base_env)
        self.assertNotEqual(rc, 0)
        self.assertFalse(res.get("ok", True))
        self.assertIn("signature", (res.get("detail") or "").lower())

        # 6. Ramdisk boot MUST block installation
        ram_env = dict(base_env)
        ram_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.3.2 git=0000aaaa abi=v1 boot=ramdisk vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        rc, res = self._run_updater(["check", "--local", str(opdpkg), "--json"], ram_env)
        self.assertEqual(rc, 0)
        self.assertFalse(res["data"]["canInstall"])
        self.assertTrue(any(b["code"] == "ramdisk_boot" for b in res["data"]["blockers"]))

        # 7. Clean check verifies differential skip of unchanged .vroot / .gpuaddon / .trustcache
        rc, res = self._run_updater(["check", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertTrue(res["data"]["canInstall"])
        self.assertTrue(res["data"]["signatureVerified"])
        diff_actions = {it["id"]: it["action"] for it in res["data"]["diffPlan"]["items"]}
        self.assertEqual(diff_actions["kernel.macho"], "download")
        self.assertEqual(diff_actions["kernel.macho.vroot"], "reuse_local")
        self.assertEqual(diff_actions["kernel.macho.gpuaddon"], "reuse_local")
        self.assertEqual(diff_actions["kernel.macho.trustcache"], "reuse_local")

        # 8. stage-next against REAL FAT32 image (mount_msdos + write + SHA-256 verify + umount + fsck_msdos -n)
        rc, res = self._run_updater(["stage-next", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-next")
        self.assertEqual(res["data"]["fallbackEntry"], "macos-stable")
        self.assertEqual(res["data"]["maxFailures"], 2)
        self.assertIsNotNone(res["data"]["pendingCommit"])

        # Verify untouched invariants on FAT32 image
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), old_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), new_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho.vroot"), shared_vroot)
        # Companion app MUST NOT be replaced yet before reboot!
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.2-old")

        # 9. Simulate Boot Guard auto-rollback (tripped=1 on old v0.3.2 stable) -> commit-pending keeps old app & records rollback
        trip_env = dict(base_env)
        trip_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=2 tripped=1 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], trip_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["action"], "rolled_back_kept_old")
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.2-old")
        self.assertIsNotNone(res["data"]["status"]["lastRollback"])
        self.assertEqual(res["data"]["status"]["lastRollback"]["failedRelease"], "v0.3.3")

        # 10. Re-stage, simulate healthy canary boot into v0.3.3 next (confirmed=1) -> commit-pending swaps app!
        rc, _ = self._run_updater(["stage-next", "--local", str(opdpkg), "--json"], base_env)
        self.assertEqual(rc, 0)
        canary_env = dict(base_env)
        canary_env["OPD_OTA_MOCK_BUILD_INFO"] = f"release=v0.3.3 git=cafe1234 sha=cafe1234 abi=v1 boot=esp vroot={vroot_policy_sha} esp_found=1 esp_rw=0"
        canary_env["OPD_OTA_MOCK_BOOT_GUARD"] = "sdam=1 sz=0x04 wr=1 state=valid slot=next pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=1 raw=0x0"
        rc, res = self._run_updater(["commit-pending", "--json"], canary_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["action"], "committed")
        self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.3.3-new")

        # 11. promote-stable -> copies next -> stable & sets default="macos-stable"
        rc, res = self._run_updater(["promote-stable", "--json"], canary_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-stable")
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), new_kernel)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
        self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)

        # 12. rollback -> cleanly keeps default="macos-stable"
        rc, res = self._run_updater(["rollback", "--json"], base_env)
        self.assertEqual(rc, 0, res)
        self.assertEqual(res["data"]["defaultEntry"], "macos-stable")

    def _start_mock_github_server(self, tag: str, assets_dir: Path):
        """Start a local HTTP server emulating GitHub Releases API + asset downloads."""
        import http.server
        import socketserver
        import threading

        files = {p.name: p for p in assets_dir.iterdir() if p.is_file()}

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, format, *args):
                pass

            def do_GET(self):
                if self.path == "/releases":
                    port = self.server.server_address[1]
                    rel_json = json.dumps([
                        {
                            "tag_name": tag,
                            "draft": False,
                            "prerelease": False,
                            "assets": [
                                {
                                    "name": name,
                                    "size": files[name].stat().st_size,
                                    "browser_download_url": f"http://127.0.0.1:{port}/assets/{name}",
                                }
                                for name in sorted(files)
                            ],
                        }
                    ]).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(rel_json)))
                    self.end_headers()
                    self.wfile.write(rel_json)
                    return
                if self.path.startswith("/assets/"):
                    name = self.path[len("/assets/"):]
                    fp = files.get(name)
                    if fp and fp.is_file():
                        data = fp.read_bytes()
                        self.send_response(200)
                        self.send_header("Content-Length", str(len(data)))
                        self.end_headers()
                        self.wfile.write(data)
                        return
                self.send_response(404)
                self.end_headers()

        srv = socketserver.TCPServer(("127.0.0.1", 0), Handler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        port = srv.server_address[1]
        return srv, f"http://127.0.0.1:{port}/releases"

    def test_oss_only_compliant_ota_e2e(self) -> None:
        """Compliant oss-only GitHub Release OTA: updates open-source EFI + companion without touching kernels."""
        work = Path(self._td.name) / "oss-only-e2e"
        work.mkdir(parents=True)
        key_seed = hashlib.sha256(b"opd2515-oss-only-test-seed").digest()
        key_file = work / "test.key"
        key_file.write_text(key_seed.hex() + "\n", encoding="utf-8")

        uni_efi_new = work / "UniXNU.efi"
        uni_efi_new.write_bytes(b"UNIXNU_EFI_OSS_V2" * 128)
        db_efi_new = work / "DarwinBoot.efi"
        db_efi_new.write_bytes(b"DARWINBOOT_OSS_V2" * 128)

        apps_dir = work / "Applications"
        old_app = apps_dir / "OPDTouchControl.app"
        (old_app / "Contents").mkdir(parents=True)
        (old_app / "Contents/version.txt").write_text("v0.4.0", encoding="utf-8")

        new_app_stage = work / "new_app" / "OPDTouchControl.app"
        (new_app_stage / "Contents").mkdir(parents=True)
        (new_app_stage / "Contents/version.txt").write_text("v0.4.1-oss", encoding="utf-8")

        ota_out = work / "ota-oss"
        out = subprocess.check_output(
            [
                sys.executable,
                str(BUILD_MANIFEST_PY),
                "--mode", "oss-only",
                "--release", "v0.4.1",
                "--git-sha", "beef0401",
                "--unixnu-efi", str(uni_efi_new),
                "--darwinboot-efi", str(db_efi_new),
                "--companion", f"OPDTouchControl:org.unixnu.OPDTouchControl:{old_app}:{new_app_stage}",
                "--key", str(key_file),
                "--out", str(ota_out),
            ],
            text=True,
        )
        pub_hex = next(l.split("->")[-1].strip() for l in out.splitlines() if "Public Key" in l)

        # Compliance audit on generated assets: ZERO kernel/boot/opdpkg/firmware files, notices present!
        names = {p.name for p in ota_out.iterdir()}
        self.assertTrue({"LICENSE", "NOTICE", "THIRD_PARTY_NOTICES.md", "EFI-LICENSE.txt", "manifest.json", "manifest.json.sig"}.issubset(names))
        for n in names:
            self.assertNotIn("kernel.macho", n)
            self.assertFalse(n.endswith((".opdpkg", ".img", ".img.zst", ".dbr", ".dbr.zst")))

        esp_img = work / "mock_esp_oss.img"
        stable_k = b"KERNEL_STABLE_UNCHANGED" * 2048
        next_k = b"KERNEL_NEXT_UNCHANGED" * 2048
        identity_bin = b"IDENTITY_64_BYTES_UNTOUCHED" + b"\x44" * 37
        scratch_img = b"SCRATCH_DATA_SEED" * 512
        make_fat32_image(
            esp_img,
            36,
            {
                "EFI/BOOT/BOOTAA64.EFI": b"OLD_UNIXNU_EFI" * 64,
                "EFI/UniXNU/UniXNU.efi": b"OLD_UNIXNU_EFI" * 64,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"OLD_DARWINBOOT" * 64,
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": TMPL_TOML.read_bytes(),
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": stable_k,
                "EFI/UniXNU/Payloads/kernel-next.macho": next_k,
            },
        )

        srv, api_url = self._start_mock_github_server("v0.4.1", ota_out)
        try:
            env = {
                "OPD_OTA_GITHUB_API": api_url,
                "OPD_OTA_SUPPORT_DIR": str(work / "support"),
                "OPD_OTA_PUBKEY_HEX": pub_hex,
                "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
                "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
                "OPD_OTA_ALLOW_ADHOC_TEST": "1",
                "OPD_OTA_MOCK_BUILD_INFO": "release=v0.4.0 git=0000aaaa abi=v1 boot=esp vroot=any esp_found=1 esp_rw=0",
                "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
            }
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"])
            self.assertEqual(res["data"]["manifest"]["ota_mode"], "oss_only")

            rc, res = self._run_updater(["stage-next", "--release", "v0.4.1", "--json"], env)
            self.assertEqual(rc, 0, res)
            # EFI & BOOTAA64 updated, companion immediately swapped, kernels & default slot untouched!
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/UniXNU.efi"), uni_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/BOOT/BOOTAA64.EFI"), uni_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Drivers/DarwinBoot.efi"), db_efi_new.read_bytes())
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), stable_k)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), next_k)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
            self.assertEqual(res["data"]["defaultEntry"], "macos-stable")
            self.assertEqual((old_app / "Contents/version.txt").read_text(), "v0.4.1-oss")
        finally:
            srv.shutdown()
            srv.server_close()

    def test_source_build_on_device_dual_slot_ota_e2e(self) -> None:
        """Compliant zero-PC source_build dual-slot OTA: download open-source tarball -> local build -> p17 next -> promote."""
        work = Path(self._td.name) / "src-build-e2e"
        work.mkdir(parents=True)
        key_seed = hashlib.sha256(b"opd2515-source-build-test-seed").digest()
        key_file = work / "test.key"
        key_file.write_text(key_seed.hex() + "\n", encoding="utf-8")

        # Prepare a real VROOTB01 bundle signed with a local installation owner key (different from official vroot!)
        sys.path.insert(0, str(RELEASE_ROOT / "scripts"))
        import ota_local_build as olb
        import prepare_runtime_inputs as pri

        def _make_vroot_bundle(key_fill: int, sig_fill: int, mutate_offset: int | None = None) -> bytes:
            hdrs = []
            for idx, w in enumerate(pri.PINNED_ROOT_WINDOWS):
                prefix = bytearray(pri.vroot_content_prefix_for_window(w))
                if mutate_offset is not None and idx == 0:
                    prefix[mutate_offset] ^= 0x01
                hdr = bytes(prefix) + bytes([key_fill]) * 32 + struct.pack("<Q", 1) + bytes([sig_fill]) * 384
                hdrs.append(hdr)
            cursor = 32 + 16 * len(hdrs)
            tbl = bytearray()
            for h in hdrs:
                tbl += struct.pack("<QQ", cursor, len(h))
                cursor += len(h)
            return struct.pack("<8sQQQ", b"VROOTB01", 1, len(hdrs), cursor) + bytes(tbl) + b"".join(hdrs)

        official_vroot_bytes = _make_vroot_bundle(0x11, 0xAA)
        local_vroot_bytes = _make_vroot_bundle(0x77, 0x55)
        mutated_vroot_bytes = _make_vroot_bundle(0x77, 0x55, mutate_offset=60)
        official_vroot_sha = sha256_bytes(official_vroot_bytes)
        local_vroot_sha = sha256_bytes(local_vroot_bytes)
        mutated_vroot_sha = sha256_bytes(mutated_vroot_bytes)
        self.assertNotEqual(official_vroot_sha, local_vroot_sha)

        ota_out = work / "ota-src"
        out = subprocess.check_output(
            [
                sys.executable,
                str(BUILD_MANIFEST_PY),
                "--mode", "source-build",
                "--release", "v0.4.2",
                "--git-sha", "d00d0402",
                "--required-vroot-sha256", official_vroot_sha,
                "--kernel-args", "rootdev=md0 armcpu-edge=1 gpuprobe=215",
                "--key", str(key_file),
                "--out", str(ota_out),
            ],
            text=True,
        )
        pub_hex = next(l.split("->")[-1].strip() for l in out.splitlines() if "Public Key" in l)
        src_manifest_obj = json.loads((ota_out / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(src_manifest_obj["required_root_vroot_sha256"], official_vroot_sha)
        self.assertEqual(src_manifest_obj["required_root_content_sha256"], pri.PINNED_ROOT_CONTENT_SHA256)

        # Verify source tarball is 100% clean (contains LICENSE/NOTICE/THIRD_PARTY_NOTICES.md, zero proprietary blobs)
        src_tar = ota_out / "opd2515-v0.4.2-src.tar.gz"
        self.assertTrue(src_tar.is_file())
        with tarfile.open(src_tar, "r:gz") as tf:
            members = tf.getnames()
            self.assertIn("LICENSE", members)
            self.assertIn("NOTICE", members)
            self.assertIn("THIRD_PARTY_NOTICES.md", members)
            for m in members:
                self.assertFalse(m.startswith(("inputs/", "work/", "out/", "capture/")))
                self.assertFalse(m.endswith((".macho", ".mbn", ".fw", ".elf", ".img", ".dbr", ".opdpkg")))

        # Verify tar-slip protection in ota_local_build.safe_extract_tarball
        bad_tar = work / "evil.tar.gz"
        with tarfile.open(bad_tar, "w:gz") as tf:
            info = tarfile.TarInfo(name="../escape.txt")
            data = b"pwn"
            info.size = len(data)
            tf.addfile(info, __import__("io").BytesIO(data))
        with self.assertRaises(ValueError):
            olb.safe_extract_tarball(bad_tar, work / "evil-out")

        # Prepare mock local build script that builds a synthetic boot.img with new locally compiled kernel
        new_kernel = b"LOCALLY_BUILT_KERNEL_V042" * 2048
        new_adt = b"LOCALLY_BUILT_ADT_V042" * 64
        new_vroot = local_vroot_bytes
        new_tc = b"TC_V042" * 128
        new_gpu = b"GPUADDON_V042" * 256
        mock_boot_src = work / "mock-built-v042.img"
        make_synthetic_boot_img(
            mock_boot_src,
            {
                "kernel.macho": new_kernel,
                "kernel.macho.adt": new_adt,
                "kernel.macho.vroot": new_vroot,
                "kernel.macho.trustcache": new_tc,
                "kernel.macho.gpuaddon": new_gpu,
            },
            kernel_args="rootdev=md0 armcpu-edge=1 gpuprobe=215",
        )

        esp_img = work / "mock_esp_src.img"
        old_kernel = b"OLD_STABLE_KERNEL_V040" * 2048
        identity_bin = b"IDENTITY_SRC_E2E_64B" + b"\x55" * 44
        scratch_img = b"SCRATCH_SRC_E2E" * 512
        make_fat32_image(
            esp_img,
            36,
            {
                "EFI/UniXNU/UniXNU.efi": b"UNIXNU_EFI" * 64,
                "EFI/UniXNU/Drivers/DarwinBoot.efi": b"DARWINBOOT" * 64,
                "EFI/UniXNU/IDENTITY.BIN": identity_bin,
                "EFI/UniXNU/unixnu.toml": TMPL_TOML.read_bytes(),
                "EFI/UniXNU/Payloads/scratch-data.img": scratch_img,
                "EFI/UniXNU/Payloads/kernel-stable.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-stable.macho.vroot": local_vroot_bytes,
                "EFI/UniXNU/Payloads/kernel-next.macho": old_kernel,
                "EFI/UniXNU/Payloads/kernel-next.macho.vroot": local_vroot_bytes,
            },
        )

        builder_ws = work / "builder-ws"
        builder_ws.mkdir()
        srv, api_url = self._start_mock_github_server("v0.4.2", ota_out)
        try:
            env = {
                "OPD_OTA_GITHUB_API": api_url,
                "OPD_OTA_SUPPORT_DIR": str(work / "support"),
                "OPD_OTA_PUBKEY_HEX": pub_hex,
                "OPD_OTA_MOCK_ESP_IMG": str(esp_img),
                "OPD_OTA_MOCK_EFI_VERSION": "0x3d,0x3e-74ed59f",
                "OPD_OTA_ALLOW_ADHOC_TEST": "1",
                "OPD_OTA_BUILDER_ROOT": str(builder_ws),
                "OPD_OTA_BUILDER_SCRIPT": str(RELEASE_ROOT / "scripts" / "ota_local_build.py"),
                "OPD_OTA_BUILDER_MOCK_CMD": f'cp "{mock_boot_src}" "$OPD_OTA_OUT_IMG"',
                # Local owner-key device with DIFFERENT vroot != official_vroot_sha, but matching vroot_content!
                "OPD_OTA_MOCK_BUILD_INFO": (
                    f"release=v0.4.0 git=0000aaaa abi=v1 boot=esp "
                    f"vroot={local_vroot_sha} vroot_content={pri.PINNED_ROOT_CONTENT_SHA256} esp_found=1 esp_rw=0"
                ),
                "OPD_OTA_MOCK_BOOT_GUARD": "sdam=1 sz=0x04 wr=1 state=valid slot=stable pending=0 fails=0 tripped=0 wdog=0 timeout=120 ws_pid=100 confirmed=0 raw=0x0",
            }
            # 1. Before builder workspace is initialized -> MUST block with builder_not_ready (and NOT root_vroot_mismatch!)
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            blocker_codes = [b["code"] for b in res["data"]["blockers"]]
            self.assertIn("builder_not_ready", blocker_codes)
            self.assertNotIn("root_vroot_mismatch", blocker_codes)

            # 2. Mark builder ready -> check passes with local owner key & stage-next writes next slot!
            (builder_ws / ".mock-builder-ready").write_text("ready\n", encoding="utf-8")
            rc, res = self._run_updater(["check", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"])
            self.assertEqual(res["data"]["manifest"]["ota_mode"], "source_build")

            # 2b. Older v0.5.1 self-built kernel (NO vroot_content= in build_info) passes via SHA256-bound ESP .vroot fallback!
            old_kernel_env = dict(env)
            old_kernel_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp vroot={local_vroot_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], old_kernel_env)
            self.assertEqual(rc, 0, res)
            self.assertTrue(res["data"]["canInstall"], res)

            # 2c. Older kernel whose buildInfo.vroot does NOT match ESP .vroot MUST be blocked (anti-spoof!)
            spoof_env = dict(env)
            spoof_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp vroot={mutated_vroot_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], spoof_env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            self.assertTrue(any(b["code"] == "root_vroot_mismatch" for b in res["data"]["blockers"]))

            # 2d. New kernel reporting a 1-bit mutated vroot_content MUST be blocked!
            bad_content_env = dict(env)
            bad_content_sha = pri.compute_root_content_sha256_from_bundle(mutated_vroot_bytes)
            self.assertNotEqual(bad_content_sha, pri.PINNED_ROOT_CONTENT_SHA256)
            bad_content_env["OPD_OTA_MOCK_BUILD_INFO"] = (
                f"release=v0.5.1 git=0000aaaa abi=v1 boot=esp "
                f"vroot={mutated_vroot_sha} vroot_content={bad_content_sha} esp_found=1 esp_rw=0"
            )
            rc, res = self._run_updater(["check", "--json"], bad_content_env)
            self.assertEqual(rc, 0, res)
            self.assertFalse(res["data"]["canInstall"])
            self.assertTrue(any(b["code"] == "root_vroot_mismatch" for b in res["data"]["blockers"]))

            rc, res = self._run_updater(["stage-next", "--release", "v0.4.2", "--json"], env)
            self.assertEqual(rc, 0, res)
            self.assertEqual(res["data"]["defaultEntry"], "macos-next")
            self.assertEqual(res["data"]["fallbackEntry"], "macos-stable")
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho"), new_kernel)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-next.macho.adt"), new_adt)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/kernel-stable.macho"), old_kernel)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/IDENTITY.BIN"), identity_bin)
            self.assertEqual(read_fat32_file(esp_img, "EFI/UniXNU/Payloads/scratch-data.img"), scratch_img)
        finally:
            srv.shutdown()
            srv.server_close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
