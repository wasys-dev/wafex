#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compile one source using an exact compile_commands.json entry.

The tool substitutes the requested source and a fresh temporary output object,
removes dependency-file and ccache launcher options, then verifies requested
definitions with nm before publishing the object and its metadata.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile


class ToolError(Exception):
    pass


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def absolute_lexical(path: Path, base: Path | None = None) -> Path:
    candidate = path if path.is_absolute() else (base or Path.cwd()) / path
    return Path(os.path.abspath(candidate))


def resolve_executable(value: str, label: str, base: Path | None = None) -> str:
    path = Path(value)
    if path.is_absolute() or os.sep in value or path.parent != Path("."):
        candidate = absolute_lexical(path, base).resolve(strict=True)
        if not candidate.is_file() or not os.access(candidate, os.X_OK):
            raise ToolError(f"{label} is not an executable file")
        return str(candidate)

    found = shutil.which(value)
    if found is None:
        raise ToolError(f"{label} was not found on PATH")
    return found


def load_compile_database(build_dir: Path) -> tuple[Path, bytes, list[dict[str, object]]]:
    database = build_dir / "compile_commands.json"
    try:
        raw = database.read_bytes()
    except OSError as error:
        raise ToolError(f"cannot read compile database: {error.strerror}") from error
    try:
        entries = json.loads(raw)
    except (UnicodeDecodeError, json.JSONDecodeError) as error:
        raise ToolError("compile database is not valid JSON") from error
    if not isinstance(entries, list) or not all(isinstance(entry, dict) for entry in entries):
        raise ToolError("compile database root must be an array")
    return database, raw, entries


def find_entry(entries: list[dict[str, object]], build_dir: Path, template: Path) -> dict[str, object]:
    matches: list[dict[str, object]] = []
    for entry in entries:
        file_value = entry.get("file")
        directory_value = entry.get("directory")
        if not isinstance(file_value, str) or not isinstance(directory_value, str) or not file_value or not directory_value:
            continue
        directory = absolute_lexical(Path(directory_value), build_dir)
        entry_file = absolute_lexical(Path(file_value), directory)
        if entry_file == template:
            matches.append(entry)
    if len(matches) != 1:
        raise ToolError(f"expected one compile entry for template, found {len(matches)}")
    return matches[0]


def entry_argv(entry: dict[str, object]) -> list[str]:
    arguments = entry.get("arguments")
    if isinstance(arguments, list) and all(isinstance(value, str) for value in arguments):
        return list(arguments)
    command = entry.get("command")
    if isinstance(command, str):
        try:
            return shlex.split(command)
        except ValueError as error:
            raise ToolError("compile entry command has invalid quoting") from error
    raise ToolError("compile entry needs a command string or arguments array")


def remove_ccache(argv: list[str]) -> list[str]:
    result = list(argv)
    if result and Path(result[0]).name == "ccache":
        result.pop(0)
    if not result:
        raise ToolError("compile command is empty after removing ccache")
    return result


_DEPFILE_PAIR_FLAGS = {"-MF", "-MT", "-MQ", "-MJ", "-dependency-file"}
_DEPFILE_SINGLE_FLAGS = {"-MD", "-MMD", "-M"}


def remove_depfile_flags(argv: list[str]) -> list[str]:
    result: list[str] = []
    index = 0
    while index < len(argv):
        value = argv[index]
        if value in _DEPFILE_SINGLE_FLAGS:
            index += 1
            continue
        if value in _DEPFILE_PAIR_FLAGS:
            if index + 1 >= len(argv):
                raise ToolError(f"compile command has {value} without a value")
            index += 2
            continue
        if value.startswith(("-MF", "-MT", "-MQ", "-MJ")) and value not in _DEPFILE_PAIR_FLAGS:
            index += 1
            continue
        if value.startswith("-dependency-file="):
            index += 1
            continue
        if value.startswith(("-Wp,-MD,", "-Wp,-MMD,")):
            index += 1
            continue
        result.append(value)
        index += 1
    return result


