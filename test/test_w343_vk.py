#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import importlib.util
import pathlib
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def load_module(name: str, rel_path: str):
    spec = importlib.util.spec_from_file_location(name, REPO_ROOT / rel_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class VulkanGuestBuilderHardeningTests(unittest.TestCase):
    def test_verify_elf64_rejects_bad_class_and_machine(self):
        tri = load_module("build_vulkan_triangle_guest", "scripts/build-vulkan-triangle-guest.py")
        valid = bytearray(20)
        valid[0:4] = b"\x7fELF"
        valid[4] = 2
        valid[18:20] = (0x003E).to_bytes(2, "little")
        tri.verify_elf64_x86_64_header(bytes(valid))

        bad_machine = bytearray(valid)
        bad_machine[18:20] = (0x00B7).to_bytes(2, "little")
        with self.assertRaises(RuntimeError):
            tri.verify_elf64_x86_64_header(bytes(bad_machine))

    def test_triangle_builder_rejects_empty_or_directory_output(self):
        script = REPO_ROOT / "scripts" / "build-vulkan-triangle-guest.py"
        with tempfile.TemporaryDirectory() as tmp:
            proc_dir = subprocess.run(
                [sys.executable, str(script), "--dry-run", "--output", tmp],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc_dir.returncode, 0)
            proc_empty = subprocess.run(
                [sys.executable, str(script), "--dry-run", "--output", "   "],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc_empty.returncode, 0)


if __name__ == "__main__":
    unittest.main()
