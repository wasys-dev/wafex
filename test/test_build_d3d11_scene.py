import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_PATH = Path(__file__).resolve().parent.parent / "scripts" / "build-d3d11-scene.py"


class BuildD3d11SceneTests(unittest.TestCase):
    def test_rejects_mutually_exclusive_bcn_bc3_and_invalid_ranges(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            out_exe = td_p / "scene.exe"
            for extra in (
                ["--bcn", "--bc3"],
                ["--size", "32"],
                ["--size", "8192"],
                ["--hold-ms", "-1"],
                ["--interactive-wait-ms", "-1"],
            ):
                res = subprocess.run(
                    [sys.executable, str(SCRIPT_PATH), "--output", str(out_exe), "--dry-run", *extra],
                    capture_output=True,
                    text=True,
                )
                self.assertNotEqual(res.returncode, 0, extra)

    def test_rejects_directory_output_and_manifest_collision_even_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            res_dir = subprocess.run(
                [sys.executable, str(SCRIPT_PATH), "--output", str(td_p), "--dry-run"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_dir.returncode, 0)

            out_exe = td_p / "scene.exe"
            res_col = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--output",
                    str(out_exe),
                    "--manifest-out",
                    str(out_exe),
                    "--dry-run",
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res_col.returncode, 0)

    def test_dry_run_manifests_for_no_draw_bc3_bcn_dynamic_vb_and_interactive(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_p = Path(td)
            m_bc3 = td_p / "m-bc3.json"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--output",
                    str(td_p / "scene-bc3.exe"),
                    "--no-draw",
                    "--bc3",
                    "--dynamic-vb",
                    "--interactive",
                    "--interactive-wait-ms",
                    "12345",
                    "--dry-run",
                    "--manifest-out",
                    str(m_bc3),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            d_bc3 = json.loads(m_bc3.read_text(encoding="utf-8"))
            self.assertTrue(d_bc3["dryRun"])
            self.assertTrue(d_bc3["noDraw"])
            self.assertTrue(d_bc3["useBc3"])
            self.assertFalse(d_bc3["useBcn"])
            self.assertTrue(d_bc3["dynamicVb"])
            self.assertTrue(d_bc3["interactive"])
            self.assertEqual(d_bc3["interactiveWaitMs"], 12345)
            self.assertEqual(d_bc3["textureFormat"], "DXGI_FORMAT_BC3_UNORM")
            self.assertIn("interactive", d_bc3["features"])

            m_bcn = td_p / "m-bcn.json"
            subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT_PATH),
                    "--output",
                    str(td_p / "scene-bcn.exe"),
                    "--bcn",
                    "--dry-run",
                    "--manifest-out",
                    str(m_bcn),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            d_bcn = json.loads(m_bcn.read_text(encoding="utf-8"))
            self.assertTrue(d_bcn["useBcn"])
            self.assertEqual(d_bcn["textureFormat"], "DXGI_FORMAT_BC1_UNORM")


if __name__ == "__main__":
    unittest.main()
