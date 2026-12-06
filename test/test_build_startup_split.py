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

    def test_user32_mode_cli_flag_and_pe_imports(self) -> None:
        import shutil
        import struct

        def read_pe_imports(pe_bytes: bytes) -> list[str]:
            pe_off = struct.unpack_from("<I", pe_bytes, 0x3C)[0]
            self.assertEqual(pe_bytes[pe_off : pe_off + 4], b"PE\x00\x00")
            num_sections = struct.unpack_from("<H", pe_bytes, pe_off + 6)[0]
            opt_size = struct.unpack_from("<H", pe_bytes, pe_off + 20)[0]
            opt_off = pe_off + 24
            magic = struct.unpack_from("<H", pe_bytes, opt_off)[0]
            self.assertEqual(magic, 0x20B)
            imp_rva, imp_size = struct.unpack_from("<II", pe_bytes, opt_off + 120)
            if imp_rva == 0 or imp_size == 0:
                return []
            sec_off = opt_off + opt_size
            sections = []
            for i in range(num_sections):
                s = sec_off + i * 40
                vsize, vrva, rsize, rptr = struct.unpack_from("<IIII", pe_bytes, s + 8)
                sections.append((vrva, max(vsize, rsize), rptr))

            def rva_to_off(rva: int) -> int:
                for vrva, span, rptr in sections:
                    if vrva <= rva < vrva + span:
                        return rptr + (rva - vrva)
                raise AssertionError(f"RVA 0x{rva:x} not mapped")

            dlls: list[str] = []
            desc_off = rva_to_off(imp_rva)
            while True:
                oft, _ts, _fc, name_rva, _ft = struct.unpack_from("<IIIII", pe_bytes, desc_off)
                if oft == 0 and name_rva == 0:
                    break
                name_off = rva_to_off(name_rva)
                end = pe_bytes.index(b"\x00", name_off)
                dlls.append(pe_bytes[name_off:end].decode("ascii").lower())
                desc_off += 20
            return dlls

        with tempfile.TemporaryDirectory() as tmp:
            res_dry = run_builder("--output-dir", tmp, "--user32-mode", "loadlibrary", "--dry-run")
            self.assertEqual(res_dry.returncode, 0, msg=res_dry.stderr)
            manifest = json.loads(res_dry.stdout)
            self.assertEqual(manifest["user32Mode"], "loadlibrary")
            self.assertEqual(manifest["executables"]["pe_win"]["user32Mode"], "loadlibrary")
            self.assertEqual(
                manifest["executables"]["pe_win"]["markers"],
                ["SPLIT_WIN_ENTRY", "SPLIT_WIN_USER32_LOADED_OK", "SPLIT_WIN_CREATEWIN_OK", "SPLIT_WIN_FIRST_MSG_OK"],
            )

            res_bad = run_builder("--output-dir", tmp, "--user32-mode", "badmode", "--dry-run")
            self.assertNotEqual(res_bad.returncode, 0)
            self.assertIn("invalid choice", res_bad.stderr)

            clang = shutil.which("clang") or ("/usr/bin/clang" if pathlib.Path("/usr/bin/clang").is_file() else None)
            lld_link = shutil.which("lld-link") or ("/usr/bin/lld-link" if pathlib.Path("/usr/bin/lld-link").is_file() else None)
            dlltool = shutil.which("llvm-dlltool") or shutil.which("llvm-dlltool-18") or shutil.which("llvm-dlltool-22")
            if clang and lld_link and dlltool:
                static_dir = pathlib.Path(tmp) / "static"
                load_dir = pathlib.Path(tmp) / "load"
                res_s = run_builder("--output-dir", str(static_dir), "--user32-mode", "static")
                self.assertEqual(res_s.returncode, 0, msg=res_s.stderr)
                static_dlls = read_pe_imports((static_dir / "pe_win.exe").read_bytes())
                self.assertIn("kernel32.dll", static_dlls)
                self.assertIn("user32.dll", static_dlls)

                res_l = run_builder("--output-dir", str(load_dir), "--user32-mode", "loadlibrary")
                self.assertEqual(res_l.returncode, 0, msg=res_l.stderr)
                load_dlls = read_pe_imports((load_dir / "pe_win.exe").read_bytes())
                self.assertEqual(load_dlls, ["kernel32.dll"])

    def test_win_pe_contains_stage_markers_tickcount_and_clean_teardown(self) -> None:
        import shutil

        fixture_text = (REPO_ROOT / "test" / "fixtures" / "startup-split-win-win64.c").read_text(encoding="utf-8")
        for token in (
            "SPLIT_WIN_STAGE=",
            '"load_user32"',
            '"register_class"',
            '"create_window"',
            '"first_msg"',
            '"before_exit"',
            "GetTickCount64",
            "DestroyWindow",
            "PostQuitMessage",
        ):
            self.assertIn(token, fixture_text)

        clang = shutil.which("clang") or ("/usr/bin/clang" if pathlib.Path("/usr/bin/clang").is_file() else None)
        lld_link = shutil.which("lld-link") or ("/usr/bin/lld-link" if pathlib.Path("/usr/bin/lld-link").is_file() else None)
        dlltool = shutil.which("llvm-dlltool") or shutil.which("llvm-dlltool-18") or shutil.which("llvm-dlltool-22")
        if clang and lld_link and dlltool:
            with tempfile.TemporaryDirectory() as tmp:
                for mode in ("static", "loadlibrary"):
                    out_dir = pathlib.Path(tmp) / mode
                    res = run_builder("--output-dir", str(out_dir), "--user32-mode", mode)
                    self.assertEqual(res.returncode, 0, msg=res.stderr)
                    pe_bytes = (out_dir / "pe_win.exe").read_bytes()
                    for needle in (
                        b"SPLIT_WIN_STAGE=",
                        b"load_user32",
                        b"register_class",
                        b"create_window",
                        b"first_msg",
                        b"before_exit",
                        b"GetTickCount64",
                        b"DestroyWindow",
                        b"PostQuitMessage",
                    ):
                        self.assertIn(needle, pe_bytes, msg=f"missing {needle!r} in {mode} pe_win.exe")


if __name__ == "__main__":
    unittest.main()