_INCLUDE_PAIR_FLAGS = {"-I", "-isystem", "-iquote", "-idirafter", "-F", "-iframework", "-include", "-imacros"}
_INCLUDE_PREFIX_FLAGS = tuple(sorted(_INCLUDE_PAIR_FLAGS - {"-I"}, key=len, reverse=True)) + ("-I",)


def map_include_path(raw_path: str, directory: Path, build_dir: Path, roots: list[tuple[Path, Path]]) -> str:
    candidate = absolute_lexical(Path(raw_path), directory)
    if candidate == build_dir or build_dir in candidate.parents:
        return raw_path
    for source_root, target_root in roots:
        if candidate == source_root or source_root in candidate.parents:
            relative = candidate.relative_to(source_root)
            return str(target_root / relative)
    return raw_path


def map_include_roots(argv: list[str], directory: Path, build_dir: Path, roots: list[tuple[Path, Path]]) -> list[str]:
    if not roots:
        return argv
    result = list(argv)
    index = 0
    while index < len(result):
        value = result[index]
        if value in _INCLUDE_PAIR_FLAGS:
            if index + 1 >= len(result):
                raise ToolError(f"compile command has {value} without a path")
            result[index + 1] = map_include_path(result[index + 1], directory, build_dir, roots)
            index += 2
            continue
        matched_flag = next((flag for flag in _INCLUDE_PREFIX_FLAGS if value.startswith(flag) and value != flag), None)
        if matched_flag is not None:
            suffix = value[len(matched_flag) :]
            result[index] = matched_flag + map_include_path(suffix, directory, build_dir, roots)
        index += 1
    return result


def validate_compile_input(argv: list[str], directory: Path, template: Path) -> None:
    compile_indices = [index for index, value in enumerate(argv) if value == "-c"]
    if len(compile_indices) != 1:
        raise ToolError(f"compile entry must contain exactly one -c input, found {len(compile_indices)}")
    compile_index = compile_indices[0]
    if compile_index + 1 >= len(argv) or argv[compile_index + 1].startswith("-"):
        raise ToolError("compile entry -c is missing its input path")
    actual_input = absolute_lexical(Path(argv[compile_index + 1]), directory)
    if actual_input != template:
        raise ToolError("compile entry -c input does not match its exact file entry")


def replace_source_and_output(argv: list[str], source: Path, output: Path) -> list[str]:
    compile_indices = [index for index, value in enumerate(argv) if value == "-c"]
    output_indices = [index for index, value in enumerate(argv) if value == "-o"]
    if len(compile_indices) != 1:
        raise ToolError(f"compile entry must contain exactly one -c input, found {len(compile_indices)}")
    if len(output_indices) != 1:
        raise ToolError(f"compile entry must contain exactly one -o output, found {len(output_indices)}")
    compile_index = compile_indices[0]
    output_index = output_indices[0]
    if compile_index + 1 >= len(argv) or argv[compile_index + 1].startswith("-"):
        raise ToolError("compile entry -c is missing its input path")
    if output_index + 1 >= len(argv) or argv[output_index + 1].startswith("-"):
        raise ToolError("compile entry -o is missing its output path")
    result = list(argv)
    result[compile_index + 1] = str(source)
    result[output_index + 1] = str(output)
    return result


def parse_defined_symbols(output: str) -> set[str]:
    symbols: set[str] = set()
    for line in output.splitlines():
        fields = line.split()
        if len(fields) < 2:
            continue
        symbol_type = fields[-2]
        if len(symbol_type) != 1 or not symbol_type.isalpha():
            continue
        if symbol_type.upper() == "U":
            continue
        symbols.add(fields[-1])
    return symbols


