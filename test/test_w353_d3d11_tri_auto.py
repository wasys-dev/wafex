import importlib.util
import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
SCRIPT_PATH = ROOT / "scripts" / "prepare-acceptance-variant.py"


def _load_prepare_mod():
    spec = importlib.util.spec_from_file_location("prepare_acceptance_variant_w353", SCRIPT_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


MOD = _load_prepare_mod()


class D3D11TriangleAutoBuildTests(unittest.TestCase):
    def test_d3d11_triangle_dry_run_auto_builds_without_inject_pe(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            base_img = td_path / "base.ext4"
            out_img = td_path / "out.ext4"
            json_out = td_path / "summary.json"
            base_img.write_bytes(b"\x00" * 4096)

            argv = [
                "prepare-acceptance-variant.py",
                "--base",
                str(base_img),
                "--output",
                str(out_img),
                "--profile",
                "d3d11-triangle",
                "--dry-run",
                "--json-out",
                str(json_out),
            ]
            stdout = io.StringIO()
            with mock.patch.object(MOD, "find_debugfs", return_value="/sbin/debugfs"), \
                 mock.patch.object(sys, "argv", argv), \
                 redirect_stdout(stdout):
                MOD.main()

            summary = json.loads(json_out.read_text(encoding="utf-8"))
            self.assertEqual(summary["profile"], "d3d11-triangle")
            self.assertIsNotNone(summary["builtProfileManifest"])
            self.assertEqual(summary["builtProfileManifest"]["defines"]["D3D11_NO_DRAW"], 0)
            self.assertIn(
                "/tmp/wineprefix/drive_c/windows/system32/d3d11-triangle.exe",
                summary["plannedRemovals"],
            )
            self.assertIn(
                "/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe",
                summary["plannedWrites"],
            )

    def test_d3d11_triangle_non_dry_run_auto_builds_when_missing_in_base_and_skips_when_injected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            base_img = td_path / "base.ext4"
            out_img = td_path / "out.ext4"
            injected_pe = td_path / "custom.exe"
            base_img.write_bytes(b"\x00" * 4096)
            injected_pe.write_bytes(b"MZ" + b"\x00" * 128)

            def _fake_build_profile_pe(profile, out_dir, no_draw=False, dry_run=False, extra_args=None):
                pe_path = Path(out_dir) / "d3d11_triangle.exe"
                pe_path.write_bytes(b"MZ" + b"\x00" * 128)
                return pe_path, {"profile": profile, "noDraw": no_draw, "dryRun": dry_run, "extraArgs": extra_args}

            def _fake_write_and_verify(img_path, src_path, dst_path, mode):
                return {"ext4Path": dst_path, "mode": mode, "size": Path(src_path).stat().st_size}

            argv_auto = [
                "prepare-acceptance-variant.py",
                "--base",
                str(base_img),
                "--output",
                str(out_img),
                "--profile",
                "d3d11-triangle",
            ]
            out_auto = io.StringIO()
            with mock.patch.object(MOD, "find_debugfs", return_value="/sbin/debugfs"), \
                 mock.patch.object(MOD, "ext4_path_exists", return_value=False), \
                 mock.patch.object(MOD, "build_profile_pe", side_effect=_fake_build_profile_pe) as mock_build, \
                 mock.patch.object(MOD, "ensure_ext4_capacity"), \
                 mock.patch.object(MOD, "ensure_ext4_dir"), \
                 mock.patch.object(MOD, "run_debugfs_write"), \
                 mock.patch.object(MOD, "write_and_verify_file", side_effect=_fake_write_and_verify), \
                 mock.patch.object(sys, "argv", argv_auto), \
                 redirect_stdout(out_auto):
                MOD.main()

            mock_build.assert_called_once()
            auto_summary = json.loads(out_auto.getvalue())
            self.assertIsNotNone(auto_summary["builtProfileManifest"])
            self.assertTrue(
                any(
                    v["ext4Path"] == "/tmp/wineprefix/drive_c/windows/system32/d3d11_triangle.exe"
                    for v in auto_summary["verifiedFiles"]
                )
            )

            argv_injected = [
                "prepare-acceptance-variant.py",
                "--base",
                str(base_img),
                "--output",
                str(out_img),
                "--profile",
                "d3d11-triangle",
                "--inject-pe",
                str(injected_pe),
            ]
            out_injected = io.StringIO()
            with mock.patch.object(MOD, "find_debugfs", return_value="/sbin/debugfs"), \
                 mock.patch.object(MOD, "ext4_path_exists", return_value=False), \
                 mock.patch.object(MOD, "build_profile_pe", side_effect=_fake_build_profile_pe) as mock_build_inj, \
                 mock.patch.object(MOD, "ensure_ext4_capacity"), \
                 mock.patch.object(MOD, "ensure_ext4_dir"), \
                 mock.patch.object(MOD, "run_debugfs_write"), \
                 mock.patch.object(MOD, "write_and_verify_file", side_effect=_fake_write_and_verify), \
                 mock.patch.object(sys, "argv", argv_injected), \
                 redirect_stdout(out_injected):
                MOD.main()

            mock_build_inj.assert_not_called()
            inj_summary = json.loads(out_injected.getvalue())
            self.assertIsNone(inj_summary["builtProfileManifest"])


if __name__ == "__main__":
    unittest.main()
