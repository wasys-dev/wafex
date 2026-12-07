#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import importlib.util
import pathlib
import unittest

SCRIPTS_DIR = pathlib.Path(__file__).resolve().parent.parent / "scripts"


def load_module(name: str, filename: str):
    spec = importlib.util.spec_from_file_location(name, SCRIPTS_DIR / filename)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestW343D3D11(unittest.TestCase):
    def test_verify_pe64_header_rejects_corrupt_inputs(self):
        tri = load_module("build_d3d11_triangle", "build-d3d11-triangle.py")
        with self.assertRaises(RuntimeError):
            tri.verify_pe64_header(b"not-pe")
        bad = bytearray(0x100)
        bad[0:2] = b"MZ"
        bad[0x3C:0x40] = (0x80).to_bytes(4, "little")
        bad[0x80:0x84] = b"PE\x00\x00"
        bad[0x84:0x86] = (0x8664).to_bytes(2, "little")
        bad[0x80 + 24 : 0x80 + 26] = (0x020B).to_bytes(2, "little")
        bad[0x80 + 92 : 0x80 + 94] = (2).to_bytes(2, "little")
        with self.assertRaises(RuntimeError):
            tri.verify_pe64_header(bytes(bad), expected_subsystem=3)
        tri.verify_pe64_header(bytes(bad), expected_subsystem=2)


if __name__ == "__main__":
    unittest.main()
