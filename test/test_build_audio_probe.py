import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "build-audio-probe.py"
SPEC = importlib.util.spec_from_file_location("build_audio_probe", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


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

    def test_verify_pe64_header_and_hold_ms_max_boundary(self) -> None:
        def make_pe64(machine: int, opt_magic: int) -> bytearray:
            buf = bytearray(0x80)
            buf[0:2] = b"MZ"
            buf[0x3C:0x40] = (0x40).to_bytes(4, "little")
            buf[0x40:0x44] = b"PE\x00\x00"
            buf[0x44:0x46] = machine.to_bytes(2, "little")
            buf[0x58:0x5A] = opt_magic.to_bytes(2, "little")
            return buf

        MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x020B)))
        with self.assertRaisesRegex(RuntimeError, "missing MZ"):
            MOD.verify_pe64_header(b"BAD")
        with self.assertRaisesRegex(RuntimeError, "invalid e_lfanew"):
            bad_off = make_pe64(0x8664, 0x020B)
            bad_off[0x3C:0x40] = (0x10).to_bytes(4, "little")
            MOD.verify_pe64_header(bytes(bad_off))
        with self.assertRaisesRegex(RuntimeError, "Expected PE32\\+ AMD64 machine 0x8664"):
            MOD.verify_pe64_header(bytes(make_pe64(0x014C, 0x020B)))
        with self.assertRaisesRegex(RuntimeError, "Expected PE32\\+ optional magic 0x020b"):
            MOD.verify_pe64_header(bytes(make_pe64(0x8664, 0x010B)))

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            manifest_path = tmp_path / "max_hold.json"
            res = run_builder(
                "--output", str(tmp_path / "audio_probe.exe"),
                "--manifest-out", str(manifest_path),
                "--hold-ms", "4294967295",
                "--dry-run",
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            self.assertEqual(manifest["holdMs"], 4294967295)
            self.assertEqual(manifest["defines"]["AUDIO_PROBE_HOLD_MS"], 4294967295)

    def test_subsystem_windows_and_expected_subsystem_validation(self) -> None:
        buf = bytearray(0xA0)
        buf[0:2] = b"MZ"
        buf[0x3C:0x40] = (0x40).to_bytes(4, "little")
        buf[0x40:0x44] = b"PE\x00\x00"
        buf[0x44:0x46] = (0x8664).to_bytes(2, "little")
        buf[0x58:0x5A] = (0x020B).to_bytes(2, "little")
        buf[0x9C:0x9E] = (2).to_bytes(2, "little")
        MOD.verify_pe64_header(bytes(buf), expected_subsystem=2)
        with self.assertRaisesRegex(RuntimeError, "Expected PE32\\+ subsystem 3, got 2"):
            MOD.verify_pe64_header(bytes(buf), expected_subsystem=3)
        with self.assertRaisesRegex(RuntimeError, "invalid e_lfanew"):
            MOD.verify_pe64_header(bytes(buf[:0x80]), expected_subsystem=2)

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            mf_path = tmp_path / "gui.json"
            res = run_builder(
                "--output", str(tmp_path / "audio_probe_gui.exe"),
                "--subsystem", "windows",
                "--manifest-out", str(mf_path),
                "--dry-run",
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            manifest = json.loads(mf_path.read_text(encoding="utf-8"))
            self.assertEqual(manifest["subsystem"], "WINDOWS_GUI")


if __name__ == "__main__":
    unittest.main()
