#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Regression tests for scripts/compile-sdk-tu.py using mock tools only."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "scripts" / "compile-sdk-tu.py"


class CompileSDKTuTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory(prefix="test-compile-sdk-tu-")
        self.root = Path(self.temporary.name)
        self.build = self.root / "build"
        self.build.mkdir()
        self.template = self.root / "borrowed-template.cpp"
        self.template.write_text("template source\n", encoding="utf-8")
        self.source = self.root / "canonical-source.cpp"
        self.source.write_text("canonical source payload\n", encoding="utf-8")
        self.output = self.root / "published.o"
        self.metadata = self.root / "published.o.metadata.json"
        self.capture = self.root / "compiler-argv.json"
        self.runner_capture = self.root / "runner-argv.json"
        self.nm_capture = self.root / "nm-argv.json"
        self.compiler = self.root / "mock-compiler"
        self.runner = self.root / "mock-runner"
        self.nm = self.root / "mock-nm"

        self._write_executable(
            self.compiler,
            """#!/usr/bin/env python3
import json, os, pathlib, sys
args = sys.argv[1:]
pathlib.Path(os.environ['COMPILER_CAPTURE']).write_text(json.dumps(args), encoding='utf-8')
if int(os.environ.get('FAKE_COMPILER_EXIT', '0')):
    raise SystemExit(int(os.environ['FAKE_COMPILER_EXIT']))
source = pathlib.Path(args[args.index('-c') + 1])
output = pathlib.Path(args[args.index('-o') + 1])
output.write_bytes(b'mock-object:' + source.read_bytes())
""",
        )
        self._write_executable(
            self.runner,
            """#!/usr/bin/env python3
import json, os, pathlib, subprocess, sys
args = sys.argv[1:]
pathlib.Path(os.environ['RUNNER_CAPTURE']).write_text(json.dumps(args), encoding='utf-8')
compiler = os.environ['REAL_MOCK_COMPILER']
result = subprocess.run([compiler, *args[1:]], check=False)
raise SystemExit(result.returncode)
""",
        )
        self._write_executable(
            self.nm,
            """#!/usr/bin/env python3
import json, os, pathlib, sys
pathlib.Path(os.environ['NM_CAPTURE']).write_text(json.dumps(sys.argv[1:]), encoding='utf-8')
print(os.environ.get('FAKE_NM_OUTPUT', '0000000000000000 T required_function'))
""",
        )

        self.mirror_include = self.root / "mirror" / "FEXCore" / "include"
        self.mirror_include.mkdir(parents=True)
        self.real_include = self.root / "canonical" / "FEXCore" / "include"
        self.real_include.mkdir(parents=True)
        self.generated_include = self.build / "include"
        self.generated_include.mkdir()
        self.old_compile_object = self.build / "old-template.o"
        self.depfile = self.build / "old-template.d"

        command = [
            "ccache",
            "/task-store/toolchain/mock-clang++",
            f"-I{self.mirror_include}",
            "-I",
            str(self.generated_include),
            "-std=c++20",
            "-MD",
            "-MT",
            "old-target",
            "-MF",
            str(self.depfile),
            "-c",
            str(self.template),
            "-o",
            str(self.old_compile_object),
        ]
        database = [
            {
                "directory": str(self.build),
                "file": str(self.template),
                "command": shlex.join(command),
            }
        ]
        (self.build / "compile_commands.json").write_text(json.dumps(database), encoding="utf-8")

    def tearDown(self) -> None:
        self.temporary.cleanup()

    @staticmethod
    def _write_executable(path: Path, contents: str) -> None:
        path.write_text(contents, encoding="utf-8")
        path.chmod(0o755)

    def _environment(self, **updates: str) -> dict[str, str]:
        result = os.environ.copy()
        result.update(
            {
                "COMPILER_CAPTURE": str(self.capture),
                "RUNNER_CAPTURE": str(self.runner_capture),
                "NM_CAPTURE": str(self.nm_capture),
                "REAL_MOCK_COMPILER": str(self.compiler),
                "FAKE_COMPILER_EXIT": "0",
                "FAKE_NM_OUTPUT": "0000000000000000 T required_function",
            }
        )
        result.update(updates)
        return result

    def _run_tool(self, *extra: str, **env: str) -> subprocess.CompletedProcess[str]:
        args = [
            sys.executable,
            str(SCRIPT),
            "--build-dir",
            str(self.build),
            "--source",
            str(self.source),
            "--template",
            str(self.template),
            "--output",
            str(self.output),
            "--runner",
            str(self.runner),
            "--nm",
            str(self.nm),
            "--require-definition",
            "required_function",
            "--map-root",
            str(self.root / "mirror"),
            str(self.root / "canonical"),
            *extra,
        ]
        return subprocess.run(args, check=False, capture_output=True, text=True, env=self._environment(**env))

    def test_compiles_canonical_source_and_maps_only_include_prefixes(self) -> None:
        self.output.write_bytes(b"old object")
        result = self._run_tool()
        self.assertEqual(result.returncode, 0, result.stderr)

        compiler_argv = json.loads(self.capture.read_text(encoding="utf-8"))
        runner_argv = json.loads(self.runner_capture.read_text(encoding="utf-8"))
        nm_argv = json.loads(self.nm_capture.read_text(encoding="utf-8"))
        self.assertEqual(compiler_argv[compiler_argv.index("-c") + 1], str(self.source))
        self.assertIn(f"-I{self.real_include}", compiler_argv)
        self.assertEqual(compiler_argv[compiler_argv.index("-I") + 1], str(self.generated_include))
        self.assertNotIn("ccache", runner_argv)
        self.assertFalse(any(value in {"-MD", "-MMD", "-MF", "-MT", "-MQ"} for value in runner_argv))
        self.assertNotEqual(compiler_argv[compiler_argv.index("-o") + 1], str(self.output))
        self.assertEqual(nm_argv[-1], compiler_argv[compiler_argv.index("-o") + 1])
        self.assertEqual(self.output.read_bytes(), b"mock-object:" + self.source.read_bytes())

        metadata = json.loads(self.metadata.read_text(encoding="utf-8"))
        database = (self.build / "compile_commands.json").read_bytes()
        self.assertEqual(metadata["source"], str(self.source))
        self.assertEqual(metadata["source_sha256"], hashlib.sha256(self.source.read_bytes()).hexdigest())
        self.assertEqual(metadata["object_sha256"], hashlib.sha256(self.output.read_bytes()).hexdigest())
        self.assertEqual(metadata["compile_commands_sha256"], hashlib.sha256(database).hexdigest())

    def test_missing_exact_definition_does_not_replace_old_object_or_metadata(self) -> None:
        self.output.write_bytes(b"previous object")
        self.metadata.write_text("previous metadata\n", encoding="utf-8")
        result = self._run_tool(FAKE_NM_OUTPUT="0000000000000000 T another_function")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("required defined symbol", result.stderr)
        self.assertEqual(self.output.read_bytes(), b"previous object")
        self.assertEqual(self.metadata.read_text(encoding="utf-8"), "previous metadata\n")

    def test_undefined_only_symbol_is_not_a_definition(self) -> None:
        self.output.write_bytes(b"previous object")
        result = self._run_tool(FAKE_NM_OUTPUT="                 U required_function")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("required defined symbol", result.stderr)
        self.assertEqual(self.output.read_bytes(), b"previous object")

    def test_compiler_failure_does_not_replace_old_object_or_metadata(self) -> None:
        self.output.write_bytes(b"previous object")
        self.metadata.write_text("previous metadata\n", encoding="utf-8")
        result = self._run_tool(FAKE_COMPILER_EXIT="23")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("compiler failed", result.stderr)
        self.assertNotIn("/task-store/toolchain", result.stderr)
        self.assertEqual(self.output.read_bytes(), b"previous object")
        self.assertEqual(self.metadata.read_text(encoding="utf-8"), "previous metadata\n")

    def test_rejects_invalid_cli_arguments_and_map_root_edge_cases(self) -> None:
        # Empty / whitespace / duplicate --require-definition
        bad_sym = self._run_tool("--require-definition", "")
        self.assertNotEqual(bad_sym.returncode, 0)
        self.assertIn("non-empty", bad_sym.stderr)

        dup_sym = self._run_tool("--require-definition", "required_function")
        self.assertNotEqual(dup_sym.returncode, 0)
        self.assertIn("must not be repeated", dup_sym.stderr)

        # --map-root rejecting filesystem root and duplicate source prefixes
        root_map = self._run_tool("--map-root", "/", str(self.root / "canonical"))
        self.assertNotEqual(root_map.returncode, 0)
        self.assertIn("filesystem root", root_map.stderr)

        dup_map = self._run_tool("--map-root", str(self.root / "mirror"), str(self.root / "canonical"))
        self.assertNotEqual(dup_map.returncode, 0)
        self.assertIn("duplicate map-root", dup_map.stderr)

        # --output pointing at an existing directory must fail before running compiler
        out_dir = self.root / "out-dir"
        out_dir.mkdir()
        args = [
            sys.executable,
            str(SCRIPT),
            "--build-dir",
            str(self.build),
            "--source",
            str(self.source),
            "--template",
            str(self.template),
            "--output",
            str(out_dir),
            "--nm",
            str(self.nm),
        ]
        res_dir = subprocess.run(args, check=False, capture_output=True, text=True, env=self._environment())
        self.assertNotEqual(res_dir.returncode, 0)
        self.assertIn("must not be a directory", res_dir.stderr)
        self.assertFalse(self.capture.exists())


if __name__ == "__main__":
    unittest.main()
