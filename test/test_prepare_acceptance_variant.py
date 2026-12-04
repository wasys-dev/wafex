import importlib.util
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


if __name__ == "__main__":
    unittest.main()
