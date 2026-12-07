import importlib.util
import json
import os
from pathlib import Path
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


ARENA_MOD = _load_module("build_private_code_arena_runtime", "scripts/build-private-code-arena-runtime.py")
ASSEMBLE_MOD = _load_module("assemble_wine_rootfs", "scripts/assemble-wine-rootfs.py")


class Wave364ScriptsPerfAndAuditTests(unittest.TestCase):
    def test_arena_atomic_write_text_replaces_and_cleans_up_on_error(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            target = tmp / "nested" / "manifest.json"
            with mock.patch.object(ARENA_MOD.os, "replace", wraps=ARENA_MOD.os.replace) as mock_rep:
                ARENA_MOD._atomic_write_text(target, '{"codeCacheSynced": true}\n')
            mock_rep.assert_called_once()
            self.assertEqual(json.loads(target.read_text(encoding="utf-8")), {"codeCacheSynced": True})
            self.assertFalse(any(p.name.startswith(".manifest.json.tmp.") for p in target.parent.iterdir()))

            with mock.patch.object(ARENA_MOD.os, "replace", side_effect=OSError("disk full")):
                with self.assertRaises(OSError):
                    ARENA_MOD._atomic_write_text(tmp / "nested" / "fail.json", "{}\n")
            self.assertFalse(any(p.name.startswith(".fail.json.tmp.") for p in target.parent.iterdir()))

    def test_assemble_wow64_pe_honors_tmpdir_env(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            custom_tmpdir = tmp / "wow64-tmpdir"
            rootfs = tmp / "rootfs"
            debs = tmp / "debs"
            rootfs.mkdir()
            debs.mkdir()

            seen_dirs: list[str | None] = []
            real_td = tempfile.TemporaryDirectory

            def _spy_td(*args, **kwargs):
                seen_dirs.append(kwargs.get("dir"))
                return real_td(*args, **kwargs)

            with mock.patch.dict(os.environ, {"TMPDIR": str(custom_tmpdir)}), \
                 mock.patch.object(ASSEMBLE_MOD.tempfile, "TemporaryDirectory", side_effect=_spy_td):
                staged = ASSEMBLE_MOD.stage_wow64_pe(rootfs, debs, download_apt=False)

            self.assertEqual(staged, [])
            self.assertTrue(custom_tmpdir.is_dir())
            self.assertEqual(seen_dirs, [str(custom_tmpdir)])


if __name__ == "__main__":
    unittest.main()
