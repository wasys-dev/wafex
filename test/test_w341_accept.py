#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest import mock


def _load_module(name: str, rel_path: str):
    root = Path(__file__).resolve().parent.parent
    spec = importlib.util.spec_from_file_location(name, root / rel_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


prep = _load_module("prepare_acceptance_variant", "scripts/prepare-acceptance-variant.py")
acc = _load_module("run_chrome_dxvk_acceptance", "scripts/run-chrome-dxvk-acceptance.py")


class Wave341AcceptanceTests(unittest.TestCase):
    def test_ensure_ext4_capacity_resize2fs_error_includes_stderr(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            img = Path(td) / "disk.ext4"
            img.write_bytes(b"\x00" * (8 * 1024 * 1024))
            fake_e2fsck = Path(td) / "e2fsck"
            fake_resize2fs = Path(td) / "resize2fs"
            fake_e2fsck.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_resize2fs.write_text("#!/bin/sh\necho 'resize2fs boom' >&2\nexit 1\n", encoding="utf-8")
            fake_e2fsck.chmod(0o755)
            fake_resize2fs.chmod(0o755)

            with (
                mock.patch.object(prep, "inspect_ext4_free_space", return_value={"freeBytesInsideImage": 0}),
                mock.patch.object(
                    prep.shutil,
                    "which",
                    side_effect=lambda name: str(fake_e2fsck) if name == "e2fsck" else str(fake_resize2fs),
                ),
            ):
                with self.assertRaisesRegex(RuntimeError, "resize2fs boom"):
                    prep.ensure_ext4_capacity(img, 1024 * 1024)

    def test_resolve_chrome_tmp_dir_creates_target(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            target = Path(td) / "nested" / "chrome-tmp"
            resolved = acc.resolve_chrome_tmp_dir(target)
            self.assertEqual(resolved, target.resolve())
            self.assertTrue(resolved.is_dir())


if __name__ == "__main__":
    unittest.main()
