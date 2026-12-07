#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Prepare provider-backed imports for a Wasm FEX host thunk.

Function imports are emitted by the SDK's wasm-linux-write-import-stub tool.
The optional data-import list is checked against actual global exports in the
same provider before writing LLD's --allow-undefined-file input.
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile


WASM_V1_HEADER = b"\0asm\x01\0\0\0"


class ProviderFormatError(ValueError):
    pass


def read_u32_leb(data: bytes, offset: int, limit: int, description: str) -> tuple[int, int]:
    value = 0
    for index in range(5):
        if offset >= limit:
            raise ProviderFormatError(f"truncated {description}")
        byte = data[offset]
        offset += 1
        payload = byte & 0x7F
        if index == 4 and payload > 0x0F:
            raise ProviderFormatError(f"{description} overflows u32")
        value |= payload << (index * 7)
        if byte & 0x80 == 0:
            return value, offset
    raise ProviderFormatError(f"{description} has an overlong u32 LEB128 encoding")


def read_name(data: bytes, offset: int, limit: int) -> tuple[str, int]:
    length, offset = read_u32_leb(data, offset, limit, "export name length")
    end = offset + length
    if end > limit:
        raise ProviderFormatError("export name exceeds the export section")
    try:
        name = data[offset:end].decode("utf-8", errors="strict")
    except UnicodeDecodeError as error:
        raise ProviderFormatError("export name is not valid UTF-8") from error
    return name, end


def read_export_kinds(path: Path) -> dict[str, int]:
    try:
        data = path.read_bytes()
    except OSError as error:
        raise ProviderFormatError(f"cannot read provider: {error}") from error
    if data[:8] != WASM_V1_HEADER:
        raise ProviderFormatError("provider is not a WebAssembly version 1 module")

    exports: dict[str, int] = {}
    offset = 8
    while offset < len(data):
        section_id = data[offset]
        offset += 1
        section_size, offset = read_u32_leb(data, offset, len(data), "section size")
        section_end = offset + section_size
        if section_end > len(data):
            raise ProviderFormatError("section exceeds provider bounds")
        if section_id == 7:
            count, offset = read_u32_leb(data, offset, section_end, "export count")
            for _ in range(count):
                name, offset = read_name(data, offset, section_end)
                if offset >= section_end:
                    raise ProviderFormatError("truncated export kind")
                kind = data[offset]
                offset += 1
                if kind > 4:
                    raise ProviderFormatError(f"invalid export kind {kind}")
                _, offset = read_u32_leb(data, offset, section_end, "export index")
                if name in exports:
                    raise ProviderFormatError(f"duplicate export name: {name}")
                exports[name] = kind
            if offset != section_end:
                raise ProviderFormatError("trailing bytes in export section")
        offset = section_end
    return exports


