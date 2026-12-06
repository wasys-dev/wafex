#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

import importlib.util
from pathlib import Path
import struct
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent


def _load_module(name: str, rel_path: str):
    spec = importlib.util.spec_from_file_location(name, REPO_ROOT / rel_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _make_xwd(width: int, height: int, bpp: int, bytes_per_line: int, pixel_bytes: bytes) -> bytes:
    fields = [0] * 25
    fields[0] = 100
    fields[1] = 7
    fields[4] = width
    fields[5] = height
    fields[7] = 0
    fields[11] = bpp
    fields[12] = bytes_per_line
    fields[19] = 0
    return struct.pack(">25I", *fields) + pixel_bytes


class Wave341ToolsTest(unittest.TestCase):
    def test_xwd_rejects_non_byte_aligned_bpp(self) -> None:
        cube = _load_module("verify_cube_pixels", "scripts/verify-cube-pixels.py")
        tri = _load_module("verify_triangle_pixels", "scripts/verify-triangle-pixels.py")
        bad = _make_xwd(2, 2, 25, 8, b"\x00" * 16)
        with self.assertRaises(ValueError):
            cube.load_xwd_rgb(bad)
        with self.assertRaises(ValueError):
            tri.load_xwd_rgb(bad)

    def test_cube_xwd_allows_unpadded_final_row(self) -> None:
        cube = _load_module("verify_cube_pixels", "scripts/verify-cube-pixels.py")
        # width=2, bpp=24 (step=3), bytes_per_line=8: row 0 takes 8 bytes, row 1 needs only 6 bytes.
        raw_pixels = b"\x01\x02\x03\x04\x05\x06\x00\x00" + b"\x07\x08\x09\x0a\x0b\x0c"
        xwd = _make_xwd(2, 2, 24, 8, raw_pixels)
        w, h, rgb = cube.load_xwd_rgb(xwd)
        self.assertEqual((w, h), (2, 2))
        self.assertEqual(len(rgb), 12)


if __name__ == "__main__":
    unittest.main()
