import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_PATH = Path(__file__).resolve().parent.parent / "scripts" / "prepare-acceptance-variant.py"
SPEC = importlib.util.spec_from_file_location("prepare_acceptance_variant", SCRIPT_PATH)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


def _create_base_ext4(tmp_dir: Path) -> Path:
    seed_dir = tmp_dir / "seed"
    (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
    (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
    (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
    base_img = tmp_dir / "base.ext4"
    subprocess.run(
        ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
        check=True,
        capture_output=True,
        text=True,
    )
    return base_img


class PrepareAcceptanceVariantTests(unittest.TestCase):
    def test_rejects_empty_or_multiline_app_winedebug(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "out.ext4"
            for bad_spec in ("", "   ", "warn+all\necho pwned"):
                res = subprocess.run(
                    [sys.executable, str(SCRIPT_PATH), "--base", str(base_img), "--output", str(out_img), "--app-winedebug", bad_spec],
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(res.returncode, 0)
                self.assertFalse(out_img.exists())

    def test_cleans_partial_output_image_on_injection_failure(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "partial.ext4"
            bad_pe = td_p / "bad.exe"
            bad_pe.write_bytes(b"NOT_MZ")
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--inject-pe",
                    f"{bad_pe}:/tmp/wineprefix/drive_c/windows/system32/bad.exe",
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertFalse(out_img.exists())

    def test_audio_probe_and_fast_boot_with_app_winedebug_dry_run_pre_check(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "audio.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--profile",
                    "audio-probe",
                    "--fast-boot",
                    "--app-winedebug",
                    "err+all,warn+seh",
                    "--pre-check",
                    "--dry-run",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"profile": "audio-probe"', res.stdout)
            self.assertIn('"appWinedebug": "err+all,warn+seh"', res.stdout)
            self.assertIn('"fastBoot": true', res.stdout)
            self.assertFalse(out_img.exists())

    def test_audio_probe_fast_boot_injects_fex_alsa_debug_into_wine_x11_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "audio-fast.ext4"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--profile",
                    "audio-probe",
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_res = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('export FEX_ALSA_DEBUG="${FEX_ALSA_DEBUG:-1}"', cat_res.stdout)

    def test_d3d9_cube_negative_no_draw_still_builds_when_other_injections_exist_and_d3d11_cube_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "out.ext4"
            extra_file = td_p / "extra.txt"
            extra_file.write_text("hi\n", encoding="utf-8")

            res_neg = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--profile", "d3d9-cube",
                    "--negative", "no-draw",
                    "--inject", f"{extra_file}:/tmp/extra.txt",
                    "--dry-run",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"negative": true', res_neg.stdout)
            self.assertIn('"noDraw": true', res_neg.stdout)
            self.assertIn("d3d9_cube.exe", res_neg.stdout)
            self.assertFalse(out_img.exists())

            res_d11 = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--profile", "d3d11-cube",
                    "--dry-run",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"profile": "d3d11-cube"', res_d11.stdout)
            self.assertIn("d3d11_cube.exe", res_d11.stdout)

            res_wow = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--profile", "wow64-probe",
                    "--wow64-mode", "d3d11-draw",
                    "--dry-run",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"wow64Mode": "d3d11-draw"', res_wow.stdout)
            self.assertIn("WOW64_D3D11_DRAW_OK", res_wow.stdout)

    def test_wow64_probe_console_end_to_end_staging_with_wow64_deb_and_pre_check(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "wow64-console.ext4"

            deb_root = td_p / "deb-root"
            (deb_root / "DEBIAN").mkdir(parents=True, exist_ok=True)
            (deb_root / "DEBIAN/control").write_text(
                "Package: libwine-test\nVersion: 1.0\nArchitecture: i386\nMaintainer: test <t@example.com>\nDescription: test\n",
                encoding="utf-8",
            )
            i386_win = deb_root / "usr/lib/i386-linux-gnu/wine/i386-windows"
            i386_win.mkdir(parents=True, exist_ok=True)
            for dll in ("ntdll.dll", "kernel32.dll", "wow64.dll"):
                (i386_win / dll).write_bytes(b"MZ" + b"\x00" * 64)
            deb_path = td_p / "libwine_test_i386.deb"
            subprocess.run(["dpkg-deb", "-b", str(deb_root), str(deb_path)], check=True, capture_output=True)

            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--profile", "wow64-probe",
                    "--include-wow64",
                    "--wow64-deb", str(deb_path),
                    "--wow64-mode", "console",
                    "--pre-check",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertEqual(summary["profile"], "wow64-probe")
            self.assertEqual(summary["wow64Mode"], "console")
            self.assertTrue(summary["includeWow64"])
            self.assertEqual(summary["wow64StagedCount"], 6)
            self.assertIsNotNone(summary["preCheck"])

            prof_cat = subprocess.run(
                ["debugfs", "-R", "cat /etc/dxvk-runner-profile", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(prof_cat.stdout, "wow64-probe\n")
            for ext4_p in (
                "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe",
                "/usr/lib/x86_64-linux-gnu/wine/i386-windows/ntdll.dll",
                "/tmp/wineprefix/drive_c/windows/syswow64/ntdll.dll",
                "/usr/lib/wine/i386-windows",
            ):
                stat_res = subprocess.run(
                    ["debugfs", "-R", f"stat {ext4_p}", str(out_img)],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                self.assertIn("Inode:", stat_res.stdout)

            empty_deb_root = td_p / "empty-deb-root"
            (empty_deb_root / "DEBIAN").mkdir(parents=True, exist_ok=True)
            (empty_deb_root / "DEBIAN/control").write_text(
                "Package: libwine-empty\nVersion: 1.0\nArchitecture: i386\nMaintainer: test <t@example.com>\nDescription: empty\n",
                encoding="utf-8",
            )
            empty_deb = td_p / "libwine_empty_i386.deb"
            subprocess.run(["dpkg-deb", "-b", str(empty_deb_root), str(empty_deb)], check=True, capture_output=True)
            res_empty = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(td_p / "fail.ext4"),
                    "--profile", "wow64-probe",
                    "--include-wow64",
                    "--wow64-deb", str(empty_deb),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_empty.returncode, 0)
            self.assertIn("No i386-windows PE files found", res_empty.stderr)

    def test_minimal_fonts_fast_boot_wayland_thunk_and_json_out_guards(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            font_dir = seed_dir / "usr/share/fonts/truetype/dejavu"
            font_dir.mkdir(parents=True, exist_ok=True)
            (font_dir / "DejaVuSans.ttf").write_bytes(b"\x00\x01\x00\x00" + b"\x00" * 64)
            (font_dir / "DejaVuSerif.ttf").write_bytes(b"\x00\x01\x00\x00" + b"\x00" * 64)
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            base_img = td_p / "base_fonts.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )

            out_img = td_p / "minfonts.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--fast-boot",
                    "--minimal-fonts",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertTrue(summary["fastBoot"])
            self.assertTrue(summary["minimalFonts"])
            removed_paths = {e["ext4Path"] for e in summary["removedFiles"]}
            self.assertIn("/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf", removed_paths)
            ls_res = subprocess.run(
                ["debugfs", "-R", "ls /usr/share/fonts/truetype/dejavu", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("DejaVuSans.ttf", ls_res.stdout)
            self.assertNotIn("DejaVuSerif.ttf", ls_res.stdout)

            bad_thunk = td_p / "bad_thunk.so"
            bad_thunk.write_bytes(b"NOT_ELF")
            bad_thunk_out = td_p / "bad_thunk.ext4"
            res_thunk = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(bad_thunk_out),
                    "--wayland-guest-thunk", str(bad_thunk),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_thunk.returncode, 0)
            self.assertFalse(bad_thunk_out.exists())

            colliding_out = td_p / "collide.ext4"
            res_json_dir = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(colliding_out),
                    "--fast-boot",
                    "--json-out", str(td_p),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_json_dir.returncode, 0)
            self.assertIn("--json-out points to a directory", res_json_dir.stderr)
            self.assertFalse(colliding_out.exists())

    def test_prune_wine_registry_fonts_text(self) -> None:
        import importlib.util

        spec = importlib.util.spec_from_file_location("prep_var", SCRIPT_PATH)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        sample_reg = "\n".join([
            "[Software\\\\Wine\\\\Fonts\\\\External Fonts] 1796350525",
            "#time=1dd839553263770",
            '"Arimo Bold (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\croscore\\\\Arimo-Bold.ttf"',
            '"Noto Sans (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\noto\\\\NotoSans-Regular.ttf"',
            '"TeX Gyre (OpenType)"="Z:\\\\usr\\\\share\\\\texmf\\\\fonts\\\\opentype\\\\public\\\\tex-gyre\\\\texgyrepagella-regular.otf"',
            '"DejaVu Sans (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\dejavu\\\\DejaVuSans.ttf"',
            '"DejaVu Serif (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\dejavu\\\\DejaVuSerif.ttf"',
            "",
            "[Software\\\\Microsoft\\\\Windows NT\\\\CurrentVersion\\\\Fonts] 1796350525",
            '"Courier"="coure.fon"',
            '"MS Sans Serif"="sserife.fon"',
            '"Arimo Bold (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\croscore\\\\Arimo-Bold.ttf"',
            '"DejaVu Sans (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\dejavu\\\\DejaVuSans.ttf"',
            '"DejaVu Sans Bold (TrueType)"="Z:\\\\usr\\\\share\\\\fonts\\\\truetype\\\\dejavu\\\\DejaVuSans-Bold.ttf"',
            "",
        ])

        pruned_default, count_default = mod.prune_wine_registry_fonts_text(sample_reg, minimal_fonts=False)
        self.assertEqual(count_default, 4)
        self.assertNotIn("Arimo-Bold.ttf", pruned_default)
        self.assertNotIn("NotoSans-Regular.ttf", pruned_default)
        self.assertNotIn("texgyrepagella", pruned_default)
        self.assertIn("coure.fon", pruned_default)
        self.assertIn("sserife.fon", pruned_default)
        self.assertIn("DejaVuSans.ttf", pruned_default)
        self.assertIn("DejaVuSerif.ttf", pruned_default)
        self.assertIn("DejaVuSans-Bold.ttf", pruned_default)

        pruned_min, count_min = mod.prune_wine_registry_fonts_text(sample_reg, minimal_fonts=True)
        self.assertEqual(count_min, 6)
        self.assertNotIn("DejaVuSerif.ttf", pruned_min)
        self.assertNotIn("DejaVuSans-Bold.ttf", pruned_min)
        self.assertIn("coure.fon", pruned_min)
        self.assertIn("sserife.fon", pruned_min)
        self.assertIn("DejaVuSans.ttf", pruned_min)

    def test_app_trace_spin_enables_fast_wine_x11_and_injects_env_var(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "trace-spin.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--app-trace-spin",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertTrue(summary["fastWineX11"])
            self.assertTrue(summary["appTraceSpin"])
            self.assertIn("/etc/fex-trace-spin", summary["plannedWrites"])
            cat_res = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('case "${1:-}" in *explorer.exe*) export FEX_WASM_TRACE_SPIN=0 ;; *) export FEX_WASM_TRACE_SPIN=1 ;; esac', cat_res.stdout)
            cat_spin = subprocess.run(
                ["debugfs", "-R", "cat /etc/fex-trace-spin", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(cat_spin.stdout, "1\n")

    def test_wow64_probe_d3d11_draw_include_wow64_fast_boot_stages_dxvk_x32_and_vulkan(self) -> None:
        import io
        import tarfile

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion] 1796350525\n"Test"="1"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            i386_dir = seed_dir / "usr/lib/x86_64-linux-gnu/wine/i386-windows"
            i386_dir.mkdir(parents=True, exist_ok=True)
            (i386_dir / "ntdll.dll").write_bytes(b"MZ" + b"\x00" * 62)

            base_img = td_p / "base_wow64.ext4"
            subprocess.run(
                [
                    "mke2fs",
                    "-t",
                    "ext4",
                    "-O",
                    "^metadata_csum",
                    "-E",
                    "root_owner=0:0",
                    "-d",
                    str(seed_dir),
                    "-m",
                    "0",
                    "-F",
                    str(base_img),
                    "16M",
                ],
                check=True,
                capture_output=True,
                text=True,
            )

            dxvk_tgz = td_p / "dxvk-test.tar.gz"
            dll_payloads = {
                "d3d11.dll": b"MZ_DXVK_X32_D3D11",
                "dxgi.dll": b"MZ_DXVK_X32_DXGI",
                "d3d9.dll": b"MZ_DXVK_X32_D3D9",
            }
            with tarfile.open(dxvk_tgz, "w:gz") as tf:
                for name, data in dll_payloads.items():
                    ti = tarfile.TarInfo(name=f"dxvk-2.4.1/x32/{name}")
                    ti.size = len(data)
                    tf.addfile(ti, io.BytesIO(data))

            out_img = td_p / "wow64-d3d11-draw.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--profile",
                    "wow64-probe",
                    "--wow64-mode",
                    "d3d11-draw",
                    "--include-wow64",
                    "--fast-boot",
                    "--dxvk-tarball",
                    str(dxvk_tgz),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertEqual(summary["profile"], "wow64-probe")
            self.assertEqual(summary["wow64Mode"], "d3d11-draw")
            self.assertTrue(summary["includeWow64"])
            self.assertTrue(summary["fastBoot"])
            for dll_name in dll_payloads:
                self.assertIn(dll_name, summary["dxvkX32Staged"])
                cat_dll = subprocess.run(
                    ["debugfs", "-R", f"cat /tmp/wineprefix/drive_c/windows/syswow64/{dll_name}", str(out_img)],
                    check=True,
                    capture_output=True,
                )
                self.assertEqual(cat_dll.stdout, dll_payloads[dll_name])

            cat_vk = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/drive_c/windows/syswow64/winevulkan.json", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("winevulkan.dll", cat_vk.stdout)

            cat_sysreg = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/system.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("[Software\\\\Wow6432Node\\\\Khronos\\\\Vulkan\\\\Drivers]", cat_sysreg.stdout)
            self.assertIn('"C:\\\\windows\\\\syswow64\\\\winevulkan.json"=dword:00000000', cat_sysreg.stdout)

    def test_wayland_guest_thunk_auto_selects_newest_valid_elf_so(self) -> None:
        import importlib.util
        import os

        spec = importlib.util.spec_from_file_location("prep_var_thunk", SCRIPT_PATH)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            swarm_tmp = td_p / ".swarm-tmp"
            swarm_tmp.mkdir()
            repo_root = td_p / "repo"
            repo_root.mkdir()

            older_so = swarm_tmp / "libwayland-client.so.w240"
            newer_so = swarm_tmp / "libwayland-client.so.w248"
            invalid_so = swarm_tmp / "libwayland-client.so.w249"
            older_so.write_bytes(b"\x7fELF" + b"\x00" * 60)
            newer_so.write_bytes(b"\x7fELF" + b"\x01" * 60)
            invalid_so.write_bytes(b"NOT_ELF")
            os.utime(older_so, (1000, 1000))
            os.utime(newer_so, (2000, 2000))
            os.utime(invalid_so, (3000, 3000))

            resolved = mod.resolve_wayland_guest_thunk_auto(repo_root)
            self.assertEqual(resolved, newer_so.resolve())

            newer_so.unlink()
            older_so.unlink()
            with self.assertRaises(FileNotFoundError):
                mod.resolve_wayland_guest_thunk_auto(repo_root)

    def test_wow64_deb_auto_resolves_cached_i386_deb(self) -> None:
        import os

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            deb_cache = td_p / "deb-cache"
            deb_cache.mkdir(parents=True, exist_ok=True)

            deb_root = td_p / "deb-root"
            (deb_root / "DEBIAN").mkdir(parents=True, exist_ok=True)
            (deb_root / "DEBIAN/control").write_text(
                "Package: wine-i386-test\nVersion: 1.0\nArchitecture: i386\nMaintainer: test <t@example.com>\nDescription: test\n",
                encoding="utf-8",
            )
            i386_win = deb_root / "usr/lib/i386-linux-gnu/wine/i386-windows"
            i386_win.mkdir(parents=True, exist_ok=True)
            for dll in ("ntdll.dll", "kernel32.dll"):
                (i386_win / dll).write_bytes(b"MZ" + b"\x00" * 64)
            deb_path = deb_cache / "wine_9.0_i386.deb"
            subprocess.run(["dpkg-deb", "-b", str(deb_root), str(deb_path)], check=True, capture_output=True)

            out_img = td_p / "wow64-auto-deb.ext4"
            env = dict(os.environ)
            env["PREPARE_VARIANT_WOW64_DEB_DIR"] = str(deb_cache)
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--profile", "wow64-probe",
                    "--wow64-mode", "console",
                    "--wow64-deb", "auto",
                ],
                check=True,
                capture_output=True,
                text=True,
                env=env,
            )
            summary = json.loads(res.stdout)
            self.assertTrue(summary["includeWow64"])
            self.assertEqual(summary["wow64StagedCount"], 4)
            ls_syswow = subprocess.run(
                ["debugfs", "-R", "ls -l /tmp/wineprefix/drive_c/windows/syswow64", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("ntdll.dll", ls_syswow.stdout)
            self.assertIn("kernel32.dll", ls_syswow.stdout)

    def test_runner_timeout_validation_dry_run_and_ext4_injection(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "out.ext4"

            for bad_val in ("59", "7201"):
                bad_res = subprocess.run(
                    [
                        sys.executable,
                        str(SCRIPT_PATH),
                        "--base", str(base_img),
                        "--output", str(out_img),
                        "--runner-timeout", bad_val,
                        "--dry-run",
                    ],
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(bad_res.returncode, 0)
                self.assertIn("--runner-timeout must be between 60 and 7200", bad_res.stderr)

            dry_res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--fast-boot",
                    "--runner-timeout", "1800",
                    "--dry-run",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            dry_summary = json.loads(dry_res.stdout)
            self.assertEqual(dry_summary["runnerTimeoutSec"], 1800)
            self.assertIn("/etc/dxvk-runner-timeout", dry_summary["plannedWrites"])

            real_res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--fast-boot",
                    "--runner-timeout", "1800",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            real_summary = json.loads(real_res.stdout)
            self.assertEqual(real_summary["runnerTimeoutSec"], 1800)
            cat_res = subprocess.run(
                ["debugfs", "-R", "cat /etc/dxvk-runner-timeout", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(cat_res.stdout.strip(), "1800")

    def test_vulkan_readback_profile_dry_run_and_target_mapping(self) -> None:
        self.assertEqual(
            MOD.PROFILE_DEFAULT_TARGETS["vulkan-readback"],
            "/usr/local/bin/vulkan-readback-guest",
        )
        self.assertEqual(
            MOD.PROFILE_BUILD_SCRIPTS["vulkan-readback"],
            ("BUILD_VULKAN_READBACK_SCRIPT", "build-vulkan-readback-guest.py"),
        )
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            base_img = _create_base_ext4(tmp_dir)
            out_img = tmp_dir / "out.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--profile", "vulkan-readback",
                    "--dry-run",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertEqual(summary["profile"], "vulkan-readback")
            self.assertIn("/usr/local/bin/vulkan-readback-guest", summary["plannedWrites"])
            self.assertIn("/etc/dxvk-runner-profile", summary["plannedWrites"])

    def test_libvulkan_guest_and_host_flags_and_validation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            base_img = _create_base_ext4(tmp_dir)
            out_img = tmp_dir / "out.ext4"

            bad_elf32 = tmp_dir / "bad32.so"
            bad_elf32.write_bytes(b"\x7fELF\x01\x01\x01\x00" + b"\x00" * 56)
            good_elf64 = tmp_dir / "libvulkan.so.1"
            good_elf64.write_bytes(b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 56)
            bad_host = tmp_dir / "bad_host.so"
            bad_host.write_bytes(b"NOPE" * 8)
            good_wasm_host = tmp_dir / "libvulkan-host.so"
            good_wasm_host.write_bytes(b"\x00asm\x01\x00\x00\x00" + b"\x00" * 16)

            bad_g = subprocess.run(
                [
                    sys.executable, str(SCRIPT_PATH),
                    "--base", str(base_img), "--output", str(out_img),
                    "--libvulkan-guest", str(bad_elf32), "--dry-run",
                ],
                capture_output=True, text=True,
            )
            self.assertNotEqual(bad_g.returncode, 0)

            bad_h = subprocess.run(
                [
                    sys.executable, str(SCRIPT_PATH),
                    "--base", str(base_img), "--output", str(out_img),
                    "--libvulkan-host", str(bad_host), "--dry-run",
                ],
                capture_output=True, text=True,
            )
            self.assertNotEqual(bad_h.returncode, 0)

            ok_res = subprocess.run(
                [
                    sys.executable, str(SCRIPT_PATH),
                    "--base", str(base_img), "--output", str(out_img),
                    "--libvulkan-guest", str(good_elf64),
                    "--libvulkan-host", str(good_wasm_host),
                    "--dry-run",
                ],
                check=True, capture_output=True, text=True,
            )
            summary = json.loads(ok_res.stdout)
            self.assertEqual(summary["libvulkanGuest"], str(good_elf64.resolve()))
            self.assertEqual(summary["libvulkanHost"], str(good_wasm_host.resolve()))
            self.assertIn("/usr/lib/x86_64-linux-gnu/libvulkan.so.1", summary["plannedWrites"])
            self.assertIn("/usr/local/lib/fex-emu/HostThunks/libvulkan-host.so", summary["plannedWrites"])

    def test_wineserver_wasm64_with_fast_boot_preserves_env_in_wine_x11_run(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            base_img = _create_base_ext4(tmp_dir)
            out_img = tmp_dir / "out.ext4"
            ws_wasm = tmp_dir / "wineserver-wasm64"
            ws_wasm.write_bytes(b"\x00asm\x01\x00\x00\x00" + b"\x00" * 16)

            subprocess.run(
                [
                    sys.executable, str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--wineserver-wasm64", str(ws_wasm),
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_res = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("export FEX_USE_WASM64_WINESERVER=1", cat_res.stdout)

    def test_wineserver_wasm64_stages_usr_local_bin_with_startup_split_and_fast_boot(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            base_img = _create_base_ext4(tmp_dir)
            out_img = tmp_dir / "out.ext4"
            ws_wasm = tmp_dir / "wineserver-wasm64"
            ws_payload = b"\x00asm\x01\x00\x00\x00" + b"\xab" * 24
            ws_wasm.write_bytes(ws_payload)

            res = subprocess.run(
                [
                    sys.executable, str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--wineserver-wasm64", str(ws_wasm),
                    "--profile", "startup-split",
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertEqual(summary["profile"], "startup-split")
            self.assertTrue(summary["fastBoot"])
            self.assertIn("/usr/local/bin/wineserver-wasm64", summary["plannedWrites"])
            self.assertIn("/usr/lib/wine/wineserver64", summary["plannedWrites"])

            stat_ws = subprocess.run(
                ["debugfs", "-R", "stat /usr/local/bin/wineserver-wasm64", str(out_img)],
                check=True, capture_output=True, text=True,
            )
            self.assertIn("Mode:  0755", stat_ws.stdout)
            dumped_ws = tmp_dir / "dumped_ws"
            subprocess.run(
                ["debugfs", "-R", f"dump /usr/local/bin/wineserver-wasm64 {dumped_ws}", str(out_img)],
                check=True, capture_output=True, text=True,
            )
            self.assertEqual(dumped_ws.read_bytes(), ws_payload)

            stat_w64 = subprocess.run(
                ["debugfs", "-R", "stat /usr/lib/wine/wineserver64", str(out_img)],
                check=True, capture_output=True, text=True,
            )
            self.assertIn("Mode:  0755", stat_w64.stdout)

            cat_prof = subprocess.run(
                ["debugfs", "-R", "cat /etc/dxvk-runner-profile", str(out_img)],
                check=True, capture_output=True, text=True,
            )
            self.assertEqual(cat_prof.stdout.strip(), "startup-split")

            cat_x11 = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True, capture_output=True, text=True,
            )
            self.assertIn("export FEX_USE_WASM64_WINESERVER=1", cat_x11.stdout)

    def test_wineserver_wasm64_with_d3d11_minigame_d3d11_cube_and_wow64_probe(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            base_img = _create_base_ext4(tmp_dir)
            ws_wasm = tmp_dir / "wineserver-wasm64"
            ws_wasm.write_bytes(b"\x00asm\x01\x00\x00\x00" + b"\x00" * 16)

            for prof, expected_pe in (
                ("d3d11-minigame", "/tmp/wineprefix/drive_c/windows/system32/d3d11_minigame.exe"),
                ("d3d11-cube", "/tmp/wineprefix/drive_c/windows/system32/d3d11_cube.exe"),
                ("wow64-probe", "/tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe"),
            ):
                out_img = tmp_dir / f"out-{prof}.ext4"
                cmd = [
                    sys.executable, str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--wineserver-wasm64", str(ws_wasm),
                    "--profile", prof,
                    "--fast-boot",
                    "--dry-run",
                ]
                if prof == "wow64-probe":
                    cmd.extend(["--wow64-mode", "d3d11-draw"])
                res = subprocess.run(cmd, check=True, capture_output=True, text=True)
                summary = json.loads(res.stdout)
                self.assertEqual(summary["profile"], prof)
                self.assertEqual(summary["wineserverWasm64"], str(ws_wasm.resolve()))
                self.assertIn("/usr/local/bin/wineserver-wasm64", summary["plannedWrites"])
                self.assertIn("/usr/lib/wine/wineserver64", summary["plannedWrites"])
                self.assertIn("/usr/local/bin/wine-x11-run", summary["plannedWrites"])
                self.assertIn("/etc/dxvk-runner-profile", summary["plannedWrites"])
                self.assertIn(expected_pe, summary["plannedWrites"])

    def test_wow64_probe_d3d11_draw_fast_boot_wine_x11_run_winedlloverrides_and_app_winedebug(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "wow64-env.ext4"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--profile",
                    "wow64-probe",
                    "--wow64-mode",
                    "d3d11-draw",
                    "--fast-boot",
                    "--app-winedebug",
                    "+loaddll,+seh",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_res = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            script_text = cat_res.stdout
            self.assertIn(
                'export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:-d3d8,d3d9,d3d10core,d3d11,dxgi=n}"',
                script_text,
            )
            self.assertIn("export WINEDEBUG='+loaddll,+seh'", script_text)

            # Verify runtime env resolution by replacing exec /usr/local/bin/wine-fast-run with a shell probe
            stub_script = script_text.replace(
                'exec /usr/local/bin/wine-fast-run "$@"',
                'printf "WINEDLLOVERRIDES=%s\\nWINEDEBUG=%s\\n" "$WINEDLLOVERRIDES" "$WINEDEBUG"',
            )
            stub_path = td_p / "wine-x11-run.sh"
            stub_path.write_text(stub_script, encoding="utf-8")

            # 1) Default wow64_probe.exe invocation (WINEDEBUG=-all, WINEDLLOVERRIDES unset)
            env1 = {"PATH": "/usr/bin:/bin", "WINEPREFIX": str(td_p / "missing-prefix")}
            r1 = subprocess.run(["/bin/sh", str(stub_path), "C:\\windows\\system32\\wow64_probe.exe"], env=env1, check=True, capture_output=True, text=True)
            self.assertIn("WINEDLLOVERRIDES=d3d8,d3d9,d3d10core,d3d11,dxgi=n", r1.stdout)
            self.assertIn("WINEDEBUG=+loaddll,+seh", r1.stdout)

            # 2) explorer.exe invocation preserves WINEDEBUG=-all,trace+explorer and caller WINEDLLOVERRIDES
            env2 = {
                "PATH": "/usr/bin:/bin",
                "WINEPREFIX": str(td_p / "missing-prefix"),
                "WINEDEBUG": "-all,trace+explorer",
                "WINEDLLOVERRIDES": "d3d9,d3d10core,d3d11,dxgi=n;mscoree=",
            }
            r2 = subprocess.run(["/bin/sh", str(stub_path), "explorer.exe"], env=env2, check=True, capture_output=True, text=True)
            self.assertIn("WINEDLLOVERRIDES=d3d9,d3d10core,d3d11,dxgi=n;mscoree=", r2.stdout)
            self.assertIn("WINEDEBUG=-all,trace+explorer", r2.stdout)

    def test_wow64_stages_minimal_dxvk_conf_unless_overridden_by_inject(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "wow64-dxvk-conf.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--profile",
                    "wow64-probe",
                    "--wow64-mode",
                    "d3d11-draw",
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertEqual(summary["dxvkConf"], "/etc/dxvk.conf")
            self.assertIn("/etc/dxvk.conf", summary["plannedWrites"])

            cat_conf = subprocess.run(
                ["debugfs", "-R", "cat /etc/dxvk.conf", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("dxvk.numCompilerThreads = 1", cat_conf.stdout)
            self.assertIn("d3d11.enableContextLock = False", cat_conf.stdout)
            self.assertIn("dxvk.enableStateCache = False", cat_conf.stdout)

            cat_x11 = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('export DXVK_CONFIG_FILE="${DXVK_CONFIG_FILE:-/etc/dxvk.conf}"', cat_x11.stdout)

            custom_conf = td_p / "custom-dxvk.conf"
            custom_conf.write_text("dxvk.numCompilerThreads = 2\n", encoding="utf-8")
            out_override = td_p / "wow64-dxvk-override.ext4"
            res_ov = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_override),
                    "--profile",
                    "wow64-probe",
                    "--wow64-mode",
                    "d3d11-draw",
                    "--inject",
                    f"{custom_conf}:/etc/dxvk.conf",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            ov_summary = json.loads(res_ov.stdout)
            self.assertIsNone(ov_summary["dxvkConf"])
            cat_ov = subprocess.run(
                ["debugfs", "-R", "cat /etc/dxvk.conf", str(out_override)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(cat_ov.stdout, "dxvk.numCompilerThreads = 2\n")

    def test_fast_boot_enables_minimal_fonts_and_gui_conhost_disable_with_opt_outs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)

            gui_img = td_p / "gui-fast.ext4"
            res_gui = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(gui_img),
                    "--profile",
                    "d3d11-minigame",
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            gui_summary = json.loads(res_gui.stdout)
            self.assertTrue(gui_summary["minimalFonts"])
            self.assertTrue(gui_summary["disableConhost"])
            cat_gui_x11 = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(gui_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn(";conhost.exe=", cat_gui_x11.stdout)

            cui_dry = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(td_p / "cui.ext4"),
                    "--profile",
                    "audio-probe",
                    "--fast-boot",
                    "--no-minimal-fonts",
                    "--dry-run",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cui_summary = json.loads(cui_dry.stdout)
            self.assertFalse(cui_summary["minimalFonts"])
            self.assertFalse(cui_summary["disableConhost"])

            cui_conhost_img = td_p / "cui-conhost.ext4"
            res_conhost = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(cui_conhost_img),
                    "--profile",
                    "audio-probe",
                    "--fast-boot",
                    "--disable-conhost",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            conhost_summary = json.loads(res_conhost.stdout)
            self.assertTrue(conhost_summary["disableConhost"])
            cat_cui_x11 = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(cui_conhost_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn(";conhost.exe=", cat_cui_x11.stdout)

    def test_dxvk_log_level_stages_file_and_wine_x11_run_and_validates_choices(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)

            res_bad = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(td_p / "bad.ext4"),
                    "--dxvk-log-level",
                    "trace",
                    "--dry-run",
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_bad.returncode, 0)
            self.assertIn("invalid choice", res_bad.stderr)

            out_img = td_p / "dxvk-log.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--profile",
                    "wow64-probe",
                    "--wow64-mode",
                    "d3d11-draw",
                    "--dxvk-log-level",
                    "info",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertEqual(summary["dxvkLogLevel"], "info")
            self.assertTrue(summary["fastWineX11"])
            self.assertIn("/etc/dxvk-log-level", summary["plannedWrites"])

            cat_ll = subprocess.run(
                ["debugfs", "-R", "cat /etc/dxvk-log-level", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(cat_ll.stdout, "info\n")

            cat_x11 = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('export DXVK_LOG_LEVEL="${DXVK_LOG_LEVEL:-info}"', cat_x11.stdout)
            self.assertIn('export DXVK_LOG_PATH="${DXVK_LOG_PATH:-none}"', cat_x11.stdout)

    def test_wow64_combined_app_winedebug_dxvk_log_level_and_thread_diag(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            out_img = td_p / "wow64-combo.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--profile",
                    "wow64-probe",
                    "--wow64-mode",
                    "d3d11-draw",
                    "--fast-boot",
                    "--app-winedebug",
                    "+seh,+process,+vulkan",
                    "--dxvk-log-level",
                    "info",
                    "--wow64-d3d11-thread-diag",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertEqual(summary["appWinedebug"], "+seh,+process,+vulkan")
            self.assertEqual(summary["dxvkLogLevel"], "info")
            cat_x11 = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("export WINEDEBUG='+seh,+process,+vulkan'", cat_x11.stdout)
            self.assertIn('export DXVK_LOG_LEVEL="${DXVK_LOG_LEVEL:-info}"', cat_x11.stdout)
            cat_pe = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe", str(out_img)],
                check=True,
                capture_output=True,
            )
            self.assertIn(b"WOW64_D3D11_STAGE=thread_diag ok=", cat_pe.stdout)

    def test_fast_boot_sets_usexvidmode_n_and_preseeds_update_timestamp_from_wine_inf(self) -> None:
        import os
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            wine_inf = seed_dir / "usr/share/wine/wine.inf"
            wine_inf.parent.mkdir(parents=True, exist_ok=True)
            wine_inf.write_text("[Version]\nSignature=\"$Chicago$\"\n", encoding="utf-8")
            fixed_mtime = 1700000123
            os.utime(wine_inf, (fixed_mtime, fixed_mtime))

            base_img = td_p / "base_inf.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "fast_inf.ext4"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_ts = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/.update-timestamp", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(cat_ts.stdout.strip(), str(fixed_mtime))
            cat_reg = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"UseXVidMode"="N"', cat_reg.stdout)
            self.assertIn('"UsePrimarySelection"="N"', cat_reg.stdout)
            self.assertIn('"MinAnimate"="0"', cat_reg.stdout)

    def test_disable_heavy_autostart_services_covers_schedule_bus_and_network_services(self) -> None:
        sample_sys = (
            '[System\\\\CurrentControlSet\\\\Services\\\\Schedule] 1796350525\n"Start"=dword:00000002\n'
            '[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003\n'
            '[System\\\\CurrentControlSet\\\\Services\\\\wineusb] 1796350525\n"Start"=dword:00000003\n'
            '[System\\\\CurrentControlSet\\\\Services\\\\mountmgr] 1796350525\n"Start"=dword:00000002\n'
            '[System\\\\CurrentControlSet\\\\Services\\\\eventlog] 1796350525\n"Start"=dword:00000002\n'
            '[System\\\\CurrentControlSet\\\\Services\\\\nsiproxy] 1796350525\n"Start"=dword:00000002\n'
            '[System\\\\CurrentControlSet\\\\Services\\\\CustomSvc] 1796350525\n"Start"=dword:00000002\n'
        )
        updated, count = MOD.disable_heavy_autostart_services_text(sample_sys)
        self.assertEqual(count, 5)
        self.assertEqual(updated.count('"Start"=dword:00000004'), 5)
        self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003', updated)
        self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\CustomSvc] 1796350525\n"Start"=dword:00000002', updated)

    def test_wow64_probe_d3d9_draw_include_wow64_and_wineserver_wasm64_combo(self) -> None:
        import io
        import tarfile

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion] 1796350525\n"Test"="1"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            (seed_dir / "usr/lib/wine").mkdir(parents=True, exist_ok=True)
            (seed_dir / "usr/lib/wine/wineserver64").write_bytes(b"\x7fELF" + b"\x00" * 60)
            i386_dir = seed_dir / "usr/lib/x86_64-linux-gnu/wine/i386-windows"
            i386_dir.mkdir(parents=True, exist_ok=True)
            (i386_dir / "ntdll.dll").write_bytes(b"MZ" + b"\x00" * 62)

            base_img = td_p / "base_d3d9_wow64.ext4"
            subprocess.run(
                [
                    "mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0",
                    "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "16M",
                ],
                check=True,
                capture_output=True,
                text=True,
            )

            dxvk_tgz = td_p / "dxvk-d3d9.tar.gz"
            dll_payloads = {
                "d3d9.dll": b"MZ_DXVK_X32_D3D9",
                "dxgi.dll": b"MZ_DXVK_X32_DXGI",
                "d3d11.dll": b"MZ_DXVK_X32_D3D11",
            }
            with tarfile.open(dxvk_tgz, "w:gz") as tf:
                for name, data in dll_payloads.items():
                    ti = tarfile.TarInfo(name=f"dxvk-2.4.1/x32/{name}")
                    ti.size = len(data)
                    tf.addfile(ti, io.BytesIO(data))

            ws_wasm = td_p / "wineserver-wasm64"
            ws_wasm.write_bytes(b"\x00asm\x01\x00\x00\x00" + b"\x00" * 24)

            out_img = td_p / "wow64-d3d9-draw.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base", str(base_img),
                    "--output", str(out_img),
                    "--profile", "wow64-probe",
                    "--wow64-mode", "d3d9-draw",
                    "--include-wow64",
                    "--fast-boot",
                    "--dxvk-tarball", str(dxvk_tgz),
                    "--wineserver-wasm64", str(ws_wasm),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertEqual(summary["profile"], "wow64-probe")
            self.assertEqual(summary["wow64Mode"], "d3d9-draw")
            self.assertTrue(summary["includeWow64"])
            self.assertEqual(summary["dxvkConf"], "/etc/dxvk.conf")
            self.assertIn("d3d9.dll", summary["dxvkX32Staged"])
            self.assertIn("dxgi.dll", summary["dxvkX32Staged"])

            for dll_name, expected_bytes in dll_payloads.items():
                cat_dll = subprocess.run(
                    ["debugfs", "-R", f"cat /tmp/wineprefix/drive_c/windows/syswow64/{dll_name}", str(out_img)],
                    check=True,
                    capture_output=True,
                )
                self.assertEqual(cat_dll.stdout, expected_bytes)

            cat_vk_json = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/drive_c/windows/syswow64/winevulkan.json", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("winevulkan.dll", cat_vk_json.stdout)

            cat_dxvk_conf = subprocess.run(
                ["debugfs", "-R", "cat /etc/dxvk.conf", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("dxvk.numCompilerThreads = 1", cat_dxvk_conf.stdout)

            cat_x11 = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("export FEX_USE_WASM64_WINESERVER=1", cat_x11.stdout)

            cat_pe = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/drive_c/windows/system32/wow64_probe.exe", str(out_img)],
                check=True,
                capture_output=True,
            )
            self.assertIn(b"WOW64_D3D9_DRAW_OK", cat_pe.stdout)

    def test_fast_boot_preserves_winebus_and_pre_check_accounts_fast_boot_inodes_and_bytes(self) -> None:
        import os

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\Schedule] 1796350525\n"Start"=dword:00000002\n',
                encoding="utf-8",
            )
            wine_inf = seed_dir / "usr/share/wine/wine.inf"
            wine_inf.parent.mkdir(parents=True, exist_ok=True)
            wine_inf.write_text('[Version]\nSignature="$Chicago$"\n', encoding="utf-8")
            fixed_mtime = 1700000456
            os.utime(wine_inf, (fixed_mtime, fixed_mtime))

            base_img = td_p / "base_fast_precheck.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_fast_precheck.ext4"
            json_out = td_p / "summary.json"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--fast-boot",
                    "--runner-timeout",
                    "600",
                    "--pre-check",
                    "--json-out",
                    str(json_out),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(json_out.read_text(encoding="utf-8"))
            pre_check = summary.get("preCheck") or {}
            self.assertTrue(pre_check.get("ok"))
            self.assertEqual(pre_check.get("requiredInodes"), 5)
            self.assertGreaterEqual(pre_check.get("requiredInjectionBytes", 0), 128 * 1024)

            cat_sys = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/system.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003', cat_sys.stdout)
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\Schedule] 1796350525\n"Start"=dword:00000004', cat_sys.stdout)

            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"UseXVidMode"="N"', cat_user.stdout)

            cat_ts = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/.update-timestamp", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(cat_ts.stdout.strip(), str(fixed_mtime))

    def test_fast_boot_disables_themes_service_and_gui_theme_animation_tweaks(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[System\\\\CurrentControlSet\\\\Services\\\\Themes] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003\n',
                encoding="utf-8",
            )
            base_img = td_p / "base_themes.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_themes.ext4"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_sys = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/system.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\Themes] 1796350525\n"Start"=dword:00000004', cat_sys.stdout)
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003', cat_sys.stdout)

            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"DragFullWindows"="0"', cat_user.stdout)
            self.assertIn('"MenuShowDelay"="0"', cat_user.stdout)
            self.assertIn('"CursorBlinkRate"="-1"', cat_user.stdout)
            self.assertIn('"MinAnimate"="0"', cat_user.stdout)
            self.assertIn('[Software\\\\Microsoft\\\\Windows\\\\CurrentVersion\\\\ThemeManager]', cat_user.stdout)
            self.assertIn('"ThemeActive"="0"', cat_user.stdout)

    def test_wow64_draw_and_d3d11_minigame_staging_invariants_with_libvulkan_and_fast_boot(self) -> None:
        import io
        import struct
        import tarfile

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[System\\\\CurrentControlSet\\\\Services\\\\Themes] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003\n',
                encoding="utf-8",
            )
            i386_dir = seed_dir / "usr/lib/x86_64-linux-gnu/wine/i386-windows"
            i386_dir.mkdir(parents=True, exist_ok=True)
            (i386_dir / "ntdll.dll").write_bytes(b"MZ" + b"\x00" * 62)

            base_img = td_p / "base_w289.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "16M"],
                check=True,
                capture_output=True,
                text=True,
            )

            # Synthetic i386 wine deb
            deb_path = td_p / "libwine_test_i386.deb"
            data_tar_bytes = io.BytesIO()
            with tarfile.open(fileobj=data_tar_bytes, mode="w:gz") as tf:
                payload = b"MZ" + b"\x00" * 62
                ti = tarfile.TarInfo("./usr/lib/i386-linux-gnu/wine/i386-windows/kernel32.dll")
                ti.size = len(payload)
                tf.addfile(ti, io.BytesIO(payload))
            subprocess.run(
                ["ar", "rc", str(deb_path)],
                check=True,
                capture_output=True,
            ) if False else None
            # Build minimal valid ar archive for dpkg-deb -x / ar fallback
            deb_data_tar = td_p / "data.tar.gz"
            deb_data_tar.write_bytes(data_tar_bytes.getvalue())
            deb_ctrl_tar = td_p / "control.tar.gz"
            ctrl_bytes = io.BytesIO()
            with tarfile.open(fileobj=ctrl_bytes, mode="w:gz") as tf:
                ctrl_txt = b"Package: libwine-test\nVersion: 1.0\nArchitecture: i386\n"
                ti = tarfile.TarInfo("./control")
                ti.size = len(ctrl_txt)
                tf.addfile(ti, io.BytesIO(ctrl_txt))
            deb_ctrl_tar.write_bytes(ctrl_bytes.getvalue())
            deb_bin = td_p / "debian-binary"
            deb_bin.write_bytes(b"2.0\n")
            subprocess.run(
                ["ar", "rc", str(deb_path), str(deb_bin), str(deb_ctrl_tar), str(deb_data_tar)],
                check=True,
                capture_output=True,
            )

            # Synthetic DXVK tarball with x32 DLLs
            dxvk_tar = td_p / "dxvk-test.tar.gz"
            with tarfile.open(dxvk_tar, "w:gz") as tf:
                for dll in ("d3d11.dll", "dxgi.dll", "d3d9.dll"):
                    data = b"MZ" + dll.encode("ascii") + b"\x00" * 48
                    ti = tarfile.TarInfo(f"dxvk-test/x32/{dll}")
                    ti.size = len(data)
                    tf.addfile(ti, io.BytesIO(data))

            # Synthetic ELF64 libvulkan_guest.so (ET_DYN=3, EM_X86_64=62) and wasm32 libvulkan_host.wasm
            elf64_so = td_p / "libvulkan-guest.so"
            elf64_hdr = bytearray(64)
            elf64_hdr[0:4] = b"\x7fELF"
            elf64_hdr[4] = 2  # ELFCLASS64
            elf64_hdr[5] = 1  # ELFDATA2LSB
            elf64_hdr[6] = 1
            struct.pack_into("<HHI", elf64_hdr, 16, 3, 62, 1)
            elf64_so.write_bytes(bytes(elf64_hdr))

            wasm_host = td_p / "libvulkan_host.wasm"
            wasm_host.write_bytes(b"\x00asm\x01\x00\x00\x00")

            wow_img = td_p / "wow64_draw_out.ext4"
            res_wow = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(wow_img),
                    "--profile",
                    "wow64-probe",
                    "--wow64-mode",
                    "d3d11-draw",
                    "--include-wow64",
                    "--wow64-deb",
                    str(deb_path),
                    "--dxvk-tarball",
                    str(dxvk_tar),
                    "--libvulkan-guest",
                    str(elf64_so),
                    "--libvulkan-host",
                    str(wasm_host),
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            wow_sum = json.loads(res_wow.stdout)
            self.assertEqual(wow_sum["profile"], "wow64-probe")
            self.assertEqual(wow_sum["wow64Mode"], "d3d11-draw")
            self.assertEqual(set(wow_sum["dxvkX32Staged"]), {"d3d11.dll", "dxgi.dll", "d3d9.dll"})
            self.assertEqual(wow_sum["libvulkanGuest"], str(elf64_so.resolve()))
            self.assertEqual(wow_sum["libvulkanHost"], str(wasm_host.resolve()))

            cat_sys = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/system.reg", str(wow_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\Themes] 1796350525\n"Start"=dword:00000004', cat_sys.stdout)
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003', cat_sys.stdout)

            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(wow_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"UseXVidMode"="N"', cat_user.stdout)
            self.assertIn('"ThemeActive"="0"', cat_user.stdout)

            mg_img = td_p / "minigame_out.ext4"
            res_mg = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(mg_img),
                    "--profile",
                    "d3d11-minigame",
                    "--libvulkan-guest",
                    str(elf64_so),
                    "--libvulkan-host",
                    str(wasm_host),
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            mg_sum = json.loads(res_mg.stdout)
            self.assertEqual(mg_sum["profile"], "d3d11-minigame")
            self.assertTrue(mg_sum["disableConhost"])
            self.assertEqual(mg_sum["libvulkanGuest"], str(elf64_so.resolve()))
            self.assertEqual(mg_sum["libvulkanHost"], str(wasm_host.resolve()))
            self.assertIn("/tmp/wineprefix/drive_c/windows/system32/d3d11_minigame.exe", mg_sum["plannedWrites"])

    def test_fast_boot_disables_extra_unused_services_and_x11_shell_hooks(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("startup-split\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[System\\\\CurrentControlSet\\\\Services\\\\WinDefend] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\Dnscache] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\WSearch] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\Dhcp] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003\n',
                encoding="utf-8",
            )
            base_img = td_p / "base_w292.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_w292.ext4"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_sys = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/system.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            for svc in ("WinDefend", "Dnscache", "WSearch", "Dhcp"):
                self.assertIn(f'[System\\\\CurrentControlSet\\\\Services\\\\{svc}] 1796350525\n"Start"=dword:00000004', cat_sys.stdout)
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003', cat_sys.stdout)

            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"UseXRandR"="N"', cat_user.stdout)
            self.assertIn('[Software\\\\Wine\\\\Explorer]', cat_user.stdout)
            self.assertIn('"ShowSystray"="N"', cat_user.stdout)
            self.assertIn('"ScreenSaveActive"="0"', cat_user.stdout)

    def test_disable_conhost_and_fast_boot_pre_check_across_minigame_wow64_and_startup_split(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            base_img = td_p / "base_w294.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )

            cases = [
                (["--profile", "d3d11-minigame", "--fast-boot", "--pre-check", "--dry-run"], True, None),
                (["--profile", "wow64-probe", "--wow64-mode", "d3d11-draw", "--fast-boot", "--pre-check", "--dry-run"], True, None),
                (["--profile", "startup-split", "--win-subsystem", "console", "--fast-boot", "--pre-check", "--dry-run"], True, "console"),
                (["--profile", "startup-split", "--win-subsystem", "windows", "--fast-boot", "--pre-check", "--dry-run"], True, "windows"),
                (["--profile", "audio-probe", "--fast-boot", "--pre-check", "--dry-run"], False, None),
                (["--profile", "audio-probe", "--fast-boot", "--disable-conhost", "--pre-check", "--dry-run"], True, None),
            ]
            for idx, (extra_args, exp_conhost, exp_win_subsys) in enumerate(cases):
                res = subprocess.run(
                    [
                        sys.executable,
                        str(SCRIPT_PATH),
                        "--base",
                        str(base_img),
                        "--output",
                        str(td_p / f"out_{idx}.ext4"),
                        *extra_args,
                    ],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                summary = json.loads(res.stdout)
                self.assertEqual(summary.get("disableConhost"), exp_conhost, extra_args)
                self.assertEqual(summary.get("winSubsystem"), exp_win_subsys, extra_args)
                self.assertTrue((summary.get("preCheck") or {}).get("ok"), extra_args)

    def test_dxvk_conf_and_dxvk_log_level_with_fast_boot_across_draw_and_minigame(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[System\\\\CurrentControlSet\\\\Services\\\\Themes] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003\n',
                encoding="utf-8",
            )
            base_img = td_p / "base_w296.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )

            for mode in ("d3d9-draw", "d3d11-draw"):
                out_wow = td_p / f"{mode}.ext4"
                res_wow = subprocess.run(
                    [
                        sys.executable,
                        str(SCRIPT_PATH),
                        "--base",
                        str(base_img),
                        "--output",
                        str(out_wow),
                        "--profile",
                        "wow64-probe",
                        "--wow64-mode",
                        mode,
                        "--fast-boot",
                        "--dxvk-log-level",
                        "warn",
                    ],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                sum_wow = json.loads(res_wow.stdout)
                self.assertEqual(sum_wow["dxvkConf"], "/etc/dxvk.conf")
                self.assertEqual(sum_wow["dxvkLogLevel"], "warn")
                self.assertTrue(sum_wow["disableConhost"])

                cat_conf = subprocess.run(
                    ["debugfs", "-R", "cat /etc/dxvk.conf", str(out_wow)],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                self.assertIn("dxvk.numCompilerThreads = 1", cat_conf.stdout)
                cat_ll = subprocess.run(
                    ["debugfs", "-R", "cat /etc/dxvk-log-level", str(out_wow)],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                self.assertEqual(cat_ll.stdout, "warn\n")
                cat_x11 = subprocess.run(
                    ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_wow)],
                    check=True,
                    capture_output=True,
                    text=True,
                )
                self.assertIn('export DXVK_CONFIG_FILE="${DXVK_CONFIG_FILE:-/etc/dxvk.conf}"', cat_x11.stdout)
                self.assertIn('export DXVK_LOG_LEVEL="${DXVK_LOG_LEVEL:-warn}"', cat_x11.stdout)

            custom_conf = td_p / "custom-dxvk.conf"
            custom_conf.write_text("dxvk.enableGraphicsPipelineLibrary = False\n", encoding="utf-8")
            out_mg = td_p / "minigame.ext4"
            res_mg = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_mg),
                    "--profile",
                    "d3d11-minigame",
                    "--fast-boot",
                    "--dxvk-log-level",
                    "info",
                    "--inject",
                    f"{custom_conf}:/etc/dxvk.conf",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            sum_mg = json.loads(res_mg.stdout)
            self.assertEqual(sum_mg["dxvkLogLevel"], "info")
            self.assertTrue(sum_mg["disableConhost"])
            self.assertIn("/etc/dxvk.conf", sum_mg["plannedWrites"])
            cat_mg_conf = subprocess.run(
                ["debugfs", "-R", "cat /etc/dxvk.conf", str(out_mg)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("dxvk.enableGraphicsPipelineLibrary = False", cat_mg_conf.stdout)
            cat_mg_x11 = subprocess.run(
                ["debugfs", "-R", "cat /usr/local/bin/wine-x11-run", str(out_mg)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn(";conhost.exe=", cat_mg_x11.stdout)
            self.assertIn('export DXVK_LOG_LEVEL="${DXVK_LOG_LEVEL:-info}"', cat_mg_x11.stdout)

    def test_fast_boot_sets_desktop_timeout_and_explorer_shell_ui_keys(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("startup-split\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003\n',
                encoding="utf-8",
            )
            base_img = td_p / "base_w298.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_w298.ext4"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            for kv in (
                '"HungAppTimeout"="1000"',
                '"WaitToKillAppTimeout"="1000"',
                '"AutoEndTasks"="1"',
                '"SmoothScroll"="0"',
                '"ShowInfoTip"="0"',
            ):
                self.assertIn(kv, cat_user.stdout)

    def test_fast_boot_disables_file_open_associations_take_focus_and_extra_net_services(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d11-minigame\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                '[Software\\\\Wine\\\\Drivers] 1796350525\n"Graphics"="x11"\n',
                encoding="utf-8",
            )
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                '[System\\\\CurrentControlSet\\\\Services\\\\iphlpsvc] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\WinRM] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\RasMan] 1796350525\n"Start"=dword:00000002\n'
                '[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003\n',
                encoding="utf-8",
            )
            base_img = td_p / "base_w300.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_w300.ext4"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--fast-boot",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_sys = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/system.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            for svc in ("iphlpsvc", "WinRM", "RasMan"):
                self.assertIn(f'[System\\\\CurrentControlSet\\\\Services\\\\{svc}] 1796350525\n"Start"=dword:00000004', cat_sys.stdout)
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003', cat_sys.stdout)

            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertNotIn('"UseTakeFocus"="N"', cat_user.stdout)
            self.assertIn('[Software\\\\Wine\\\\FileOpenAssociations]', cat_user.stdout)
            self.assertIn('"Enable"="N"', cat_user.stdout)
            self.assertIn('"LowPowerActive"="0"', cat_user.stdout)
            self.assertIn('"PowerOffActive"="0"', cat_user.stdout)

    def test_explorer_x11_trace_stages_flag_file_and_pre_check_inode(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("startup-split\n", encoding="utf-8")
            base_img = td_p / "base_w303_trace.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_w303_trace.ext4"
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--explorer-x11-trace",
                    "--pre-check",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertTrue(summary.get("explorerX11Trace"))
            self.assertIn("/etc/fex-explorer-x11-trace", summary.get("plannedWrites") or [])
            self.assertEqual((summary.get("preCheck") or {}).get("requiredInodes"), 1)
            cat_trace = subprocess.run(
                ["debugfs", "-R", "cat /etc/fex-explorer-x11-trace", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(cat_trace.stdout, "1\n")

    def test_wayland_guest_thunk_auto_wave_tiebreak_and_omitted_default(self) -> None:
        import importlib.util
        import os

        spec = importlib.util.spec_from_file_location("prep_var_thunk_w306", SCRIPT_PATH)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            swarm_tmp = td_p / ".swarm-tmp"
            swarm_tmp.mkdir()
            repo_root = td_p / "repo"
            repo_root.mkdir()

            w99 = swarm_tmp / "libwayland-client.so.w99"
            w300 = swarm_tmp / "libwayland-client.so.w300"
            w99.write_bytes(b"\x7fELF" + b"\x00" * 60)
            w300.write_bytes(b"\x7fELF" + b"\x01" * 60)
            os.utime(w99, (5000, 5000))
            os.utime(w300, (5000, 5000))

            # Equal mtimes: numeric wave 300 beats lexicographical "w99" > "w300"
            self.assertEqual(mod.resolve_wayland_guest_thunk_auto(repo_root), w300.resolve())

            # Omitted --wayland-guest-thunk remains None in summary
            base_img = _create_base_ext4(td_p)
            res = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(td_p / "out_omitted.ext4"),
                    "--fast-boot",
                    "--dry-run",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            summary = json.loads(res.stdout)
            self.assertIsNone(summary.get("waylandGuestThunk"))

    def test_fast_wine_x11_sets_usexfixes_pattern_tilewallpaper_and_explorer_ui_without_takefocus(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("d3d9-triangle\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/user.reg").write_text(
                "WINE REGISTRY Version 2\n\n"
                "[Control Panel\\\\Desktop] 1796350525\n"
                '"Pattern"="1 2 3"\n'
                '"TileWallpaper"="1"\n',
                encoding="utf-8",
            )
            base_img = td_p / "base_w309.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_fast_x11_w309.ext4"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--base",
                    str(base_img),
                    "--output",
                    str(out_img),
                    "--fast-wine-x11",
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertNotIn('"UseTakeFocus"="N"', cat_user.stdout)
            self.assertIn('"UseXFixes"="N"', cat_user.stdout)
            self.assertIn('"Wallpaper"=""', cat_user.stdout)
            self.assertIn('"Pattern"=""', cat_user.stdout)
            self.assertIn('"TileWallpaper"="0"', cat_user.stdout)
            self.assertIn('"FontSmoothing"="0"', cat_user.stdout)
            self.assertIn('"UseXVidMode"="N"', cat_user.stdout)
            self.assertIn('"TaskbarAnimations"="0"', cat_user.stdout)
            self.assertIn('"ListviewAlphaSelect"="0"', cat_user.stdout)

    def test_fast_boot_disables_winemenubuilder_dll_and_extra_shell_services_preserving_winebus(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("startup-split\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/user.reg").write_text("WINE REGISTRY Version 2\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                "WINE REGISTRY Version 2\n\n"
                "[System\\\\CurrentControlSet\\\\Services\\\\hidserv] 1796350525\n"
                '"Start"=dword:00000002\n\n'
                "[System\\\\CurrentControlSet\\\\Services\\\\uxsms] 1796350525\n"
                '"Start"=dword:00000002\n\n'
                "[System\\\\CurrentControlSet\\\\Services\\\\w32time] 1796350525\n"
                '"Start"=dword:00000002\n\n'
                "[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"
                '"Start"=dword:00000003\n',
                encoding="utf-8",
            )
            base_img = td_p / "base_w313.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_w313.ext4"
            subprocess.run(
                [sys.executable, str(SCRIPT_PATH), "--base", str(base_img), "--output", str(out_img), "--fast-boot"],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("[Software\\\\Wine\\\\DllOverrides]", cat_user.stdout)
            self.assertIn('"winemenubuilder.exe"=""', cat_user.stdout)
            self.assertNotIn('"UseTakeFocus"="N"', cat_user.stdout)

            cat_sys = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/system.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            for svc in ("hidserv", "uxsms", "w32time"):
                self.assertIn(f'[System\\\\CurrentControlSet\\\\Services\\\\{svc}] 1796350525\n"Start"=dword:00000004', cat_sys.stdout)
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003', cat_sys.stdout)

    def test_fast_boot_sets_fontconfig_rescan_sound_beep_no_and_balloon_tips_zero(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("startup-split\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/user.reg").write_text("WINE REGISTRY Version 2\n", encoding="utf-8")
            base_img = td_p / "base_w315.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_w315.ext4"
            subprocess.run(
                [sys.executable, str(SCRIPT_PATH), "--base", str(base_img), "--output", str(out_img), "--fast-boot"],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_fc = subprocess.run(
                ["debugfs", "-R", "cat /etc/fonts/fonts.conf", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("<rescan><int>3600</int></rescan>", cat_fc.stdout)

            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("[Control Panel\\\\Sound]", cat_user.stdout)
            self.assertIn('"Beep"="no"', cat_user.stdout)
            self.assertIn('"ExtendedSounds"="no"', cat_user.stdout)
            self.assertIn('"EnableBalloonTips"="0"', cat_user.stdout)
            self.assertNotIn('"UseTakeFocus"="N"', cat_user.stdout)

    def test_fast_boot_disables_explorer_audio_aedebug_track_and_discovery_services(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("audio-probe\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/user.reg").write_text("WINE REGISTRY Version 2\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/system.reg").write_text(
                "WINE REGISTRY Version 2\n\n"
                "[System\\\\CurrentControlSet\\\\Services\\\\scardsvr] 1796350525\n"
                '"Start"=dword:00000002\n\n'
                "[System\\\\CurrentControlSet\\\\Services\\\\ssdpsrv] 1796350525\n"
                '"Start"=dword:00000002\n\n'
                "[System\\\\CurrentControlSet\\\\Services\\\\shellhwdetection] 1796350525\n"
                '"Start"=dword:00000002\n\n'
                "[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"
                '"Start"=dword:00000003\n',
                encoding="utf-8",
            )
            base_img = td_p / "base_w316.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            out_img = td_p / "out_w316.ext4"
            subprocess.run(
                [sys.executable, str(SCRIPT_PATH), "--base", str(base_img), "--output", str(out_img), "--profile", "audio-probe", "--fast-boot"],
                check=True,
                capture_output=True,
                text=True,
            )
            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            # audio-probe sets global Audio=alsa, while explorer.exe stays Audio=""
            self.assertIn('"Audio"="alsa"', cat_user.stdout)
            self.assertIn('[Software\\\\Wine\\\\AppDefaults\\\\explorer.exe\\\\Drivers]\n"Audio"=""', cat_user.stdout)
            self.assertIn('"Debugger"=""', cat_user.stdout)
            self.assertIn('"Auto"="0"', cat_user.stdout)
            self.assertIn('"Start_TrackDocs"="0"', cat_user.stdout)
            self.assertIn('"Start_TrackProgs"="0"', cat_user.stdout)
            self.assertNotIn('"UseTakeFocus"="N"', cat_user.stdout)

            cat_sys = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/system.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            for svc in ("scardsvr", "ssdpsrv", "shellhwdetection"):
                self.assertIn(f'[System\\\\CurrentControlSet\\\\Services\\\\{svc}] 1796350525\n"Start"=dword:00000004', cat_sys.stdout)
            self.assertIn('[System\\\\CurrentControlSet\\\\Services\\\\winebus] 1796350525\n"Start"=dword:00000003', cat_sys.stdout)

    def test_ensure_ext4_capacity_checks_host_headroom_and_main_cleans_up_on_base_exception(self) -> None:
        import importlib.util
        from unittest import mock

        spec = importlib.util.spec_from_file_location("prep_var_w318", SCRIPT_PATH)
        assert spec and spec.loader
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            base_img = _create_base_ext4(td_p)
            fake_usage = mock.Mock(free=1024)
            with (
                mock.patch.object(mod, "inspect_ext4_free_space", return_value={"freeBytesInsideImage": 0}),
                mock.patch.object(mod.shutil, "disk_usage", return_value=fake_usage),
                mock.patch.object(mod.subprocess, "run") as run_mock,
            ):
                with self.assertRaises(RuntimeError) as ctx:
                    mod.ensure_ext4_capacity(base_img, 16 * 1024 * 1024)
                self.assertIn("Insufficient host disk space", str(ctx.exception))
                run_mock.assert_not_called()

        src = SCRIPT_PATH.read_text(encoding="utf-8")
        self.assertIn("except BaseException:\n        if wrote_out_image:\n            out_path.unlink(missing_ok=True)", src)
        idx_wrote = src.index("wrote_out_image = True")
        idx_cp = src.index('subprocess.run(["cp", "--reflink=auto"')
        self.assertLess(idx_wrote, idx_cp)

    def test_fast_boot_disables_winedbg_exe_and_cleans_up_prep_variant_tmpdir(self) -> None:
        import os

        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            seed_dir = td_p / "seed"
            (seed_dir / "etc").mkdir(parents=True, exist_ok=True)
            (seed_dir / "tmp/wineprefix/drive_c/windows/system32").mkdir(parents=True, exist_ok=True)
            (seed_dir / "etc/dxvk-runner-profile").write_text("startup-split\n", encoding="utf-8")
            (seed_dir / "tmp/wineprefix/user.reg").write_text("WINE REGISTRY Version 2\n", encoding="utf-8")
            base_img = td_p / "base_w322.ext4"
            subprocess.run(
                ["mke2fs", "-t", "ext4", "-O", "^metadata_csum", "-E", "root_owner=0:0", "-d", str(seed_dir), "-m", "0", "-F", str(base_img), "8M"],
                check=True,
                capture_output=True,
                text=True,
            )
            isolated_tmp = td_p / "isolated_tmp"
            isolated_tmp.mkdir()
            env = dict(os.environ)
            env["TMPDIR"] = str(isolated_tmp)
            out_img = td_p / "out_w322.ext4"
            subprocess.run(
                [sys.executable, str(SCRIPT_PATH), "--base", str(base_img), "--output", str(out_img), "--fast-boot"],
                check=True,
                capture_output=True,
                text=True,
                env=env,
            )
            self.assertEqual(list(isolated_tmp.iterdir()), [])
            cat_user = subprocess.run(
                ["debugfs", "-R", "cat /tmp/wineprefix/user.reg", str(out_img)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn('"winedbg.exe"=""', cat_user.stdout)
            self.assertIn('"winemenubuilder.exe"=""', cat_user.stdout)
            self.assertNotIn('"UseTakeFocus"="N"', cat_user.stdout)


if __name__ == "__main__":
    unittest.main()
