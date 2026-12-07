import importlib.util
import io
import json
import os
from contextlib import redirect_stdout
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock


REPO_ROOT = Path(__file__).resolve().parent.parent


def _load_module(name: str, rel_path: str):
    mod_path = REPO_ROOT / rel_path
    spec = importlib.util.spec_from_file_location(name, mod_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


PREP_MOD = _load_module("prepare_acceptance_variant", "scripts/prepare-acceptance-variant.py")
ASSEMBLE_MOD = _load_module("assemble_wine_rootfs", "scripts/assemble-wine-rootfs.py")


class BootPerfAndAuditTests(unittest.TestCase):
    def test_fast_wine_x11_run_creates_ready_marker_and_skips_recheck(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            prefix = tmp / "wineprefix"
            prefix.mkdir()
            (prefix / "user.reg").write_text(
                'WINE REGISTRY Version 2\n\n[Software\\\\Wine\\\\Drivers] 1700000000\n"Graphics"="wayland"\n',
                encoding="utf-8",
            )
            script = tmp / "wine-x11-run"
            script.write_text(
                PREP_MOD.FAST_WINE_X11_RUN.replace(
                    'exec /usr/local/bin/wine-fast-run "$@"', "exit 0"
                ),
                encoding="utf-8",
            )
            script.chmod(0o755)
            env = dict(os.environ, WINEPREFIX=str(prefix))
            r1 = subprocess.run(["sh", str(script)], env=env, capture_output=True, text=True, check=False)
            self.assertEqual(r1.returncode, 0, msg=r1.stderr)
            self.assertTrue((prefix / ".fex-x11-ready").is_file())
            self.assertIn('"Graphics"="x11"', (prefix / "user.reg").read_text(encoding="utf-8"))

            # Subsequent run with broken user.reg must short-circuit via .fex-x11-ready
            (prefix / "user.reg").write_text("UNMODIFIED\n", encoding="utf-8")
            r2 = subprocess.run(["sh", str(script)], env=env, capture_output=True, text=True, check=False)
            self.assertEqual(r2.returncode, 0, msg=r2.stderr)
            self.assertEqual((prefix / "user.reg").read_text(encoding="utf-8"), "UNMODIFIED\n")

    def test_assemble_graphics_driver_sh_x11_ready_and_wayland_clear(self) -> None:
        x11_sh = ASSEMBLE_MOD._build_graphics_driver_reg_sh("x11")
        wl_sh = ASSEMBLE_MOD._build_graphics_driver_reg_sh("wayland")
        self.assertIn('! -f "$WINEPREFIX/.fex-x11-ready"', x11_sh)
        self.assertIn(': > "$WINEPREFIX/.fex-x11-ready"', x11_sh)
        self.assertIn('rm -f "$WINEPREFIX/.fex-x11-ready"', wl_sh)

    def test_prepare_variant_json_out_atomic_and_dll_overrides(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            base_img = tmp / "base.ext4"
            out_img = tmp / "out.ext4"
            json_out = tmp / "nested" / "summary.json"
            base_img.write_bytes(b"\x00" * 4096)

            argv = [
                "prepare-acceptance-variant.py",
                "--base",
                str(base_img),
                "--output",
                str(out_img),
                "--profile",
                "d3d9-triangle",
                "--fast-wine-x11",
                "--dry-run",
                "--json-out",
                str(json_out),
            ]
            out_buf = io.StringIO()
            with mock.patch.object(PREP_MOD, "find_debugfs", return_value="/sbin/debugfs"), \
                 mock.patch.object(PREP_MOD, "ext4_path_exists", return_value=False), \
                 mock.patch.object(
                     PREP_MOD,
                     "build_profile_pe",
                     return_value=(tmp / "d3d9_triangle.exe", {"profile": "d3d9-triangle"}),
                 ), \
                 mock.patch.object(PREP_MOD.os, "replace", wraps=PREP_MOD.os.replace) as mock_replace, \
                 mock.patch.object(sys, "argv", argv), \
                 redirect_stdout(out_buf):
                PREP_MOD.main()

            mock_replace.assert_called_once()
            self.assertTrue(json_out.is_file())
            parsed = json.loads(json_out.read_text(encoding="utf-8"))
            self.assertEqual(parsed["profile"], "d3d9-triangle")
            self.assertFalse(any(p.name.startswith(".summary.json.tmp.") for p in json_out.parent.iterdir()))

        # Verify fast_wine_x11 registry overrides include spoolsv/iexplore/tabtip
        prep_src = (REPO_ROOT / "scripts/prepare-acceptance-variant.py").read_text(encoding="utf-8")
        for exe in ("spoolsv.exe", "iexplore.exe", "tabtip.exe"):
            self.assertIn(f'"{exe}"', prep_src)

        runner_src = (REPO_ROOT / "scripts/dxvk-guest-runner.c").read_text(encoding="utf-8")
        self.assertIn("winebrowser.exe", runner_src)


if __name__ == "__main__":
    unittest.main()
