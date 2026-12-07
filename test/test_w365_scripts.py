import importlib.util
import io
import json
from contextlib import redirect_stdout
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest import mock
import zlib


REPO_ROOT = Path(__file__).resolve().parent.parent


def _load_module(name: str, rel_path: str):
    mod_path = REPO_ROOT / rel_path
    spec = importlib.util.spec_from_file_location(name, mod_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


ANALYZE_MOD = _load_module("analyze_boot_profile", "scripts/analyze-boot-profile.py")
CUBE_MOD = _load_module("verify_cube_pixels", "scripts/verify-cube-pixels.py")
TRI_MOD = _load_module("verify_triangle_pixels", "scripts/verify-triangle-pixels.py")


def _write_solid_png(path: Path, width: int, height: int, rgb: tuple[int, int, int]) -> None:
    def _chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    raw_rows = bytearray()
    row = bytes([rgb[0], rgb[1], rgb[2], 255]) * width
    for _ in range(height):
        raw_rows.append(0)
        raw_rows.extend(row)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    png = b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", zlib.compress(bytes(raw_rows))) + _chunk(b"IEND", b"")
    path.write_bytes(png)


class Wave365ScriptsAuditTests(unittest.TestCase):
    def test_analyze_boot_profile_json_out_is_atomic(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            inp = tmp / "boot.log"
            inp.write_text("", encoding="utf-8")
            out_json = tmp / "nested" / "report.json"

            with mock.patch.object(ANALYZE_MOD.os, "replace", wraps=ANALYZE_MOD.os.replace) as mock_rep:
                ANALYZE_MOD._validate_and_write_json_out(out_json, [inp], {"ok": True})
            mock_rep.assert_called_once()
            self.assertEqual(json.loads(out_json.read_text(encoding="utf-8")), {"ok": True})
            self.assertFalse(any(p.name.startswith(".report.json.tmp.") for p in out_json.parent.iterdir()))

            with mock.patch.object(ANALYZE_MOD.os, "replace", side_effect=OSError("disk full")):
                with self.assertRaises(OSError):
                    ANALYZE_MOD._validate_and_write_json_out(tmp / "nested" / "fail.json", [inp], {"ok": False})
            self.assertFalse(any(p.name.startswith(".fail.json.tmp.") for p in out_json.parent.iterdir()))

    def test_pixel_verifiers_json_out_is_atomic(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            png_path = tmp / "bg.png"
            _write_solid_png(png_path, 32, 32, (16, 32, 64))

            for mod, name in ((CUBE_MOD, "cube"), (TRI_MOD, "tri")):
                out_json = tmp / name / "report.json"
                argv = [
                    f"{name}.py",
                    str(png_path),
                    "--expect-negative",
                    "no-draw",
                    "--json-out",
                    str(out_json),
                ]
                out_buf = io.StringIO()
                with mock.patch.object(mod.os, "replace", wraps=mod.os.replace) as mock_rep, \
                     mock.patch.object(sys, "argv", argv), \
                     redirect_stdout(out_buf):
                    with self.assertRaises(SystemExit) as exc:
                        mod.main()
                    self.assertEqual(exc.exception.code, 0)
                mock_rep.assert_called_once()
                self.assertTrue(json.loads(out_json.read_text(encoding="utf-8"))["negativeMatched"])
                self.assertFalse(any(p.name.startswith(".report.json.tmp.") for p in out_json.parent.iterdir()))


if __name__ == "__main__":
    unittest.main()
