import importlib.util
import json
import os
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


CUBE9_MOD = _load_module("build_d3d9_cube", "scripts/build-d3d9-cube.py")
LINK_MOD = _load_module("link_thunk_host_reference", "scripts/link-thunk-host-reference.py")


class Wave366ScriptsAuditTests(unittest.TestCase):
    def test_build_d3d9_cube_honors_tmpdir_and_writes_manifest_atomically(self) -> None:
        cube_src = (REPO_ROOT / "scripts/build-d3d9-cube.py").read_text(encoding="utf-8")
        self.assertIn('os.environ.get("TMPDIR")', cube_src)
        self.assertIn('TemporaryDirectory(prefix="d3d9-cube-", dir=env_tmpdir or None)', cube_src)

        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            out_exe = tmp / "out" / "d3d9_cube.exe"
            manifest_out = tmp / "out" / "manifest.json"

            argv = [
                "build-d3d9-cube.py",
                "--output",
                str(out_exe),
                "--manifest-out",
                str(manifest_out),
                "--dry-run",
            ]
            with mock.patch.object(CUBE9_MOD.os, "replace", wraps=CUBE9_MOD.os.replace) as mock_rep, \
                 mock.patch.object(sys, "argv", argv):
                CUBE9_MOD.main()

            mock_rep.assert_called_once()
            self.assertTrue(manifest_out.is_file())
            self.assertFalse(any(p.name.startswith(".manifest.json.tmp.") for p in manifest_out.parent.iterdir()))

            with mock.patch.object(CUBE9_MOD.os, "replace", side_effect=OSError("disk full")), \
                 mock.patch.object(
                     sys,
                     "argv",
                     [
                         "build-d3d9-cube.py",
                         "--output",
                         str(out_exe),
                         "--manifest-out",
                         str(tmp / "out" / "fail.json"),
                         "--dry-run",
                     ],
                 ):
                with self.assertRaises(OSError):
                    CUBE9_MOD.main()
            self.assertFalse(any(p.name.startswith(".fail.json.tmp.") for p in manifest_out.parent.iterdir()))

    def test_replay_linux_bundle_uses_tmpdir_and_link_thunk_atomic_write(self) -> None:
        replay_src = (REPO_ROOT / "scripts/replay-linux-bundle.py").read_text(encoding="utf-8")
        self.assertNotIn('dir="/tmp"', replay_src)
        self.assertIn('os.environ.get("TMPDIR")', replay_src)

        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            report_path = tmp / "nested" / "report.json"
            with mock.patch.object(LINK_MOD.os, "replace", wraps=LINK_MOD.os.replace) as mock_rep:
                LINK_MOD._atomic_write_text(report_path, '{"ok": true}\n')
            mock_rep.assert_called_once()
            self.assertEqual(json.loads(report_path.read_text(encoding="utf-8")), {"ok": True})


if __name__ == "__main__":
    unittest.main()
