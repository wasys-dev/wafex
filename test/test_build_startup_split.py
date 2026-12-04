import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "build-startup-split-probe.py"


def run_builder(*args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        text=True,
        capture_output=True,
        env=env,
    )


class BuildStartupSplitTests(unittest.TestCase):
    def test_rejects_invalid_cli_flags_and_whitespace_paths(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            file_path = tmp_path / "not_a_dir.txt"
            file_path.write_text("x", encoding="utf-8")

            bad_cases = [
                (["--dry-run"], "Specify --output-dir or both --noop-output and --win-output"),
                (["--output-dir", "   ", "--dry-run"], "--output-dir must be non-empty"),
                (["--noop-output", "   ", "--win-output", str(tmp_path / "w.exe"), "--dry-run"], "--noop-output must be non-empty"),
                (["--noop-output", str(tmp_path / "n.exe"), "--win-output", "   ", "--dry-run"], "--win-output must be non-empty"),
                (["--output-dir", str(tmp_path), "--manifest-out", "   ", "--dry-run"], "--manifest-out must be non-empty"),
                (["--output-dir", str(file_path), "--dry-run"], "--output-dir must be a directory"),
                (["--noop-output", str(tmp_path / "same.exe"), "--win-output", str(tmp_path / "same.exe"), "--dry-run"], "--noop-output and --win-output must differ"),
            ]
            for cli_args, expected_err in bad_cases:
                res = run_builder(*cli_args)
                self.assertNotEqual(res.returncode, 0, msg=f"expected failure for {cli_args}")
                self.assertIn(expected_err, res.stderr, msg=f"stderr mismatch for {cli_args}")

    def test_rejects_directory_output_and_manifest_collision_even_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            res_dir_noop = run_builder(
                "--noop-output", str(tmp_path),
                "--win-output", str(tmp_path / "pe_win.exe"),
                "--dry-run",
            )
            self.assertNotEqual(res_dir_noop.returncode, 0)
            self.assertIn("--noop-output must not be a directory", res_dir_noop.stderr)

            res_dir_manifest = run_builder(
                "--output-dir", str(tmp_path),
                "--manifest-out", str(tmp_path),
                "--dry-run",
            )
            self.assertNotEqual(res_dir_manifest.returncode, 0)
            self.assertIn("--manifest-out must not be a directory", res_dir_manifest.stderr)

            colliding = str(tmp_path / "pe_noop.exe")
            res_collision = run_builder(
                "--output-dir", str(tmp_path),
                "--manifest-out", colliding,
                "--dry-run",
            )
            self.assertNotEqual(res_collision.returncode, 0)
            self.assertIn("--manifest-out must differ from outputs", res_collision.stderr)

    def test_dry_run_manifest_output(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            manifest_path = tmp_path / "startup_split.json"
            res = run_builder(
                "--output-dir", str(tmp_path),
                "--manifest-out", str(manifest_path),
                "--dry-run",
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            self.assertFalse((tmp_path / "pe_noop.exe").exists())
            self.assertFalse((tmp_path / "pe_win.exe").exists())
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            stdout_manifest = json.loads(res.stdout)
            self.assertEqual(manifest, stdout_manifest)
            self.assertEqual(manifest["format"], "PE32+")
            self.assertEqual(manifest["machine"], "AMD64")
            self.assertTrue(manifest["dryRun"])
            self.assertIsNone(manifest["executables"]["pe_noop"]["sizeBytes"])
            self.assertIsNone(manifest["executables"]["pe_win"]["sizeBytes"])

    def test_missing_tool_override_reports_clear_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ)
            env["CLANG"] = str(pathlib.Path(tmp) / "nonexistent-clang")
            res = run_builder("--output-dir", tmp, env=env)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("clang not found or not executable", res.stderr)

    def test_dxvk_guest_runner_startup_split_markers_and_timeout_cleanup(self) -> None:
        runner_c = (REPO_ROOT / "scripts" / "dxvk-guest-runner.c").read_text(encoding="utf-8")
        for token in (
            '"startup-split"',
            "pe_noop.exe",
            "pe_win.exe",
            "SPLIT_NOOP_LAUNCH",
            "SPLIT_NOOP_EXIT",
            "SPLIT_WIN_LAUNCH",
            "SPLIT_WIN_EXIT",
            "STARTUP_SPLIT_OK=1",
            "STARTUP_SPLIT_OK=0",
            "kill(sp_pid, SIGKILL)",
        ):
            self.assertIn(token, runner_c)

    def test_win_subsystem_cli_flag_and_validation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            res_gui = run_builder("--output-dir", tmp, "--win-subsystem", "windows", "--dry-run")
            self.assertEqual(res_gui.returncode, 0, msg=res_gui.stderr)
            manifest = json.loads(res_gui.stdout)
            self.assertEqual(manifest["winSubsystem"], "windows")
            self.assertEqual(manifest["subsystem"], "WINDOWS_GUI")
            self.assertEqual(manifest["executables"]["pe_noop"]["subsystem"], "WINDOWS_CUI")
            self.assertEqual(manifest["executables"]["pe_win"]["subsystem"], "WINDOWS_GUI")

            res_bad = run_builder("--output-dir", tmp, "--win-subsystem", "invalid", "--dry-run")
            self.assertNotEqual(res_bad.returncode, 0)
            self.assertIn("invalid choice", res_bad.stderr)


if __name__ == "__main__":
    unittest.main()
