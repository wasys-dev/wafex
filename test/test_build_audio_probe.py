import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "build-audio-probe.py"


def run_builder(*args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        text=True,
        capture_output=True,
        env=env,
    )


class BuildAudioProbeTests(unittest.TestCase):
    def test_rejects_invalid_cli_flags_and_ranges(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_exe = str(pathlib.Path(tmp) / "audio_probe.exe")
            bad_cases = [
                (["--output", "   ", "--dry-run"], "--output must be non-empty"),
                (["--output", out_exe, "--manifest-out", "   ", "--dry-run"], "--manifest-out must be non-empty"),
                (["--output", out_exe, "--hold-ms", "-1", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--hold-ms", "4294967296", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
            ]
            for cli_args, expected_err in bad_cases:
                res = run_builder(*cli_args)
                self.assertNotEqual(res.returncode, 0, msg=f"expected failure for {cli_args}")
                self.assertIn(expected_err, res.stderr, msg=f"stderr mismatch for {cli_args}")

    def test_rejects_directory_output_and_manifest_collision_even_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            res_dir_out = run_builder("--output", str(tmp_path), "--dry-run")
            self.assertNotEqual(res_dir_out.returncode, 0)
            self.assertIn("--output must not be a directory", res_dir_out.stderr)

            res_dir_manifest = run_builder(
                "--output", str(tmp_path / "audio_probe.exe"), "--manifest-out", str(tmp_path), "--dry-run"
            )
            self.assertNotEqual(res_dir_manifest.returncode, 0)
            self.assertIn("--manifest-out must not be a directory", res_dir_manifest.stderr)

            colliding = str(tmp_path / "same.exe")
            res_collision = run_builder("--output", colliding, "--manifest-out", colliding, "--dry-run")
            self.assertNotEqual(res_collision.returncode, 0)
            self.assertIn("--manifest-out must differ from --output", res_collision.stderr)

    def test_dry_run_manifest_output(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            out_exe = tmp_path / "audio_probe.exe"
            manifest_path = tmp_path / "audio_probe.json"
            res = run_builder(
                "--output", str(out_exe),
                "--manifest-out", str(manifest_path),
                "--hold-ms", "250",
                "--dry-run",
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            self.assertFalse(out_exe.exists())
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            self.assertEqual(manifest["format"], "PE32+")
            self.assertEqual(manifest["machine"], "AMD64")
            self.assertEqual(manifest["sampleRate"], 44100)
            self.assertEqual(manifest["channels"], 1)
            self.assertEqual(manifest["bitsPerSample"], 16)
            self.assertEqual(manifest["holdMs"], 250)
            self.assertEqual(manifest["defines"]["AUDIO_PROBE_HOLD_MS"], 250)
            self.assertTrue(manifest["dryRun"])
            self.assertEqual(manifest["sizeBytes"], 0)
            self.assertIsNone(manifest["sha256"])

    def test_missing_tool_override_reports_clear_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ)
            env["CLANG"] = str(pathlib.Path(tmp) / "nonexistent-clang")
            res = run_builder("--output", str(pathlib.Path(tmp) / "audio_probe.exe"), env=env)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("clang not found or not executable", res.stderr)


if __name__ == "__main__":
    unittest.main()
