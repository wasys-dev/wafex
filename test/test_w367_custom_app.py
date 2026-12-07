import importlib.util
import io
import json
from contextlib import redirect_stdout
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock


REPO_ROOT = Path(__file__).resolve().parent.parent


def _load_module(name: str, rel_path: str):
    mod_path = REPO_ROOT / rel_path
    spec = importlib.util.spec_from_file_location(name, mod_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


PREP_MOD = _load_module("prepare_acceptance_variant", "scripts/prepare-acceptance-variant.py")
ACCEPT_MOD = _load_module("run_chrome_dxvk_acceptance", "scripts/run-chrome-dxvk-acceptance.py")


class Wave367CustomAppRunnerTests(unittest.TestCase):
    def test_dxvk_guest_runner_c_has_d3d8_and_custom_app_profile(self) -> None:
        src = (REPO_ROOT / "scripts/dxvk-guest-runner.c").read_text(encoding="utf-8")
        self.assertIn("d3d8,d3d9,d3d10core,d3d11,dxgi=n", src)
        self.assertIn('{"custom-app", NULL, NULL, NULL, NULL}', src)
        self.assertIn("/etc/dxvk-runner-custom-pe", src)
        self.assertIn("/etc/dxvk-runner-custom-cwd", src)
        self.assertIn("/etc/dxvk-runner-custom-args", src)
        self.assertIn("/etc/dxvk-runner-custom-env", src)
        self.assertIn("app_timeout_sec = 300;", src)
        self.assertIn("g_done_marker == NULL && !g_app_fail_marker[0]", src)

    def test_prepare_variant_inject_dir_exclude_and_custom_app(self) -> None:
        self.assertIn("d3d8,d3d9,d3d10core,d3d11,dxgi=n", PREP_MOD.FAST_WINE_X11_RUN)

        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            game_dir = tmp / "game"
            (game_dir / "data").mkdir(parents=True)
            (game_dir / "__pycache__").mkdir()
            (game_dir / "game.exe").write_bytes(b"MZ" + b"\x00" * 64)
            (game_dir / "game.pdb").write_bytes(b"PDB" * 10)
            (game_dir / "__pycache__" / "junk.pyc").write_bytes(b"JUNK")
            (game_dir / "data" / "pak0.dat").write_bytes(b"PAK" * 32)

            dirs, files, total_bytes = PREP_MOD.collect_inject_dir_entries(
                game_dir, "/tmp/wineprefix/drive_c/game", ["*.pdb", "__pycache__"]
            )
            self.assertEqual(dirs, ["/tmp/wineprefix/drive_c/game", "/tmp/wineprefix/drive_c/game/data"])
            dst_paths = [dst for _, dst, _ in files]
            self.assertEqual(
                sorted(dst_paths),
                [
                    "/tmp/wineprefix/drive_c/game/data/pak0.dat",
                    "/tmp/wineprefix/drive_c/game/game.exe",
                ],
            )
            self.assertEqual(total_bytes, 66 + 96)

            base_img = tmp / "base.ext4"
            out_img = tmp / "out.ext4"
            base_img.write_bytes(b"\x00" * 4096)

            argv = [
                "prepare-acceptance-variant.py",
                "--base",
                str(base_img),
                "--output",
                str(out_img),
                "--profile",
                "custom-app",
                "--custom-pe",
                r"C:\game\game.exe",
                "--custom-cwd",
                "/tmp/wineprefix/drive_c/game",
                "--custom-arg=-windowed",
                "--custom-env",
                "WINEDLLOVERRIDES=d3d8=n",
                "--inject-dir",
                f"{game_dir}:/tmp/wineprefix/drive_c/game",
                "--inject-dir-exclude",
                "*.pdb",
                "--inject-dir-exclude",
                "__pycache__",
                "--pre-check",
                "--dry-run",
            ]
            out_buf = io.StringIO()
            fake_stats = {
                "freeBlocks": 10000,
                "freeInodes": 1000,
                "blockSize": 4096,
                "freeBytesInsideImage": 40960000,
                "autoGrowRequired": False,
                "autoGrowBytes": 0,
            }
            with mock.patch.object(PREP_MOD, "find_debugfs", return_value="/sbin/debugfs"), \
                 mock.patch.object(PREP_MOD, "inspect_ext4_free_space", return_value=fake_stats) as mock_insp, \
                 mock.patch.object(sys, "argv", argv), \
                 redirect_stdout(out_buf):
                PREP_MOD.main()

            summary = json.loads(out_buf.getvalue())
            self.assertEqual(summary["profile"], "custom-app")
            self.assertIn("/etc/dxvk-runner-custom-pe", summary["plannedWrites"])
            self.assertIn("/etc/dxvk-runner-custom-cwd", summary["plannedWrites"])
            self.assertIn("/etc/dxvk-runner-custom-args", summary["plannedWrites"])
            self.assertIn("/etc/dxvk-runner-custom-env", summary["plannedWrites"])
            self.assertGreaterEqual(mock_insp.call_args.kwargs["required_bytes"], total_bytes)
            self.assertGreaterEqual(mock_insp.call_args.kwargs["required_inodes"], len(dirs) + len(files))

            # Batched write test
            batched_cmds: list[list[str]] = []
            with mock.patch.object(PREP_MOD, "ensure_ext4_dir"), \
                 mock.patch.object(PREP_MOD, "ext4_path_exists", return_value=False), \
                 mock.patch.object(
                     PREP_MOD,
                     "run_debugfs_read",
                     return_value=mock.Mock(returncode=0, stdout="."),
                 ), \
                 mock.patch.object(
                     PREP_MOD,
                     "run_debugfs_write",
                     side_effect=lambda _img, cmds: batched_cmds.append(list(cmds)),
                 ):
                entries = PREP_MOD.write_dir_entries_batched(out_img, dirs, files)
            self.assertEqual(len(entries), 2)
            self.assertTrue(any('mkdir "/tmp/wineprefix/drive_c/game/data"' in c for batch in batched_cmds for c in batch))
            self.assertTrue(any('/tmp/wineprefix/drive_c/game/game.exe"' in c for batch in batched_cmds for c in batch))

    def test_run_chrome_acceptance_custom_app_and_http_cow_url(self) -> None:
        parser = ACCEPT_MOD.build_parser()
        args_cow = parser.parse_args(
            [
                "--initramfs",
                "/tmp/initramfs",
                "--disk-img",
                "/tmp/disk.ext4",
                "--disk-mode",
                "http-cow",
                "--profile",
                "custom-app",
                "--mode",
                "diag",
            ]
        )
        self.assertEqual(args_cow.disk_mode, "http-cow")
        self.assertEqual(args_cow.profile, "custom-app")
        url_cow = ACCEPT_MOD.build_runner_url(8080, args_cow)
        self.assertIn("&disk=http-cow", url_cow)
        self.assertNotIn("opfsName=", url_cow)

        args_opfs = parser.parse_args(
            [
                "--initramfs",
                "/tmp/initramfs",
                "--disk-img",
                "/tmp/disk.ext4",
                "--profile",
                "custom-app",
                "--mode",
                "accept",
            ]
        )
        url_opfs = ACCEPT_MOD.build_runner_url(8080, args_opfs)
        self.assertIn("&disk=opfs&opfsName=", url_opfs)
        self.assertEqual(ACCEPT_MOD.PROFILE_REQUIRED_MARKERS["custom-app"], [])

    def test_ensure_wow64_mmdevapi_com_reg_is_idempotent(self):
        updated, changed = PREP_MOD.ensure_wow64_mmdevapi_com_reg("WINE REGISTRY Version 2\n")
        self.assertTrue(changed)
        self.assertIn(
            "[Software\\\\Classes\\\\Wow6432Node\\\\CLSID\\\\{BCDE0395-E52F-467C-8E3D-C4579291692E}]",
            updated,
        )
        self.assertIn(
            "[Software\\\\Classes\\\\Wow6432Node\\\\CLSID\\\\{BCDE0395-E52F-467C-8E3D-C4579291692E}\\\\InprocServer32]",
            updated,
        )
        self.assertIn('"ThreadingModel"="Both"', updated)
        updated2, changed2 = PREP_MOD.ensure_wow64_mmdevapi_com_reg(updated)
        self.assertFalse(changed2)
        self.assertEqual(updated2, updated)


if __name__ == "__main__":
    unittest.main()
