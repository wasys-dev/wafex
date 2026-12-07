#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Link old-SDK reference modules from the exact generated CMake commands.

This script replays the normal target's generated wasm-ld command and adapts
only the two historical SDK spelling differences: --no-undefined versus its
strict equivalent, and --export=__stack_pointer versus
--export-if-defined=__stack_pointer. It accepts either spelling exactly once,
never edits the SDK response file, and links the current build's Host.cpp.o.
The host-thunk mode requires a full runtime provider and validates its function
and data exports. The implementation-library mode links the actual
fex_thunk_test CMake command, changing only the private stack-pointer response
copy and output path. Both modes preserve the normal object inputs and record
their object/response/output hashes; neither edits the SDK response file.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import tempfile
import shutil
import subprocess


DEFAULT_BUILD = Path("/tmp/fex-host-thunks-wasm64-build")
DEFAULT_OUTPUT = Path("/tmp/fex-thunk-host-reference-main-provider")
DEFAULT_RUNNER = Path("/tmp/fex-sdk-nix-bootstrap/run-private-command")
TARGET = "fex_thunk_test-host-64"
REQUIRED_PROVIDER_EXPORTS = {
    "abort",
    "dlopen",
    "dlsym",
    "_ZdlPvm",
    "FEXWasmReadThunkArguments",
    "FEXWasmWriteThunkResult",
    "FEXWasmValidateThunkResultRange",
}
OBJECT_REL = Path(
    "ThunkLibs/HostLibs/CMakeFiles/fex_thunk_test-host-64.dir/"
    "__/libfex_thunk_test/Host.cpp.o"
)
TEST_LIBRARY_TARGET = "fex_thunk_test"
TEST_LIBRARY_OBJECT_REL = Path(
    "ThunkLibs/HostLibs/CMakeFiles/fex_thunk_test.dir/"
    "__/libfex_thunk_test/lib.cpp.o"
)


