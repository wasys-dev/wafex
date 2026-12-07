#!/usr/bin/env python3
import contextlib
import importlib.util
import io
import pathlib
import tempfile
import unittest
from unittest import mock

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def load_acceptance_module():
    path = REPO_ROOT / "scripts" / "run-chrome-dxvk-acceptance.py"
    spec = importlib.util.spec_from_file_location("run_chrome_dxvk_acceptance", path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestW358Scripts(unittest.TestCase):
    def test_detect_mount_fs_type_and_fuseblk_warning(self) -> None:
        mod = load_acceptance_module()
        mounts = (
            "/dev/sda1 / ext4 rw,relatime 0 0\n"
            "tmpfs /dev/shm tmpfs rw,nosuid,nodev 0 0\n"
            "/dev/sdb1 /mnt/ntfs\\040drive fuseblk rw,nosuid,nodev 0 0\n"
        )
        self.assertEqual(mod._detect_mount_fs_type(pathlib.Path("/dev/shm"), mounts), "tmpfs")
        self.assertEqual(mod._detect_mount_fs_type(pathlib.Path("/mnt/ntfs drive/sub"), mounts), "fuseblk")
        self.assertEqual(mod._detect_mount_fs_type(pathlib.Path("/var/tmp"), mounts), "ext4")

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            stdout_buf = io.StringIO()
            stderr_buf = io.StringIO()
            with (
                mock.patch.object(mod, "_detect_mount_fs_type", return_value="fuseblk"),
                contextlib.redirect_stdout(stdout_buf),
                contextlib.redirect_stderr(stderr_buf),
            ):
                mod.check_temp_disk_headroom(min_mib=1, path=tmp_path)
            self.assertRegex(stdout_buf.getvalue(), r"CHROME_TMP_DIR: .* free_mib=\d+\.\d+")
            self.assertIn("fuseblk", stderr_buf.getvalue())


if __name__ == "__main__":
    unittest.main()
