import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "build-input-probe.py"


def run_builder(*args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        text=True,
        capture_output=True,
        env=env,
    )


class BuildInputProbeTests(unittest.TestCase):
    def test_rejects_invalid_cli_flags_and_ranges(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out_exe = str(pathlib.Path(tmp) / "input_probe.exe")
            bad_cases = [
                (["--output", "   ", "--dry-run"], "--output must be non-empty"),
                (["--output", out_exe, "--manifest-out", "   ", "--dry-run"], "--manifest-out must be non-empty"),
                (["--output", out_exe, "--hold-ms", "-1", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--hold-ms", "4294967296", "--dry-run"], "--hold-ms must be between 0 and 4294967295"),
                (["--output", out_exe, "--timeout-ms", "99", "--dry-run"], "--timeout-ms must be between 100 and 4294967295"),
                (["--output", out_exe, "--timeout-ms", "4294967296", "--dry-run"], "--timeout-ms must be between 100 and 4294967295"),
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
                "--output", str(tmp_path / "input_probe.exe"), "--manifest-out", str(tmp_path), "--dry-run"
            )
            self.assertNotEqual(res_dir_manifest.returncode, 0)
            self.assertIn("--manifest-out must not be a directory", res_dir_manifest.stderr)

            colliding = str(tmp_path / "same.exe")
            res_collision = run_builder("--output", colliding, "--manifest-out", colliding, "--dry-run")
            self.assertNotEqual(res_collision.returncode, 0)
            self.assertIn("--manifest-out must differ from --output", res_collision.stderr)

    def test_dry_run_manifests_for_self_post_and_external_modes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)

            self_exe = tmp_path / "self_post.exe"
            self_manifest = tmp_path / "self_post.json"
            res_self = run_builder(
                "--output", str(self_exe),
                "--manifest-out", str(self_manifest),
                "--hold-ms", "200",
                "--dry-run",
            )
            self.assertEqual(res_self.returncode, 0, msg=res_self.stderr)
            self.assertFalse(self_exe.exists())
            m_self = json.loads(self_manifest.read_text(encoding="utf-8"))
            self.assertEqual(m_self["format"], "PE32+")
            self.assertEqual(m_self["machine"], "AMD64")
            self.assertFalse(m_self["external"])
            self.assertEqual(m_self["timeoutMs"], 15000)
            self.assertEqual(m_self["holdMs"], 200)
            self.assertEqual(m_self["defines"]["INPUT_PROBE_SELF_POST"], 1)
            self.assertTrue(m_self["dryRun"])

            ext_exe = tmp_path / "external.exe"
            ext_manifest = tmp_path / "external.json"
            res_ext = run_builder(
                "--output", str(ext_exe),
                "--manifest-out", str(ext_manifest),
                "--external",
                "--dry-run",
            )
            self.assertEqual(res_ext.returncode, 0, msg=res_ext.stderr)
            self.assertFalse(ext_exe.exists())
            m_ext = json.loads(ext_manifest.read_text(encoding="utf-8"))
            self.assertTrue(m_ext["external"])
            self.assertEqual(m_ext["timeoutMs"], 45000)
            self.assertEqual(m_ext["defines"]["INPUT_PROBE_SELF_POST"], 0)
            self.assertEqual(m_ext["defines"]["INPUT_PROBE_TIMEOUT_MS"], 45000)

    def test_missing_tool_override_reports_clear_error(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            env = dict(os.environ)
            env["CLANG"] = str(pathlib.Path(tmp) / "nonexistent-clang")
            res = run_builder("--output", str(pathlib.Path(tmp) / "input_probe.exe"), env=env)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("clang not found or not executable", res.stderr)


if __name__ == "__main__":
    unittest.main()