def _atomic_write_text(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=f".{path.name}.tmp.", dir=str(path.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(text)
        os.replace(tmp_path, path)
    except BaseException:
        tmp_path.unlink(missing_ok=True)
        raise


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def run(command: list[str], *, cwd: Path, capture: bool = False) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        cwd=cwd,
        check=False,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
    )


def fail(message: str) -> "NoReturn":
    raise SystemExit(f"link-thunk-host-reference: {message}")


def validate_data_import_name(name: str) -> None:
    if not name or name.startswith("#"):
        fail("data import names must be nonempty and cannot start with '#'")
    if name[0].isspace() or name[-1].isspace():
        fail(f"data import has leading or trailing whitespace: {name!r}")
    if any(character in name for character in ("\n", "\r", "\x00")):
        fail("data import name contains a line break or NUL")


def resolve_existing_path(path: Path, label: str) -> Path:
    try:
        return path.resolve(strict=True)
    except OSError as error:
        fail(f"{label} does not exist or cannot be resolved ({path}): {error}")


def final_target_command(build_dir: Path, target: str, object_rel: Path) -> list[str]:
    if shutil.which("ninja") is None:
        fail("ninja executable is required in PATH")
    result = subprocess.run(
        ["ninja", "-C", str(build_dir), "-t", "commands", target],
        check=False,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if result.returncode:
        fail(f"cannot read Ninja commands for {target}: {result.stderr.strip()}")

    candidates: list[list[str]] = []
    for line in result.stdout.splitlines():
        try:
            tokens = shlex.split(line)
        except ValueError:
            continue
        tool_index = next(
            (index for index, value in enumerate(tokens) if Path(value).name == "wasm-linux-dlopen-c++"),
            None,
        )
        if tool_index is None:
            continue
        command_end = next(
            (index for index in range(tool_index + 1, len(tokens)) if tokens[index] == "&&"),
            len(tokens),
        )
        command = tokens[tool_index:command_end]
        if "-shared" not in command or not any(value.endswith(object_rel.name) for value in command):
            continue
        candidates.append(command)

    if len(candidates) != 1:
        fail(f"expected one final shared link command for {target}, found {len(candidates)}")
    return candidates[0]


def linker_argv(
    command: list[str], runner: Path, build_dir: Path, object_name: str
) -> tuple[list[str], str]:
    dry_run = run([str(runner), *command, "-###"], cwd=build_dir, capture=True)
    if dry_run.returncode:
        fail(f"SDK driver dry run failed (exit {dry_run.returncode}): {dry_run.stderr.strip()[-1600:]}")

    candidates: list[tuple[list[str], str]] = []
    for line in (dry_run.stderr + "\n" + dry_run.stdout).splitlines():
        if "wasm-ld" not in line or object_name not in line:
            continue
        try:
            argv = shlex.split(line)
        except ValueError:
            continue
        if not argv or Path(argv[0]).name != "wasm-ld":
            continue
        response = next(
            (value[1:] for value in argv if value.startswith("@") and "wasm-linux-shared.rsp" in value),
            None,
        )
        if response is not None:
            candidates.append((argv, response))

    if len(candidates) != 1:
        fail(f"expected one SDK-injected shared response in driver dry run, found {len(candidates)}")
    return candidates[0]


def private_stack_response(
    runner: Path, response_path: str, build_dir: Path, output_dir: Path
) -> tuple[Path, bytes, list[str]]:
    original = read_store_file(runner, response_path, build_dir)
    old_export = b"--export=__stack_pointer"
    new_export = b"--export-if-defined=__stack_pointer"
    old_count = original.count(old_export)
    new_count = original.count(new_export)
    substitutions: list[str] = []
    if old_count == 1 and new_count == 0:
        private = original.replace(old_export, new_export, 1)
        substitutions.append(
            "--export=__stack_pointer -> --export-if-defined=__stack_pointer (private response copy only)"
        )
    elif old_count == 0 and new_count == 1:
        private = original
    else:
        fail(
            "SDK shared response must contain exactly one of --export=__stack_pointer or "
            "--export-if-defined=__stack_pointer"
        )
    private_path = output_dir / "wasm-linux-shared.reference.rsp"
    private_path.write_bytes(private)
    return private_path, original, substitutions


def link_test_library_reference(
    *, build_dir: Path, runner: Path, output_dir: Path, output_path: Path
) -> int:
    object_path = (build_dir / TEST_LIBRARY_OBJECT_REL).resolve(strict=True)
    command = final_target_command(build_dir, TEST_LIBRARY_TARGET, TEST_LIBRARY_OBJECT_REL)
    linker, store_response = linker_argv(
        command, runner, build_dir, TEST_LIBRARY_OBJECT_REL.name
    )
    command_sha256 = hashlib.sha256(
        json.dumps(command, separators=(",", ":")).encode()
    ).hexdigest()
    original_linker_argv_sha256 = hashlib.sha256(
        json.dumps(linker, separators=(",", ":")).encode()
    ).hexdigest()
    output_dir.mkdir(parents=True, exist_ok=True)
    private_response, original_response, substitutions = private_stack_response(
        runner, store_response, build_dir, output_dir
    )

    if not any(value.endswith(TEST_LIBRARY_OBJECT_REL.name) for value in linker):
        fail("test-library linker argv does not contain the normal lib.cpp.o input")
    if not any(value == "-shared" for value in linker):
        fail("test-library linker argv is not a shared-object link")
    if linker.count("-o") != 1:
        fail("test-library linker argv must contain exactly one output option")
    response_argument = "@" + store_response
    if linker.count(response_argument) != 1:
        fail("test-library linker argv does not reference the shared response exactly once")
    linker[linker.index(response_argument)] = "@" + str(private_response)
    output_index = linker.index("-o")
    if output_index + 1 >= len(linker):
        fail("test-library linker argv has malformed output option")
    output_path.parent.mkdir(parents=True, exist_ok=True)
    linker[output_index + 1] = str(output_path)

    output_path.unlink(missing_ok=True)
    link_result = run([str(runner), *linker], cwd=build_dir, capture=True)
    log_text = link_result.stdout + link_result.stderr
    log_path = output_dir / "test-library-link.log"
    log_path.write_text(log_text)

    export_kinds: dict[str, int] = {}
    if output_path.exists():
        export_kinds = wasm_export_kinds(output_path)
        if export_kinds.get("GetDoubledValue") != 0:
            fail("linked test library does not export GetDoubledValue as a function")
    elif link_result.returncode == 0:
        fail("test-library link reported success without producing its output module")

    report = {
        "classification": "legacy-sdk-reference-link; actual-CMake-test-library-command",
        "target": TEST_LIBRARY_TARGET,
        "normal_cmake_link_command_sha256": command_sha256,
        "original_linker_argv_sha256": original_linker_argv_sha256,
        "input_object": str(object_path),
        "input_object_sha256": sha256(object_path),
        "provider": None,
        "provider_sha256": None,
        "original_shared_response": store_response,
        "original_shared_response_sha256": hashlib.sha256(original_response).hexdigest(),
        "private_shared_response": str(private_response),
        "private_shared_response_sha256": sha256(private_response),
        "compatibility_substitutions": substitutions,
        "link_exit_code": link_result.returncode,
        "link_log": str(log_path),
        "output": str(output_path) if output_path.exists() else None,
        "output_sha256": sha256(output_path) if output_path.exists() else None,
        "output_exports": export_kinds,
        "scalar_export": "GetDoubledValue" if export_kinds.get("GetDoubledValue") == 0 else None,
    }
    report_path = output_dir / "test-library-link-report.json"
    _atomic_write_text(report_path, json.dumps(report, indent=2) + "\n")

    print(f"legacy test-library link exit: {link_result.returncode}")
    print(f"test-library object sha256: {report['input_object_sha256']}")
    print(f"original shared response sha256: {report['original_shared_response_sha256']}")
    print(f"private shared response sha256: {report['private_shared_response_sha256']}")
    print(
        "compatibility substitutions: "
        + ("; ".join(substitutions) if substitutions else "none; current response spelling already present")
    )
    if report["output"]:
        print(f"Wasm test library: {report['output']}")
        print(f"Wasm test library sha256: {report['output_sha256']}")
        print("Wasm scalar export verified: GetDoubledValue")
    else:
        print(f"link diagnostics: {log_path}")
    print(f"reference report: {report_path}")
    return link_result.returncode


def read_store_file(runner: Path, source: str, build_dir: Path) -> bytes:
    result = subprocess.run(
        [str(runner), "cat", source],
        cwd=build_dir,
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if result.returncode:
        fail(
            "cannot read SDK response inside task store: "
            + result.stderr.decode(errors="replace").strip()
        )
    return result.stdout


def read_leb(data: bytes, offset: int, limit: int, *, bits: int = 32) -> tuple[int, int]:
    value = 0
    max_bytes = (bits + 6) // 7
    for index in range(max_bytes):
        if offset >= limit:
            fail("truncated WebAssembly LEB128 value")
        byte = data[offset]
        offset += 1
        payload = byte & 0x7F
        if index == max_bytes - 1 and payload >= (1 << (bits - index * 7)):
            fail("overflowing WebAssembly LEB128 value")
        value |= payload << (index * 7)
        if byte & 0x80 == 0:
            return value, offset
    fail("overlong WebAssembly LEB128 value")


def read_wasm_name(data: bytes, offset: int, limit: int) -> tuple[str, int]:
    length, offset = read_leb(data, offset, limit)
    end = offset + length
    if end > limit:
        fail("WebAssembly name extends beyond its section")
    try:
        return data[offset:end].decode("utf-8", errors="strict"), end
    except UnicodeDecodeError:
        fail("WebAssembly name is not valid UTF-8")


def wasm_sections(path: Path):
    data = path.read_bytes()
    if data[:8] != b"\0asm\x01\0\0\0":
        fail(f"provider or output is not a WebAssembly v1 module: {path}")
    offset = 8
    while offset < len(data):
        section_id = data[offset]
        offset += 1
        size, offset = read_leb(data, offset, len(data))
        end = offset + size
        if end > len(data):
            fail("WebAssembly section exceeds module bounds")
        yield data, section_id, offset, end
        offset = end


def wasm_export_kinds(path: Path) -> dict[str, int]:
    exports: dict[str, int] = {}
    for data, section_id, offset, end in wasm_sections(path):
        if section_id != 7:
            continue
        count, offset = read_leb(data, offset, end)
        for _ in range(count):
            name, offset = read_wasm_name(data, offset, end)
            if offset >= end:
                fail("truncated WebAssembly export kind")
            kind = data[offset]
            offset += 1
            if kind > 4:
                fail(f"invalid WebAssembly export kind {kind}")
            _, offset = read_leb(data, offset, end)
            if name in exports:
                fail(f"duplicate WebAssembly export {name}")
            exports[name] = kind
        if offset != end:
            fail("trailing data in WebAssembly export section")
    return exports


def skip_limits(data: bytes, offset: int, end: int) -> int:
    flags, offset = read_leb(data, offset, end)
    bits = 64 if flags & 0x04 else 32
    _, offset = read_leb(data, offset, end, bits=bits)
    if flags & 0x01:
        _, offset = read_leb(data, offset, end, bits=bits)
    return offset


def wasm_imports(path: Path) -> list[dict[str, str | int]]:
    imports: list[dict[str, str | int]] = []
    for data, section_id, offset, end in wasm_sections(path):
        if section_id != 2:
            continue
        count, offset = read_leb(data, offset, end)
        for _ in range(count):
            module, offset = read_wasm_name(data, offset, end)
            name, offset = read_wasm_name(data, offset, end)
            if offset >= end:
                fail("truncated WebAssembly import kind")
            kind = data[offset]
            offset += 1
            if kind == 0:
                _, offset = read_leb(data, offset, end)
            elif kind == 1:
                if offset >= end:
                    fail("truncated WebAssembly table type")
                offset += 1
                offset = skip_limits(data, offset, end)
            elif kind == 2:
                offset = skip_limits(data, offset, end)
            elif kind == 3:
                if offset + 2 > end:
                    fail("truncated WebAssembly global type")
                offset += 2
            elif kind == 4:
                if offset >= end:
                    fail("truncated WebAssembly tag attribute")
                offset += 1
                _, offset = read_leb(data, offset, end)
            else:
                fail(f"invalid WebAssembly import kind {kind}")
            imports.append({"module": module, "name": name, "kind": kind})
        if offset != end:
            fail("trailing data in WebAssembly import section")
    return imports


def main() -> int:
    script_dir = Path(__file__).resolve().parent
    prototype_root = script_dir.parent
    builder_root = prototype_root.parent / "linux-wasm-builder"
    stub_generator = builder_root / "sources/distro/distro/sdk/write-import-stub.py"

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=DEFAULT_BUILD)
    parser.add_argument(
        "--provider",
        type=Path,
        help="actual runtime provider module (for this target, the full FEX executable)",
    )
    parser.add_argument(
        "--data-import",
        action="append",
        default=[],
        metavar="SYMBOL",
        help="explicit provider-backed undefined data import to authorize (repeatable)",
    )
    parser.add_argument(
        "--implementation-library-reference-link",
        action="store_true",
        help="link the real fex_thunk_test CMake target with a private old-SDK response copy",
    )
    parser.add_argument(
        "--test-library",
        type=Path,
        help="optional real Wasm libfex_thunk_test.so; validate its scalar export and record its hash",
    )
    parser.add_argument("--output-dir", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument(
        "--output-module",
        type=Path,
        help="module output path; defaults to the diagnostic output directory",
    )
    parser.add_argument("--run-private-command", type=Path, default=DEFAULT_RUNNER)
    args = parser.parse_args()

    build_dir = resolve_existing_path(args.build_dir, "--build-dir")
    if not build_dir.is_dir():
        fail(f"--build-dir is not a directory: {build_dir}")
    runner = resolve_existing_path(args.run_private_command, "--run-private-command")
    if not runner.is_file() or not os.access(runner, os.X_OK):
        fail(f"--run-private-command is not an executable file: {runner}")
    if args.output_dir.is_symlink() or (args.output_dir.exists() and not args.output_dir.is_dir()):
        fail(f"--output-dir must be a directory (not a symlink or file): {args.output_dir}")
    output_dir = args.output_dir.resolve()
    output_dir.mkdir(parents=True, exist_ok=True)
    if args.output_module is not None and (
        args.output_module.is_symlink() or (args.output_module.exists() and args.output_module.is_dir())
    ):
        fail(f"--output-module must not be a symlink or directory: {args.output_module}")
    if args.implementation_library_reference_link:
        if args.provider is not None or args.data_import or args.test_library is not None:
            fail(
                "implementation-library reference mode does not take a provider, data-import, "
                "or --test-library validation input"
            )
        resolve_existing_path(build_dir / TEST_LIBRARY_OBJECT_REL, "test-library object")
        output_module = (
            args.output_module.resolve()
            if args.output_module is not None
            else (build_dir / "ThunkLibs/HostLibs/libfex_thunk_test.so")
        )
        return link_test_library_reference(
            build_dir=build_dir,
            runner=runner,
            output_dir=output_dir,
            output_path=output_module,
        )
    if args.provider is None:
        fail("host-thunk reference mode requires --provider")
    provider = resolve_existing_path(args.provider, "--provider")
    object_path = resolve_existing_path(build_dir / OBJECT_REL, "Host.cpp.o")
    test_library = resolve_existing_path(args.test_library, "--test-library") if args.test_library else None
    if not stub_generator.is_file():
        fail(f"published provider stub generator is missing: {stub_generator}")
    if not provider.is_file() or not object_path.is_file():
        fail("provider or normal Host.cpp.o input is missing")
    if test_library is not None and not test_library.is_file():
        fail("test library is not a regular file")
    if len(set(args.data_import)) != len(args.data_import):
        fail("--data-import symbols must not be repeated")
    for symbol in args.data_import:
        validate_data_import_name(symbol)
    provider_export_kinds = wasm_export_kinds(provider)
    if test_library is not None:
        test_library_exports = wasm_export_kinds(test_library)
        if test_library_exports.get("GetDoubledValue") != 0:
            fail("test library does not export the real scalar thunk target GetDoubledValue")
    invalid_data_imports = [
        symbol for symbol in args.data_import if provider_export_kinds.get(symbol) != 3
    ]
    if invalid_data_imports:
        details = [
            f"{symbol} (kind={provider_export_kinds.get(symbol, 'missing')})"
            for symbol in invalid_data_imports
        ]
        fail("every --data-import must be an actual provider global export: " + ", ".join(details))

    output_dir.mkdir(parents=True, exist_ok=True)
    stub_path = output_dir / "libFEXCore-provider.stub"
    private_response = output_dir / "wasm-linux-shared.reference.rsp"
    output_path = (
        args.output_module.resolve()
        if args.output_module is not None
        else output_dir / "libfex_thunk_test-host.so"
    )
    output_path.parent.mkdir(parents=True, exist_ok=True)
    report_path = output_dir / "link-report.json"

    stub_result = run(
        [str(runner), "python3", str(stub_generator), str(provider), "-o", str(stub_path)],
        cwd=build_dir,
        capture=True,
    )
    if stub_result.returncode:
        fail(f"published provider stub generation failed: {stub_result.stderr.strip()}")
    stub_bytes = stub_path.read_bytes()
    if not stub_bytes.startswith(b"#STUB\n"):
        fail("published helper did not produce an LLD #STUB input")
    try:
        stub_lines = stub_bytes.decode("utf-8", errors="strict").splitlines()
    except UnicodeDecodeError:
        fail("published helper returned a non-UTF-8 LLD #STUB file")
    stub_export_list = stub_lines[1:]
    if len(stub_export_list) != len(set(stub_export_list)):
        fail("published helper returned duplicate function exports")
    stub_exports = set(stub_export_list)
    provider_function_exports = {
        name for name, kind in provider_export_kinds.items() if kind == 0
    }
    if stub_exports != provider_function_exports:
        missing = sorted(provider_function_exports - stub_exports)
        extra = sorted(stub_exports - provider_function_exports)
        details = []
        if missing:
            details.append("missing provider functions: " + ", ".join(missing[:8]))
        if extra:
            details.append("not provider functions: " + ", ".join(extra[:8]))
        fail("provider stub does not match all provider function exports (" + "; ".join(details) + ")")
    missing_provider_exports = REQUIRED_PROVIDER_EXPORTS - stub_exports
    if missing_provider_exports:
        fail(
            "the selected provider does not export the host thunk's runtime imports: "
            + ", ".join(sorted(missing_provider_exports))
        )

    command = final_target_command(build_dir, TARGET, OBJECT_REL)
    linker, store_response = linker_argv(command, runner, build_dir, OBJECT_REL.name)
    command_sha256 = hashlib.sha256(
        json.dumps(command, separators=(",", ":")).encode()
    ).hexdigest()
    original_linker_argv_sha256 = hashlib.sha256(
        json.dumps(linker, separators=(",", ":")).encode()
    ).hexdigest()
    private_response, original_response, compatibility_substitutions = private_stack_response(
        runner, store_response, build_dir, output_dir
    )

    old_strict_option = "--no-undefined"
    new_strict_option = "--unresolved-symbols=report-all"
    old_strict_count = linker.count(old_strict_option)
    new_strict_count = linker.count(new_strict_option)
    if old_strict_count == 1 and new_strict_count == 0:
        linker[linker.index(old_strict_option)] = new_strict_option
        compatibility_substitutions.append(
            "--no-undefined -> --unresolved-symbols=report-all (strict unresolved-symbol policy)"
        )
    elif old_strict_count == 0 and new_strict_count == 1:
        pass
    else:
        fail(
            "generated linker argv must contain exactly one of --no-undefined or "
            "--unresolved-symbols=report-all"
        )
    if not any(value.endswith(OBJECT_REL.name) for value in linker):
        fail("generated linker argv does not contain the normal Host.cpp.o input")
    if not any(value == "-shared" for value in linker):
        fail("generated linker argv is not a shared-object link")
    if linker.count("-o") != 1:
        fail("host-thunk linker argv must contain exactly one output option")

    response_argument = "@" + store_response
    if linker.count(response_argument) != 1:
        fail("generated linker argv does not reference the expected shared response exactly once")
    linker[linker.index(response_argument)] = "@" + str(private_response)
    allow_file = output_dir / "provider-backed-data-imports.allow"
    allow_file.write_text("".join(f"{symbol}\n" for symbol in args.data_import))
    linker.append(f"--allow-undefined-file={allow_file}")
    output_index = linker.index("-o")
    if output_index + 1 >= len(linker):
        fail("generated linker argv has malformed output option")
    linker[output_index + 1] = str(output_path)
    host_object_index = next(index for index, value in enumerate(linker) if value.endswith(OBJECT_REL.name))
    linker.insert(host_object_index + 1, str(stub_path))

    output_path.unlink(missing_ok=True)
    link_result = run([str(runner), *linker], cwd=build_dir, capture=True)
    log_text = link_result.stdout + link_result.stderr
    log_path = output_dir / "link.log"
    log_path.write_text(log_text)
    unresolved_symbols = list(
        dict.fromkeys(re.findall(r"undefined symbol: (.+)$", log_text, flags=re.MULTILINE))
    )

    output_imports: list[dict[str, str | int]] = []
    got_mem_imports: list[dict[str, str | int]] = []
    got_mem_imports_sha256: str | None = None
    if output_path.exists():
        output_imports = wasm_imports(output_path)
        got_mem_imports = sorted(
            (entry for entry in output_imports if entry["module"] == "GOT.mem"),
            key=lambda entry: str(entry["name"]),
        )
        got_mem_payload = json.dumps(
            got_mem_imports, sort_keys=True, separators=(",", ":")
        ).encode()
        got_mem_imports_sha256 = hashlib.sha256(got_mem_payload).hexdigest()

    report = {
        "classification": "diagnostic-reference-link; normal-CMake-link-not-claimed",
        "target": TARGET,
        "normal_cmake_link_command_sha256": command_sha256,
        "original_linker_argv_sha256": original_linker_argv_sha256,
        "host_object": str(object_path),
        "host_object_sha256": sha256(object_path),
        "provider": str(provider),
        "provider_sha256": sha256(provider),
        "test_library": str(test_library) if test_library is not None else None,
        "test_library_sha256": sha256(test_library) if test_library is not None else None,
        "test_library_scalar_export": "GetDoubledValue" if test_library is not None else None,
        "provider_stub": str(stub_path),
        "provider_stub_sha256": hashlib.sha256(stub_bytes).hexdigest(),
        "required_provider_exports": sorted(REQUIRED_PROVIDER_EXPORTS),
        "provider_data_import_authorizations": [
            {"symbol": symbol, "provider_kind": "global"} for symbol in args.data_import
        ],
        "allow_undefined_file": str(allow_file),
        "allow_undefined_file_sha256": sha256(allow_file),
        "original_shared_response": store_response,
        "original_shared_response_sha256": hashlib.sha256(original_response).hexdigest(),
        "private_shared_response": str(private_response),
        "private_shared_response_sha256": sha256(private_response),
        "compatibility_substitutions": compatibility_substitutions,
        "link_exit_code": link_result.returncode,
        "unresolved_symbols": unresolved_symbols,
        "link_log": str(log_path),
        "output": str(output_path) if output_path.exists() else None,
        "output_sha256": sha256(output_path) if output_path.exists() else None,
        "output_imports": output_imports,
        "got_mem_imports": got_mem_imports,
        "got_mem_imports_sha256": got_mem_imports_sha256,
    }
    _atomic_write_text(report_path, json.dumps(report, indent=2) + "\n")

    print(f"diagnostic reference link exit: {link_result.returncode}")
    print(f"Host.cpp.o sha256: {report['host_object_sha256']}")
    print(f"provider sha256: {report['provider_sha256']}")
    if test_library is not None:
        print(f"Wasm test library: {test_library}")
        print(f"Wasm test library sha256: {report['test_library_sha256']}")
        print("Wasm test library export verified: GetDoubledValue")
    print(f"provider #STUB sha256: {report['provider_stub_sha256']}")
    print(f"private response sha256: {report['private_shared_response_sha256']}")
    print(f"strict data-import allow-file sha256: {report['allow_undefined_file_sha256']}")
    print(
        "compatibility substitutions: "
        + ("; ".join(compatibility_substitutions) if compatibility_substitutions else "none; both current SDK spellings were already present")
    )
    print(f"provider-backed global imports authorized: {', '.join(args.data_import)}")
    if report["output"]:
        print(f"reference DSO: {report['output']}")
        print(f"reference DSO sha256: {report['output_sha256']}")
    else:
        if unresolved_symbols:
            print("strict unresolved-symbol diagnostics:")
            for symbol in unresolved_symbols:
                print(f"  {symbol}")
        else:
            print(f"link diagnostics: {log_path}")
    if report["output"]:
        print(f"GOT.mem imports: {json.dumps(got_mem_imports, sort_keys=True)}")
        print(f"GOT.mem imports sha256: {got_mem_imports_sha256}")
    print(f"diagnostic report: {report_path}")
    return link_result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
