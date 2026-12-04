import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
D3D9_SCRIPT = REPO_ROOT / "scripts" / "build-d3d9-cube.py"
D3D11_SCRIPT = REPO_ROOT / "scripts" / "build-d3d11-cube.py"


def run_builder(script: pathlib.Path, *args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(script), *args],
        text=True,
        capture_output=True,
        env=env,
    )


class BuildCubesTests(unittest.TestCase):
    def test_rejects_invalid_cli_flags_and_ranges(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_exe = str(pathlib.Path(tmp) / "cube.exe")
            common_bad = [
                (["--output", "   ", "--dry-run"], "--output must be non-empty"),
                (["--output", out_exe, "--manifest-out", "   ", "--dry-run"], "--manifest-out must be non-empty"),
                (["--output", out_exe, "--hold-ms", "-1", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--hold-ms", "4294967296", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--size", "63", "--dry-run"], "--size must be in [64, 4096]"),
                (["--output", out_exe, "--size", "4097", "--dry-run"], "--size must be in [64, 4096]"),
            ]
            for script in (D3D9_SCRIPT, D3D11_SCRIPT):
                for cli_args, expected_err in common_bad:
                    res = run_builder(script, *cli_args)
                    self.assertNotEqual(res.returncode, 0, msg=f"{script.name} expected failure for {cli_args}")
                    self.assertIn(expected_err, res.stderr, msg=f"{script.name} stderr mismatch for {cli_args}")

            res_bcn_bc3 = run_builder(D3D11_SCRIPT, "--output", out_exe, "--bcn", "--bc3", "--dry-run")
            self.assertNotEqual(res_bcn_bc3.returncode, 0)
            self.assertIn("--bcn and --bc3 are mutually exclusive", res_bcn_bc3.stderr)

    def test_rejects_directory_output_and_manifest_collision_even_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            for script in (D3D9_SCRIPT, D3D11_SCRIPT):
                res_dir_out = run_builder(script, "--output", str(tmp_path), "--dry-run")
                self.assertNotEqual(res_dir_out.returncode, 0)
                self.assertIn("--output must not be a directory", res_dir_out.stderr)

                res_dir_manifest = run_builder(
                    script, "--output", str(tmp_path / "cube.exe"), "--manifest-out", str(tmp_path), "--dry-run"
                )
                self.assertNotEqual(res_dir_manifest.returncode, 0)
                self.assertIn("--manifest-out must not be a directory", res_dir_manifest.stderr)

                colliding = str(tmp_path / "same.exe")
                res_collision = run_builder(script, "--output", colliding, "--manifest-out", colliding, "--dry-run")
                self.assertNotEqual(res_collision.returncode, 0)
                self.assertIn("--manifest-out must differ from --output", res_collision.stderr)

    def test_dry_run_manifests_for_d3d9_and_d3d11_cubes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)

            d3d9_exe = tmp_path / "d3d9.exe"
            d3d9_manifest = tmp_path / "d3d9.json"
            res9 = run_builder(
                D3D9_SCRIPT,
                "--output", str(d3d9_exe),
                "--manifest-out", str(d3d9_manifest),
                "--no-draw",
                "--dynamic-vb",
                "--hold-ms", "150",
                "--size", "512",
                "--dry-run",
            )
            self.assertEqual(res9.returncode, 0, msg=res9.stderr)
            self.assertFalse(d3d9_exe.exists())
            m9 = json.loads(d3d9_manifest.read_text(encoding="utf-8"))
            self.assertEqual(m9["format"], "PE32+")
            self.assertEqual(m9["machine"], "AMD64")
            self.assertTrue(m9["dryRun"])
            self.assertTrue(m9["noDraw"])
            self.assertTrue(m9["dynamicVb"])
            self.assertEqual(m9["holdMs"], 150)
            self.assertEqual(m9["windowSize"], [512, 512])
            self.assertEqual(m9["defines"]["D3D9_NO_DRAW"], 1)
            self.assertEqual(m9["defines"]["D3D9_DYNAMIC_VB"], 1)

            for idx, (flag, expected_fmt) in enumerate([
                ([], "DXGI_FORMAT_R8G8B8A8_UNORM"),
                (["--bcn"], "DXGI_FORMAT_BC1_UNORM"),
                (["--bc3"], "DXGI_FORMAT_BC3_UNORM"),
            ]):
                d3d11_exe = tmp_path / f"d3d11_{idx}.exe"
                d3d11_manifest = tmp_path / f"d3d11_{idx}.json"
                res11 = run_builder(
                    D3D11_SCRIPT,
                    "--output", str(d3d11_exe),
                    "--manifest-out", str(d3d11_manifest),
                    "--no-draw",
                    "--dynamic-vb",
                    "--dry-run",
                    *flag,
                )
                self.assertEqual(res11.returncode, 0, msg=res11.stderr)
                self.assertFalse(d3d11_exe.exists())
                m11 = json.loads(d3d11_manifest.read_text(encoding="utf-8"))
                self.assertEqual(m11["textureFormat"], expected_fmt)
                self.assertTrue(m11["noDraw"])
                self.assertTrue(m11["dynamicVb"])
                self.assertEqual(m11["defines"]["D3D11_NO_DRAW"], 1)
                self.assertEqual(m11["defines"]["D3D11_DYNAMIC_VB"], 1)

    def test_missing_tool_override_reports_clear_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ)
            env["CLANG"] = str(pathlib.Path(tmp) / "nonexistent-clang")
            for script in (D3D9_SCRIPT, D3D11_SCRIPT):
                res = run_builder(script, "--output", str(pathlib.Path(tmp) / "cube.exe"), env=env)
                self.assertNotEqual(res.returncode, 0)
                self.assertIn("clang not found or not executable", res.stderr)


if __name__ == "__main__":
    unittest.main()