def make_temp_path(parent: Path, prefix: str, suffix: str) -> Path:
    descriptor, path = tempfile.mkstemp(prefix=prefix, suffix=suffix, dir=parent)
    os.close(descriptor)
    return Path(path)


def write_staged_metadata(metadata_path: Path, metadata: dict[str, str]) -> Path:
    temporary = make_temp_path(metadata_path.parent, f".{metadata_path.name}.", ".tmp")
    try:
        with temporary.open("w", encoding="utf-8", newline="\n") as stream:
            json.dump(metadata, stream, sort_keys=True, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
    except OSError:
        temporary.unlink(missing_ok=True)
        raise
    return temporary


def fsync_directory(directory: Path) -> None:
    try:
        descriptor = os.open(directory, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    except OSError:
        return
    try:
        os.fsync(descriptor)
    except OSError:
        pass
    finally:
        os.close(descriptor)


def compile_one(args: argparse.Namespace) -> tuple[Path, Path, int]:
    if args.runner is not None and not args.runner.strip():
        raise ToolError("runner must not be empty")
    if not args.nm.strip():
        raise ToolError("nm tool must not be empty")
    build_dir = args.build_dir.resolve(strict=True)
    if not build_dir.is_dir():
        raise ToolError("build directory is not a directory")
    source = args.source.resolve(strict=True)
    if not source.is_file():
        raise ToolError("source is not a regular file")
    template = absolute_lexical(args.template) if args.template is not None else source
    output = absolute_lexical(args.output)
    if output.exists() and output.is_dir():
        raise ToolError("output path must not be a directory")
    if output == source or output.resolve(strict=False) == source:
        raise ToolError("output object path must differ from source")
    output.parent.mkdir(parents=True, exist_ok=True)
    metadata_path = output.with_name(output.name + ".metadata.json")
    if metadata_path.exists() and metadata_path.is_dir():
        raise ToolError("metadata path must not be a directory")
    if metadata_path == source or metadata_path.resolve(strict=False) == source:
        raise ToolError("metadata path must differ from source")

    database, database_bytes, entries = load_compile_database(build_dir)
    resolved_database = database.resolve(strict=False)
    if (
        output in {source, template, database, resolved_database}
        or output.resolve(strict=False) in {source, resolved_database}
        or metadata_path in {source, template, database, resolved_database}
        or metadata_path.resolve(strict=False) in {source, resolved_database}
    ):
        raise ToolError("output and metadata paths must differ from source and compile database files")
    compile_db_hash = sha256_bytes(database_bytes)
    entry = find_entry(entries, build_dir, template)
    directory_value = entry.get("directory")
    if not isinstance(directory_value, str) or not directory_value.strip():
        raise ToolError("compile entry is missing its working directory")
    directory = absolute_lexical(Path(directory_value), build_dir)
    if not directory.is_dir():
        raise ToolError("compile entry working directory does not exist")

    roots: list[tuple[Path, Path]] = []
    seen_from_roots: set[Path] = set()
    for from_value, to_value in args.map_root:
        if not Path(from_value).is_absolute() or not Path(to_value).is_absolute():
            raise ToolError("map-root paths must be absolute")
        from_path = absolute_lexical(Path(from_value))
        to_path = absolute_lexical(Path(to_value))
        if len(from_path.parts) <= 1:
            raise ToolError("map-root source must not be filesystem root")
        if from_path in seen_from_roots:
            raise ToolError(f"duplicate map-root source prefix: {from_path}")
        if not to_path.is_dir():
            raise ToolError("map-root destination must be an existing directory")
        if from_path == build_dir or from_path in build_dir.parents or build_dir in from_path.parents:
            raise ToolError("map-root source must not overlap the generated-header build directory")
        seen_from_roots.add(from_path)
        roots.append((from_path, to_path))
    roots.sort(key=lambda pair: len(pair[0].parts), reverse=True)

    argv = remove_ccache(entry_argv(entry))
    argv = remove_depfile_flags(argv)
    validate_compile_input(argv, directory, template)
    argv = map_include_roots(argv, directory, build_dir, roots)
    temporary_object = make_temp_path(output.parent, f".{output.name}.", ".tmp.o")
    staged_metadata: Path | None = None
    try:
        argv = replace_source_and_output(argv, source, temporary_object)
        runner = resolve_executable(args.runner, "runner") if args.runner else None
        if runner is None:
            argv[0] = resolve_executable(argv[0], "compile command executable", directory)
        command = ([runner] if runner else []) + argv

        source_hash_before = sha256_file(source)
        result = subprocess.run(command, cwd=directory, check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if result.returncode != 0:
            raise ToolError(f"compiler failed with exit status {result.returncode}; previous output was preserved")
        if not temporary_object.is_file() or temporary_object.stat().st_size == 0:
            raise ToolError("compiler reported success without producing a nonempty object")

        source_hash_after_compile = sha256_file(source)
        if source_hash_after_compile != source_hash_before:
            raise ToolError("source changed during compilation; output was not published")

        nm = resolve_executable(args.nm, "nm tool")
        nm_result = subprocess.run([nm, "-g", "--defined-only", str(temporary_object)], check=False, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if nm_result.returncode != 0:
            raise ToolError(f"nm failed with exit status {nm_result.returncode}; output was not published")
        defined_symbols = parse_defined_symbols(nm_result.stdout)
        missing = sorted(set(args.require_definition) - defined_symbols)
        if missing:
            raise ToolError("required defined symbol(s) missing from object: " + ", ".join(missing))

        source_hash_before_publish = sha256_file(source)
        if source_hash_before_publish != source_hash_before:
            raise ToolError("source changed before publish; output was not published")
        if sha256_file(database) != compile_db_hash:
            raise ToolError("compile database changed during compile; output was not published")

        object_hash = sha256_file(temporary_object)
        metadata = {
            "source": str(source),
            "source_sha256": source_hash_before,
            "object": str(output),
            "object_sha256": object_hash,
            "compile_commands_sha256": compile_db_hash,
        }
        staged_metadata = write_staged_metadata(metadata_path, metadata)

        os.replace(temporary_object, output)
        os.replace(staged_metadata, metadata_path)
        staged_metadata = None
        fsync_directory(output.parent)
        return output, metadata_path, len(args.require_definition)
    finally:
        temporary_object.unlink(missing_ok=True)
        if staged_metadata is not None:
            staged_metadata.unlink(missing_ok=True)


def make_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True, help="directory containing compile_commands.json")
    parser.add_argument("--source", type=Path, required=True, help="actual source file to compile")
    parser.add_argument("--template", type=Path, help="exact compile database entry file to borrow; defaults to --source")
    parser.add_argument("--output", type=Path, required=True, help="object path to publish after verification")
    parser.add_argument("--runner", help="optional executable bridge prepended to compiler argv")
    parser.add_argument("--nm", default="nm", help="nm executable used to inspect the fresh object (default: nm)")
    parser.add_argument("--require-definition", action="append", default=[], metavar="SYMBOL")
    parser.add_argument("--map-root", action="append", nargs=2, default=[], metavar=("FROM", "TO"), help="rewrite include-path prefixes only")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = make_parser()
    args = parser.parse_args(argv)
    if any(not symbol or any(ch.isspace() for ch in symbol) for symbol in args.require_definition):
        parser.error("--require-definition symbols must be non-empty and contain no whitespace")
    if len(set(args.require_definition)) != len(args.require_definition):
        parser.error("--require-definition symbols must not be repeated")
    try:
        output, metadata, symbol_count = compile_one(args)
    except (OSError, ToolError) as error:
        parser.exit(2, f"compile-sdk-tu: {error}\n")
    print(f"verified SDK TU object: {output} ({symbol_count} required definitions); metadata: {metadata}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
