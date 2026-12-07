import importlib.util
import io
import json
import os
from contextlib import redirect_stdout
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


PREP_MOD = _load_module("prepare_acceptance_variant", "scripts/prepare-acceptance-variant.py")
WOW64_MOD = _load_module("build_wow64_probe", "scripts/build-wow64-probe.py")
SPLIT_MOD = _load_module("build_startup_split_probe", "scripts/build-startup-split-probe.py")
SUM_MOD = _load_module("summarize_acceptance_runs", "scripts/summarize-acceptance-runs.py")


class Wave363ScriptsPerfAndAuditTests(unittest.TestCase):
    def test_prepare_variant_honors_tmpdir_and_cleans_up_on_interrupt(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            custom_tmpdir = tmp / "custom-tmpdir"
            base_img = tmp / "base.ext4"
            out_img = tmp / "out.ext4"
            base_img.write_bytes(b"\x00" * 4096)

            seen_dirs: list[str | None] = []
            real_mkdtemp = tempfile.mkdtemp

            def _spy_mkdtemp(*args, **kwargs):
                seen_dirs.append(kwargs.get("dir"))
                return real_mkdtemp(*args, **kwargs)

            argv = [
                "prepare-acceptance-variant.py",
                "--base",
                str(base_img),
                "--output",
                str(out_img),
                "--profile",
                "d3d9-triangle",
                "--dry-run",
            ]
            out_buf = io.StringIO()
            with mock.patch.dict(os.environ, {"TMPDIR": str(custom_tmpdir)}), \
                 mock.patch.object(PREP_MOD.tempfile, "mkdtemp", side_effect=_spy_mkdtemp), \
                 mock.patch.object(PREP_MOD, "find_debugfs", return_value="/sbin/debugfs"), \
                 mock.patch.object(PREP_MOD, "ext4_path_exists", return_value=True), \
                 mock.patch.object(sys, "argv", argv), \
                 redirect_stdout(out_buf):
                PREP_MOD.main()

            self.assertTrue(custom_tmpdir.is_dir())
            self.assertEqual(seen_dirs, [str(custom_tmpdir)])
            self.assertEqual(list(custom_tmpdir.glob("prep-variant-*")), [])

        accept_src = (REPO_ROOT / "scripts/run-chrome-dxvk-acceptance.py").read_text(encoding="utf-8")
        self.assertIn("signal.signal(signal.SIGTERM, _handle_sigterm)", accept_src)
        self.assertIn("signal.signal(signal.SIGTERM, prev_sigterm)", accept_src)

    def test_wow64_and_startup_split_and_summarize_write_atomically(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)

            # 1) build-wow64-probe.py --dry-run
            w_out = tmp / "wow64" / "wow64_probe.exe"
            w_man = tmp / "wow64" / "manifest.json"
            with mock.patch.object(WOW64_MOD.os, "replace", wraps=WOW64_MOD.os.replace) as mock_rep, \
                 mock.patch.object(
                     sys,
                     "argv",
                     ["build-wow64-probe.py", "--output", str(w_out), "--manifest-out", str(w_man), "--dry-run"],
                 ):
                WOW64_MOD.main()
            mock_rep.assert_called_once()
            self.assertTrue(w_man.is_file())
            self.assertFalse(any(p.name.startswith(".manifest.json.tmp.") for p in w_man.parent.iterdir()))

            # 2) build-startup-split-probe.py --dry-run
            s_dir = tmp / "split"
            s_man = s_dir / "manifest.json"
            with mock.patch.object(SPLIT_MOD.os, "replace", wraps=SPLIT_MOD.os.replace) as mock_rep_s, \
                 mock.patch.object(
                     sys,
                     "argv",
                     [
                         "build-startup-split-probe.py",
                         "--noop-output",
                         str(s_dir / "pe_noop.exe"),
                         "--win-output",
                         str(s_dir / "pe_win.exe"),
                         "--manifest-out",
                         str(s_man),
                         "--dry-run",
                     ],
                 ):
                out_s = io.StringIO()
                with redirect_stdout(out_s):
                    SPLIT_MOD.main()
            mock_rep_s.assert_called_once()
            self.assertTrue(s_man.is_file())
            self.assertFalse(any(p.name.startswith(".manifest.json.tmp.") for p in s_man.parent.iterdir()))

            # 3) summarize-acceptance-runs.py _atomic_write_text
            sum_out = tmp / "sum" / "out.json"
            with mock.patch.object(SUM_MOD.os, "replace", wraps=SUM_MOD.os.replace) as mock_rep_sum:
                SUM_MOD._atomic_write_text(sum_out, '{"ok": true}\n')
            mock_rep_sum.assert_called_once()
            self.assertEqual(json.loads(sum_out.read_text(encoding="utf-8")), {"ok": True})

            with mock.patch.object(SUM_MOD.os, "replace", side_effect=OSError("disk full")):
                with self.assertRaises(OSError):
                    SUM_MOD._atomic_write_text(tmp / "sum" / "fail.json", "{}\n")
            self.assertFalse(any(p.name.startswith(".fail.json.tmp.") for p in (tmp / "sum").iterdir()))


if __name__ == "__main__":
    unittest.main()
