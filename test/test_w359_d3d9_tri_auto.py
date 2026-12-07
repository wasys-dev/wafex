import importlib.util
import io
import json
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
PREPARE_PATH = ROOT / "scripts" / "prepare-acceptance-variant.py"
D3D9_TRI_PATH = ROOT / "scripts" / "build-d3d9-triangle.py"


def _load_mod(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


MOD = _load_mod("prepare_acceptance_variant_w359", PREPARE_PATH)
D3D9_MOD = _load_mod("build_d3d9_triangle_w359", D3D9_TRI_PATH)


class D3D9TriangleAutoBuildTests(unittest.TestCase):
    def test_d3d9_triangle_dry_run_auto_builds_without_inject(self) -> None:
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
                "d3d9-triangle",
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
            self.assertEqual(summary["profile"], "d3d9-triangle")
            self.assertIsNotNone(summary["builtProfileManifest"])
            self.assertFalse(summary["builtProfileManifest"]["noDraw"])
            self.assertEqual(summary["builtProfileManifest"]["subsystem"], "cui")
            self.assertIn(
                "/tmp/wineprefix/drive_c/windows/system32/d3d9-triangle.exe",
                summary["plannedRemovals"],
            )
            self.assertIn(
                "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe",
                summary["plannedWrites"],
            )

    def test_d3d9_triangle_auto_builds_console_and_gui_and_skips_when_injected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            base_img = td_path / "base.ext4"
            out_img = td_path / "out.ext4"
            injected_pe = td_path / "custom.exe"
            base_img.write_bytes(b"\x00" * 4096)
            injected_pe.write_bytes(b"MZ" + b"\x00" * 128)

            def _fake_build_profile_pe(profile, out_dir, no_draw=False, dry_run=False, extra_args=None):
                pe_path = Path(out_dir) / "d3d9_triangle.exe"
                pe_path.write_bytes(b"MZ" + b"\x00" * 128)
                return pe_path, {"profile": profile, "noDraw": no_draw, "dryRun": dry_run, "extraArgs": extra_args}

            def _fake_write_and_verify(img_path, src_path, dst_path, mode):
                return {"ext4Path": dst_path, "mode": mode, "size": Path(src_path).stat().st_size}

            for extra_cli, expected_sub in (([], None), (["--app-subsystem", "windows"], "windows")):
                argv_auto = [
                    "prepare-acceptance-variant.py",
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--profile",
                    "d3d9-triangle",
                    *extra_cli,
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
                extra_args = mock_build.call_args.kwargs.get("extra_args")
                if expected_sub is None:
                    self.assertIsNone(extra_args)
                else:
                    self.assertIn("--subsystem", extra_args)
                    self.assertIn(expected_sub, extra_args)
                auto_summary = json.loads(out_auto.getvalue())
                self.assertIsNotNone(auto_summary["builtProfileManifest"])
                self.assertTrue(
                    any(
                        v["ext4Path"] == "/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe"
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
                "d3d9-triangle",
                "--inject",
                f"{injected_pe}:/tmp/wineprefix/drive_c/windows/system32/d3d9_triangle.exe",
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

    def test_build_d3d9_triangle_atomic_write_and_pe_validation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            exe_out = td_path / "d3d9_triangle.exe"
            manifest_out = td_path / "d3d9_triangle.json"

            res = subprocess.run(
                [
                    sys.executable,
                    str(D3D9_TRI_PATH),
                    "--output",
                    str(exe_out),
                    "--subsystem",
                    "gui",
                    "--manifest-out",
                    str(manifest_out),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            pe_bytes = exe_out.read_bytes()
            D3D9_MOD.verify_pe64_header(pe_bytes, expected_subsystem=2)
            with self.assertRaises(RuntimeError):
                D3D9_MOD.verify_pe64_header(pe_bytes, expected_subsystem=3)
            with self.assertRaises(RuntimeError):
                D3D9_MOD.verify_pe64_header(b"NOT_A_PE")
            manifest = json.loads(manifest_out.read_text(encoding="utf-8"))
            self.assertEqual(manifest["subsystem"], "gui")
            self.assertEqual(manifest["sizeBytes"], len(pe_bytes))
            self.assertEqual([p.name for p in td_path.iterdir() if p.name.startswith(".")], [])


if __name__ == "__main__":
    unittest.main()