def validate_data_import_name(name: str) -> None:
    if not name or name.startswith("#"):
        raise ProviderFormatError("data import names must be nonempty and cannot start with '#'")
    if name[0].isspace() or name[-1].isspace():
        raise ProviderFormatError(f"data import has leading or trailing whitespace: {name!r}")
    if any(character in name for character in ("\n", "\r", "\x00")):
        raise ProviderFormatError("data import name contains a line break or NUL")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--import-stub-tool", type=Path, required=True)
    parser.add_argument("--provider", type=Path, required=True)
    parser.add_argument("--stub-output", type=Path, required=True)
    parser.add_argument("--allow-output", type=Path, required=True)
    parser.add_argument("--data-import", action="append", default=[], metavar="SYMBOL")
    args = parser.parse_args(argv)

    try:
        provider = args.provider.resolve(strict=True)
        tool = args.import_stub_tool.resolve(strict=True)
        if not provider.is_file() or provider.stat().st_size < len(WASM_V1_HEADER):
            raise ProviderFormatError("provider path is not a valid WebAssembly file")
        if not tool.is_file() or not os.access(tool, os.X_OK):
            raise ProviderFormatError("SDK wasm-linux-write-import-stub tool is not executable")
        for out_label, out_path in (("--stub-output", args.stub_output), ("--allow-output", args.allow_output)):
            if out_path.is_symlink() or (out_path.exists() and out_path.is_dir()):
                raise ProviderFormatError(f"{out_label} must not be a symlink or directory: {out_path}")
        stub_output = args.stub_output.resolve()
        allow_output = args.allow_output.resolve()
        if stub_output == allow_output:
            raise ProviderFormatError("--stub-output and --allow-output must be distinct paths")
        if stub_output in (provider, tool) or allow_output in (provider, tool):
            raise ProviderFormatError("output paths must not overwrite --provider or --import-stub-tool")
        if len(set(args.data_import)) != len(args.data_import):
            raise ProviderFormatError("data import symbols must not be repeated")

        export_kinds = read_export_kinds(provider)
        provider_function_exports = {
            name for name, kind in export_kinds.items() if kind == 0
        }
        for symbol in args.data_import:
            validate_data_import_name(symbol)
            kind = export_kinds.get(symbol)
            if kind != 3:
                kind_name = {0: "function", 1: "table", 2: "memory", 3: "global", 4: "tag"}.get(kind, "missing")
                raise ProviderFormatError(
                    f"data import {symbol!r} must be an actual provider global export; found {kind_name}"
                )

        args.stub_output.parent.mkdir(parents=True, exist_ok=True)
        args.allow_output.parent.mkdir(parents=True, exist_ok=True)
        stub_fd, tmp_stub_name = tempfile.mkstemp(prefix=".stub-", dir=args.stub_output.parent)
        os.close(stub_fd)
        allow_fd, tmp_allow_name = tempfile.mkstemp(prefix=".allow-", dir=args.allow_output.parent)
        os.close(allow_fd)
        tmp_stub = Path(tmp_stub_name)
        tmp_allow = Path(tmp_allow_name)
        try:
            stub_result = subprocess.run(
                [str(tool), str(provider), "-o", str(tmp_stub)],
                check=False,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            if stub_result.returncode:
                raise ProviderFormatError(
                    "SDK import stub generation failed: "
                    + (stub_result.stderr.strip() or stub_result.stdout.strip())
                )
            stub_bytes = tmp_stub.read_bytes()
            if not stub_bytes.startswith(b"#STUB\n"):
                raise ProviderFormatError("SDK tool did not produce a standard LLD #STUB file")
            try:
                stub_lines = stub_bytes.decode("utf-8", errors="strict").splitlines()
            except UnicodeDecodeError as error:
                raise ProviderFormatError("LLD #STUB output is not valid UTF-8") from error
            stub_exports = stub_lines[1:]
            if len(stub_exports) != len(set(stub_exports)):
                raise ProviderFormatError("LLD #STUB output contains duplicate exports")
            if set(stub_exports) != provider_function_exports:
                missing = sorted(provider_function_exports - set(stub_exports))
                extra = sorted(set(stub_exports) - provider_function_exports)
                detail = []
                if missing:
                    detail.append("missing provider functions: " + ", ".join(missing[:8]))
                if extra:
                    detail.append("not provider functions: " + ", ".join(extra[:8]))
                raise ProviderFormatError("LLD #STUB exports do not match provider exports (" + "; ".join(detail) + ")")

            tmp_allow.write_text("".join(f"{symbol}\n" for symbol in args.data_import), encoding="utf-8")
            os.replace(tmp_stub, args.stub_output)
            os.replace(tmp_allow, args.allow_output)
        except BaseException:
            tmp_stub.unlink(missing_ok=True)
            tmp_allow.unlink(missing_ok=True)
            raise
        print(
            f"prepared provider imports: {len(stub_exports)} functions, "
            f"{len(args.data_import)} explicitly authorized globals"
        )
        return 0
    except (OSError, ProviderFormatError) as error:
        parser.exit(2, f"prepare-thunk-provider: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
