#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import importlib.util
import io
import json
from pathlib import Path
import tarfile
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
SCRIPTS_DIR = REPO_ROOT / "scripts"

spec = importlib.util.spec_from_file_location("assemble_wine_rootfs", SCRIPTS_DIR / "assemble-wine-rootfs.py")
assemble_wine_rootfs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(assemble_wine_rootfs)

import sys
sys.path.insert(0, str(SCRIPTS_DIR))
import bundle_manifest
import rootfs_paths


class TestW341Rootfs(unittest.TestCase):
    def test_stage_dxvk_rejects_symlink_escape(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            secret = tmp_path / "host_secret.dll"
            secret.write_bytes(b"SECRET")
            tar_path = tmp_path / "dxvk-bad.tar.gz"
            with tarfile.open(tar_path, "w:gz") as tf:
                info = tarfile.TarInfo("dxvk/x64/d3d11.dll")
                info.type = tarfile.SYMTYPE
                info.linkname = str(secret)
                tf.addfile(info)
            rootfs = tmp_path / "rootfs"
            rootfs.mkdir()
            with self.assertRaises(RuntimeError):
                assemble_wine_rootfs.stage_dxvk(rootfs, tar_path, [])

    def test_rootfs_paths_and_bundle_manifest_basics(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            root = tmp_path / "root"
            root.mkdir()
            rootfs_paths.ensure_guest_directory(str(root), "/etc/sub", 0o755)
            src = tmp_path / "src.txt"
            src.write_text("ok", encoding="utf-8")
            dst = rootfs_paths.install_guest_file(str(root), "/etc/sub/a.txt", str(src), 0o644)
            self.assertEqual(Path(dst).read_text(encoding="utf-8"), "ok")

            manifest = tmp_path / "manifest.json"
            manifest.write_text(
                json.dumps({
                    "schemaVersion": 1,
                    "initramfs": "initramfs.cpio",
                    "vmlinux": "vmlinux",
                    "kernelDist": "kernel",
                    "bytesModule": "bytes.wasm",
                    "disk": None,
                }),
                encoding="utf-8",
            )
            paths, disk_path, disk_mode = bundle_manifest.read_bundle_manifest(manifest)
            self.assertEqual(len(paths), 4)
            self.assertIsNone(disk_path)
            self.assertIsNone(disk_mode)


if __name__ == "__main__":
    unittest.main()
