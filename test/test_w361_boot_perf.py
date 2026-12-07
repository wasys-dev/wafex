import base64
import importlib.util
import json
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


ACCEPT_MOD = _load_module("run_chrome_dxvk_acceptance", "scripts/run-chrome-dxvk-acceptance.py")


class Wave361BootPerfAndAuditTests(unittest.TestCase):
    def test_write_json_summary_and_round_png_are_atomic(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            json_out = tmp / "nested" / "summary.json"
            with mock.patch.object(ACCEPT_MOD.os, "replace", wraps=ACCEPT_MOD.os.replace) as mock_replace:
                ACCEPT_MOD.write_json_summary(json_out, {"ok": True, "profile": "startup-split"})
            mock_replace.assert_called_once()
            self.assertEqual(json.loads(json_out.read_text(encoding="utf-8"))["profile"], "startup-split")
            self.assertFalse(any(p.name.startswith(".summary.json.tmp.") for p in json_out.parent.iterdir()))

            png_base = tmp / "caps" / "frame.png"
            png_bytes = b"\x89PNG\r\n\x1a\n" + b"\x00" * 16
            data_url = "data:image/png;base64," + base64.b64encode(png_bytes).decode("ascii")
            with mock.patch.object(ACCEPT_MOD.os, "replace", wraps=ACCEPT_MOD.os.replace) as mock_replace_png:
                dest = ACCEPT_MOD.save_round_png_from_entry({"canvas_png_data_url": data_url}, png_base, 1)
            self.assertIsNotNone(dest)
            assert dest is not None
            mock_replace_png.assert_called_once()
            self.assertEqual(dest.read_bytes(), png_bytes)

            with mock.patch.object(ACCEPT_MOD.os, "replace", side_effect=OSError("disk full")):
                with self.assertRaises(OSError):
                    ACCEPT_MOD.write_json_summary(tmp / "fail" / "bad.json", {"ok": False})
            self.assertFalse(any(p.name.startswith(".bad.json.tmp.") for p in (tmp / "fail").iterdir()))

    def test_fast_wine_x11_disables_mscoree_and_mshtml_in_user_reg(self) -> None:
        prep_src = (REPO_ROOT / "scripts/prepare-acceptance-variant.py").read_text(encoding="utf-8")
        self.assertIn('"[Software\\\\\\\\Wine\\\\\\\\DllOverrides]", "mscoree", ""', prep_src)
        self.assertIn('"[Software\\\\\\\\Wine\\\\\\\\DllOverrides]", "mshtml", ""', prep_src)


if __name__ == "__main__":
    unittest.main()
