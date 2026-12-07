import importlib.util
import json
from pathlib import Path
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


ACCEPT_MOD = _load_module("run_chrome_dxvk_acceptance", "scripts/run-chrome-dxvk-acceptance.py")


class Wave362MatrixHardeningTests(unittest.TestCase):
    def test_packed_appends_surfaced_in_code_cache_summary_and_table(self) -> None:
        cc_sum = ACCEPT_MOD.summarize_code_cache_stats(
            {
                "hits": 120,
                "misses": 10,
                "entries": 29000,
                "hostHydrateStats": {
                    "packedRebuilds": 1,
                    "packedAppends": 4,
                    "compiledModuleShares": 3,
                },
            }
        )
        self.assertIsNotNone(cc_sum)
        assert cc_sum is not None
        self.assertEqual(cc_sum["packedRebuilds"], 1)
        self.assertEqual(cc_sum["packedAppends"], 4)

        table_with_cc = ACCEPT_MOD.format_acceptance_table(
            {
                "ok": True,
                "profile": "d3d11-scene",
                "mode": "dxvk",
                "codeCacheSummary": cc_sum,
                "rounds": [],
                "failures": [],
            }
        )
        self.assertIn("packed_rebuilds=1", table_with_cc)
        self.assertIn("packed_appends=4", table_with_cc)

        table_fallback = ACCEPT_MOD.format_acceptance_table(
            {
                "ok": True,
                "profile": "d3d11-scene",
                "mode": "dxvk",
                "hostHydrateStats": {"packedRebuilds": 2, "packedAppends": 5},
                "rounds": [],
                "failures": [],
            }
        )
        self.assertIn("packed_rebuilds=2", table_fallback)
        self.assertIn("packed_appends=5", table_fallback)

    def test_pe_builders_write_manifests_atomically_on_dry_run(self) -> None:
        builders = (
            ("build_d3d11_triangle", "scripts/build-d3d11-triangle.py", "tri.exe"),
            ("build_d3d11_cube", "scripts/build-d3d11-cube.py", "cube.exe"),
            ("build_d3d11_scene", "scripts/build-d3d11-scene.py", "scene.exe"),
            ("build_d3d11_minigame", "scripts/build-d3d11-minigame.py", "minigame.exe"),
            ("build_audio_probe", "scripts/build-audio-probe.py", "audio.exe"),
            ("build_input_probe", "scripts/build-input-probe.py", "input.exe"),
        )
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            for mod_name, rel_path, exe_name in builders:
                mod = _load_module(mod_name, rel_path)
                out_exe = tmp / mod_name / exe_name
                manifest_out = tmp / mod_name / "manifest.json"
                argv = [
                    rel_path,
                    "--output",
                    str(out_exe),
                    "--manifest-out",
                    str(manifest_out),
                    "--dry-run",
                ]
                with mock.patch.object(mod.os, "replace", wraps=mod.os.replace) as mock_replace, \
                     mock.patch.object(sys, "argv", argv):
                    mod.main()
                mock_replace.assert_called_once()
                self.assertTrue(manifest_out.is_file(), msg=f"missing manifest for {rel_path}")
                parsed = json.loads(manifest_out.read_text(encoding="utf-8"))
                self.assertIsInstance(parsed, dict)
                self.assertFalse(
                    any(p.name.startswith(".manifest.json.tmp.") for p in manifest_out.parent.iterdir())
                )

                # Verify temp file cleanup when os.replace fails
                fail_manifest = tmp / mod_name / "fail_manifest.json"
                argv_fail = [
                    rel_path,
                    "--output",
                    str(out_exe),
                    "--manifest-out",
                    str(fail_manifest),
                    "--dry-run",
                ]
                with mock.patch.object(mod.os, "replace", side_effect=OSError("disk full")), \
                     mock.patch.object(sys, "argv", argv_fail):
                    with self.assertRaises(OSError):
                        mod.main()
                self.assertFalse(
                    any(p.name.startswith(".fail_manifest.json.tmp.") for p in fail_manifest.parent.iterdir())
                )


if __name__ == "__main__":
    unittest.main()
