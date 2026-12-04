import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
D3D9_SCRIPT = REPO_ROOT / "scripts" / "build-d3d9-triangle.py"
D3D11_SCRIPT = REPO_ROOT / "scripts" / "build-d3d11-triangle.py"


def run_builder(script: pathlib.Path, *args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(script), *args],
        text=True,
        capture_output=True,
        env=env,
    )


class BuildTrianglesTests(unittest.TestCase):
    def test_rejects_invalid_cli_flags_and_ranges(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_exe = str(pathlib.Path(tmp) / "tri.exe")
            bad_cases = [
                (["--output", "   ", "--dry-run"], "--output must be non-empty"),
                (["--output", out_exe, "--manifest-out", "   ", "--dry-run"], "--manifest-out must be non-empty"),
                (["--output", out_exe, "--hold-ms", "-1", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--hold-ms", "4294967296", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
            ]
            for script in (D3D9_SCRIPT, D3D11_SCRIPT):
                for cli_args, expected_err in bad_cases:
                    res = run_builder(script, *cli_args)
                    self.assertNotEqual(res.returncode, 0, msg=f"{script.name} expected failure for {cli_args}")
                    self.assertIn(expected_err, res.stderr, msg=f"{script.name} stderr mismatch for {cli_args}")

    def test_rejects_directory_output_and_manifest_collision_even_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            for script in (D3D9_SCRIPT, D3D11_SCRIPT):
                res_dir_out = run_builder(script, "--output", str(tmp_path), "--dry-run")
                self.assertNotEqual(res_dir_out.returncode, 0)
                self.assertIn("--output must not be a directory", res_dir_out.stderr)

                res_dir_manifest = run_builder(
                    script, "--output", str(tmp_path / "tri.exe"), "--manifest-out", str(tmp_path), "--dry-run"
                )
                self.assertNotEqual(res_dir_manifest.returncode, 0)
                self.assertIn("--manifest-out must not be a directory", res_dir_manifest.stderr)

                colliding = str(tmp_path / "same.exe")
                res_collision = run_builder(script, "--output", colliding, "--manifest-out", colliding, "--dry-run")
                self.assertNotEqual(res_collision.returncode, 0)
                self.assertIn("--manifest-out must differ from --output", res_collision.stderr)

    def test_dry_run_manifests_for_d3d9_and_d3d11_triangles(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)

            d3d9_exe = tmp_path / "d3d9_tri.exe"
            d3d9_manifest = tmp_path / "d3d9_tri.json"
            res9 = run_builder(
                D3D9_SCRIPT,
                "--output", str(d3d9_exe),
                "--manifest-out", str(d3d9_manifest),
                "--subsystem", "gui",
                "--no-draw",
                "--hold-ms", "125",
                "--dry-run",
            )
            self.assertEqual(res9.returncode, 0, msg=res9.stderr)
            self.assertFalse(d3d9_exe.exists())
            m9 = json.loads(d3d9_manifest.read_text(encoding="utf-8"))
            self.assertEqual(m9["format"], "PE32+")
            self.assertEqual(m9["machine"], "AMD64")
            self.assertEqual(m9["subsystem"], "gui")
            self.assertTrue(m9["dryRun"])
            self.assertTrue(m9["noDraw"])
            self.assertEqual(m9["holdMs"], 125)
            self.assertGreater(m9["sizeBytes"], 0)
            self.assertEqual(len(m9["sha256"]), 64)

            d3d11_exe = tmp_path / "d3d11_tri.exe"
            d3d11_manifest = tmp_path / "d3d11_tri.json"
            res11 = run_builder(
                D3D11_SCRIPT,
                "--output", str(d3d11_exe),
                "--manifest-out", str(d3d11_manifest),
                "--no-draw",
                "--hold-ms", "250",
                "--dry-run",
            )
            self.assertEqual(res11.returncode, 0, msg=res11.stderr)
            self.assertFalse(d3d11_exe.exists())
            m11 = json.loads(d3d11_manifest.read_text(encoding="utf-8"))
            self.assertEqual(m11["format"], "PE32+")
            self.assertEqual(m11["machine"], "AMD64")
            self.assertTrue(m11["dryRun"])
            self.assertTrue(m11["noDraw"])
            self.assertEqual(m11["holdMs"], 250)
            self.assertEqual(m11["defines"]["D3D11_NO_DRAW"], 1)
            self.assertEqual(m11["defines"]["D3D11_HOLD_MS"], 250)
            self.assertEqual(m11["sizeBytes"], 0)
            self.assertIsNone(m11["sha256"])

    def test_d3d11_missing_tool_override_reports_clear_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ)
            env["CLANG"] = str(pathlib.Path(tmp) / "nonexistent-clang")
            res = run_builder(D3D11_SCRIPT, "--output", str(pathlib.Path(tmp) / "tri.exe"), env=env)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("clang not found or not executable", res.stderr)


if __name__ == "__main__":
    unittest.main()
