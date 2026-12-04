import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_PATH = Path(__file__).resolve().parent.parent / "scripts" / "build-d3d11-scene.py"
SPEC = importlib.util.spec_from_file_location("build_d3d11_scene", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


class BuildD3d11SceneTests(unittest.TestCase):
    def test_rejects_mutually_exclusive_bcn_bc3_and_invalid_ranges(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            out_exe = td_p / "scene.exe"
            for extra in (
                ["--bcn", "--bc3"],
                ["--size", "32"],
                ["--size", "8192"],
                ["--hold-ms", "-1"],
                ["--interactive-wait-ms", "-1"],
            ):
                res = subprocess.run(
                    [sys.executable, str(SCRIPT_PATH), "--output", str(out_exe), "--dry-run", *extra],
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(res.returncode, 0, extra)

    def test_rejects_directory_output_and_manifest_collision_even_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            res_dir = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), "--output", str(td_p), "--dry-run"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_dir.returncode, 0)

            out_exe = td_p / "scene.exe"
            res_col = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--output",
                    str(out_exe),
                    "--manifest-out",
                    str(out_exe),
                    "--dry-run",
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_col.returncode, 0)

    def test_dry_run_manifests_for_no_draw_bc3_bcn_dynamic_vb_and_interactive(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            m_bc3 = td_p / "m-bc3.json"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--output",
                    str(td_p / "scene-bc3.exe"),
                    "--no-draw",
                    "--bc3",
                    "--dynamic-vb",
                    "--interactive",
                    "--interactive-wait-ms",
                    "12345",
                    "--dry-run",
                    "--manifest-out",
                    str(m_bc3),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            d_bc3 = json.loads(m_bc3.read_text(encoding="utf-8"))
            self.assertTrue(d_bc3["dryRun"])
            self.assertTrue(d_bc3["noDraw"])
            self.assertTrue(d_bc3["useBc3"])
            self.assertFalse(d_bc3["useBcn"])
            self.assertTrue(d_bc3["dynamicVb"])
            self.assertTrue(d_bc3["interactive"])
            self.assertEqual(d_bc3["interactiveWaitMs"], 12345)
            self.assertEqual(d_bc3["textureFormat"], "DXGI_FORMAT_BC3_UNORM")
            self.assertIn("interactive", d_bc3["features"])

            m_bcn = td_p / "m-bcn.json"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--output",
                    str(td_p / "scene-bcn.exe"),
                    "--bcn",
                    "--dry-run",
                    "--manifest-out",
                    str(m_bcn),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            d_bcn = json.loads(m_bcn.read_text(encoding="utf-8"))
            self.assertTrue(d_bcn["useBcn"])
            self.assertEqual(d_bcn["textureFormat"], "DXGI_FORMAT_BC1_UNORM")

    def test_whitespace_paths_upper_bounds_missing_tool_and_verify_pe64(self) -> None:
        def make_pe64(machine: int, opt_magic: int, subsystem: int | None = None) -> bytearray:
            buf = bytearray(0xA0 if subsystem is not None else 0x80)
            buf[0:2] = b"MZ"
            buf[0x3C:0x40] = (0x40).to_bytes(4, "little")
            buf[0x40:0x44] = b"PE\x00\x00"
            buf[0x44:0x46] = machine.to_bytes(2, "little")
            buf[0x58:0x5A] = opt_magic.to_bytes(2, "little")
            if subsystem is not None:
                buf[0x9C:0x9E] = subsystem.to_bytes(2, "little")
            return buf

        MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B)))
        MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B, subsystem=3)), expected_subsystem=3)
        MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B, subsystem=2)), expected_subsystem=2)
        with self.assertRaises(RuntimeError):
            MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B, subsystem=3)), expected_subsystem=2)
        with self.assertRaises(RuntimeError):
            MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B)), expected_subsystem=3)
        with self.assertRaisesRegex(RuntimeError, "missing MZ"):
            MOD.verify_pe64_header(b"BAD")
        with self.assertRaisesRegex(RuntimeError, "Expected PE32\\+ AMD64 machine 0x8664"):
            MOD.verify_pe64_header(bytes(make_pe64(0x014C, 0x020B)))
        with self.assertRaisesRegex(RuntimeError, "Expected PE32\\+ optional magic 0x020b"):
            MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x010B)))

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            out_exe = td_p / "scene.exe"
            for cli_args, expected_err in (
                (["--output", "   ", "--dry-run"], "--output must be non-empty"),
                (["--output", str(out_exe), "--manifest-out", "   ", "--dry-run"], "--manifest-out must be non-empty"),
                (["--output", str(out_exe), "--hold-ms", "4294967296", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", str(out_exe), "--interactive-wait-ms", "4294967296", "--dry-run"], "--interactive-wait-ms must be between 0 and 4294967295"),
                (["--output", str(out_exe), "--subsystem", "invalid", "--dry-run"], "invalid choice: 'invalid'"),
            ):
                res = subprocess.run(
                    [sys.executable, str(SCRIPT_PATH), *cli_args],
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(res.returncode, 0)
                self.assertIn(expected_err, res.stderr)

            win_manifest = td_p / "win-manifest.json"
            res_win = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), "--output", str(out_exe), "--subsystem", "windows", "--dry-run", "--manifest-out", str(win_manifest)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_win.returncode, 0, res_win.stderr)
            self.assertEqual(json.loads(win_manifest.read_text(encoding="utf-8"))["subsystem"], "WINDOWS_GUI")

            env = dict(os.environ)
            env["CLANG"] = str(td_p / "nonexistent-clang")
            res_tool = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), "--output", str(out_exe)],
                capture_output=True,
                text=True,
                env=env,
            )
            self.assertNotEqual(res_tool.returncode, 0)
            self.assertIn("clang not found or not executable", res_tool.stderr)


if __name__ == "__main__":
    unittest.main()
