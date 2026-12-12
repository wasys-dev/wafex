#!/usr/bin/env python3
# SPDX-License-Identifier: MIT

import argparse
import importlib.util
from pathlib import Path
import sys
import tempfile
import unittest


REPO_ROOT = Path(__file__).resolve().parent.parent
if str(REPO_ROOT / "scripts") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "scripts"))


def _load_module(name: str, rel_path: str):
    spec = importlib.util.spec_from_file_location(name, REPO_ROOT / rel_path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class Wave343SdkTest(unittest.TestCase):
    def test_compile_sdk_tu_rejects_bad_flags_and_missing_c_input(self) -> None:
        mod = _load_module("compile_sdk_tu", "scripts/compile-sdk-tu.py")
        with self.assertRaises(mod.ToolError):
            mod.validate_compile_input(["clang++", "-c", "-o", "out.o"], Path("/tmp"), Path("/tmp/a.cpp"))
        with self.assertRaises(mod.ToolError):
            mod.remove_depfile_flags(["clang++", "-MF"])

    def test_link_thunk_host_reference_validates_data_imports_and_wasm(self) -> None:
        mod = _load_module("link_thunk_host_reference", "scripts/link-thunk-host-reference.py")
        with self.assertRaises(SystemExit):
            mod.validate_data_import_name("#comment")
        with self.assertRaises(SystemExit):
            mod.validate_data_import_name(" leading_space")
        with tempfile.TemporaryDirectory() as tmp:
            bad_wasm = Path(tmp) / "bad.wasm"
            bad_wasm.write_bytes(b"not-wasm")
            with self.assertRaises(SystemExit):
                mod.wasm_export_kinds(bad_wasm)

    def test_replay_linux_bundle_validates_cpu_and_timeout_bounds(self) -> None:
        mod = _load_module("replay_linux_bundle", "scripts/replay-linux-bundle.py")
        self.assertEqual(mod.cpu_count("004"), "4")
        self.assertEqual(mod.timeout_seconds("86400"), "86400")
        with self.assertRaises(argparse.ArgumentTypeError):
            mod.cpu_count("0")
        with self.assertRaises(argparse.ArgumentTypeError):
            mod.timeout_seconds("86401")

    def test_replay_accepts_the_node_and_runner_outputs_used_by_the_sdk(self) -> None:
        mod = _load_module("replay_linux_bundle", "scripts/replay-linux-bundle.py")
        prefix = "/nix/store/" + "1" * 32 + "-"
        node = prefix + "nodejs-slim-24.18.0/bin/node"
        runner = prefix + "vm-test-runner/run-test.js"
        self.assertTrue(mod.NODE_OUTPUT.fullmatch(node))
        self.assertTrue(mod.RUNNER_OUTPUT.fullmatch(runner))
        for wrong in ("/tmp/bin/node", prefix + "other/bin/node", node + ".old", runner):
            self.assertFalse(mod.NODE_OUTPUT.fullmatch(wrong))
        for wrong in ("/tmp/run-test.js", runner + ".old", prefix + "other/run-test.js", node):
            self.assertFalse(mod.RUNNER_OUTPUT.fullmatch(wrong))


if __name__ == "__main__":
    unittest.main()
