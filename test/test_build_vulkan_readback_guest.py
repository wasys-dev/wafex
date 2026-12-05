# SPDX-License-Identifier: MIT
import importlib.util
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_ROOT / "scripts" / "build-vulkan-readback-guest.py"
SPEC = importlib.util.spec_from_file_location("build_vulkan_readback_guest", SCRIPT)
assert SPEC is not None and SPEC.loader is not None
MOD = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MOD)


def run_builder(*args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [sys.executable, str(SCRIPT), *args],
        text=True,
        capture_output=True,
        env=env,
    )


MINIMAL_FIXTURE_C = r"""/* SPDX-License-Identifier: MIT */
#include <dlfcn.h>
#include <stdio.h>

int main(void) {
  void* sym = dlsym(RTLD_DEFAULT, "printf");
  printf("VK_READBACK_TEST_READY sym=%d\n", sym != NULL ? 1 : 0);
  return 0;
}
"""


class BuildVulkanReadbackGuestTests(unittest.TestCase):
    def test_dry_run_and_manifest_output(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            src_path = tmp_path / "readback_guest.c"
            src_path.write_text(MINIMAL_FIXTURE_C, encoding="utf-8")
            out_elf = tmp_path / "readback_guest"
            manifest_path = tmp_path / "manifest.json"

            res = run_builder(
                "--source", str(src_path),
                "--output", str(out_elf),
                "--manifest-out", str(manifest_path),
                "--dry-run",
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            self.assertFalse(out_elf.exists())
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            self.assertTrue(manifest["ok"])
            self.assertTrue(manifest["dryRun"])
            self.assertEqual(manifest["format"], "ELF64")
            self.assertEqual(manifest["machine"], "X86_64")
            self.assertEqual(manifest["source"], str(src_path.resolve()))
            self.assertEqual(manifest["output"], str(out_elf.resolve()))
            self.assertEqual(manifest["sizeBytes"], 0)
            self.assertIsNone(manifest["sha256"])

    def test_rejects_invalid_paths_and_missing_cc(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            src_path = tmp_path / "readback_guest.c"
            src_path.write_text(MINIMAL_FIXTURE_C, encoding="utf-8")

            res_missing_src = run_builder("--source", str(tmp_path / "missing.c"), "--dry-run")
            self.assertNotEqual(res_missing_src.returncode, 0)

            res_dir_out = run_builder("--source", str(src_path), "--output", str(tmp_path), "--dry-run")
            self.assertNotEqual(res_dir_out.returncode, 0)
            self.assertIn("--output must not be a directory", res_dir_out.stderr)

            same_path = str(tmp_path / "same")
            res_collide = run_builder(
                "--source", str(src_path),
                "--output", same_path,
                "--manifest-out", same_path,
                "--dry-run",
            )
            self.assertNotEqual(res_collide.returncode, 0)
            self.assertIn("--manifest-out must differ from --output", res_collide.stderr)

            env = dict(os.environ)
            env["CC"] = str(tmp_path / "nonexistent-gcc")
            res_bad_cc = run_builder("--source", str(src_path), "--output", str(tmp_path / "out"), env=env)
            self.assertNotEqual(res_bad_cc.returncode, 0)
            self.assertIn("C compiler not found or not executable", res_bad_cc.stderr)

    def test_verify_elf64_x86_64_header(self) -> None:
        def make_elf(ei_class: int, machine: int) -> bytes:
            buf = bytearray(24)
            buf[0:4] = b"\x7fELF"
            buf[4] = ei_class
            buf[18:20] = machine.to_bytes(2, "little")
            return bytes(buf)

        MOD.verify_elf64_x86_64_header(make_elf(2, 0x003E))
        with self.assertRaisesRegex(RuntimeError, "missing \\\\x7fELF magic"):
            MOD.verify_elf64_x86_64_header(b"MZ\x00\x00" + b"\x00" * 20)
        with self.assertRaisesRegex(RuntimeError, "Expected ELF64 class"):
            MOD.verify_elf64_x86_64_header(make_elf(1, 0x003E))
        with self.assertRaisesRegex(RuntimeError, "Expected EM_X86_64"):
            MOD.verify_elf64_x86_64_header(make_elf(2, 0x00B7))

    def test_compiles_minimal_c_fixture_to_x86_64_elf(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            src_path = tmp_path / "readback_guest.c"
            src_path.write_text(MINIMAL_FIXTURE_C, encoding="utf-8")
            out_elf = tmp_path / "readback_guest"
            manifest_path = tmp_path / "manifest.json"

            res = run_builder(
                "--source", str(src_path),
                "--output", str(out_elf),
                "--manifest-out", str(manifest_path),
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            self.assertTrue(out_elf.is_file())
            elf_bytes = out_elf.read_bytes()
            MOD.verify_elf64_x86_64_header(elf_bytes)

            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            self.assertTrue(manifest["ok"])
            self.assertFalse(manifest["dryRun"])
            self.assertEqual(manifest["sizeBytes"], len(elf_bytes))
            self.assertIsNotNone(manifest["sha256"])


if __name__ == "__main__":
    unittest.main()
