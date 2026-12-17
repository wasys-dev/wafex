#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source_file="$script_dir/../Source/Tools/LinuxEmulation/SharedMemoryAccess.wat"

usage() {
  cat <<'EOF'
Usage: build-shared-memory-access.sh OUTPUT.wasm

Assemble Source/Tools/LinuxEmulation/SharedMemoryAccess.wat with threads, memory64,
and multi-memory enabled. Add an empty dylink.0 meminfo subsection and publish
the completed module atomically at OUTPUT.wasm.
EOF
}

if (($# == 1)) && [[ $1 == -h || $1 == --help ]]; then
  usage
  exit 0
fi
if (($# != 1)); then
  usage >&2
  exit 2
fi

if [[ ! -f $source_file ]]; then
  printf 'WAT source is missing: %s\n' "$source_file" >&2
  exit 2
fi

wat2wasm="$(command -v wat2wasm || true)"
python3="$(command -v python3 || true)"
if [[ -z $wat2wasm ]]; then
  printf 'wat2wasm was not found on PATH.\n' >&2
  exit 2
fi
if [[ -z $python3 ]]; then
  printf 'python3 was not found on PATH.\n' >&2
  exit 2
fi

output_dir="$(realpath -m -- "$(dirname -- "$1")")"
output_path="$output_dir/$(basename -- "$1")"
source_path="$(realpath -- "$source_file")"
script_path="$(realpath -- "${BASH_SOURCE[0]}")"
if [[ $output_path == "$source_path" || $output_path == "$script_path" ]]; then
  printf 'output path must not replace the WAT source or build script: %s\n' "$output_path" >&2
  exit 2
fi
mkdir -p -- "$output_dir"
if [[ -d $output_path ]]; then
  printf 'output path is a directory: %s\n' "$output_path" >&2
  exit 2
fi

raw_tmp=""
staged_tmp=""
cleanup() {
  [[ -z $raw_tmp ]] || rm -f -- "$raw_tmp"
  [[ -z $staged_tmp ]] || rm -f -- "$staged_tmp"
}
trap cleanup EXIT

raw_tmp="$(mktemp "$output_dir/.shared-memory-access-raw.XXXXXX")"
staged_tmp="$(mktemp "$output_dir/.shared-memory-access-ready.XXXXXX")"

"$wat2wasm" \
  --enable-threads \
  --enable-memory64 \
  --enable-multi-memory \
  "$source_file" \
  -o "$raw_tmp"

"$python3" - "$raw_tmp" "$staged_tmp" <<'PY'
import pathlib
import sys


def fail(message: str) -> None:
    raise SystemExit(message)


def read_u32_leb(data: bytes, offset: int, end: int) -> tuple[int, int]:
    value = 0
    for index in range(5):
        if offset >= end:
            fail("truncated WebAssembly section length")
        byte = data[offset]
        offset += 1
        payload = byte & 0x7F
        if index == 4 and payload > 0x0F:
            fail("WebAssembly section length overflows u32")
        value |= payload << (index * 7)
        if byte & 0x80 == 0:
            return value, offset
    fail("WebAssembly section length uses too many LEB128 bytes")


def sections(data: bytes) -> list[tuple[int, int, int]]:
    if len(data) < 8 or data[:4] != b"\0asm" or data[4:8] != b"\x01\0\0\0":
        fail("wat2wasm output has an invalid Wasm magic or version header")
    result: list[tuple[int, int, int]] = []
    offset = 8
    while offset < len(data):
        section_id = data[offset]
        offset += 1
        size, payload_start = read_u32_leb(data, offset, len(data))
        end = payload_start + size
        if end > len(data):
            fail("truncated WebAssembly section payload")
        result.append((section_id, payload_start, end))
        offset = end
    return result


raw_path = pathlib.Path(sys.argv[1])
staged_path = pathlib.Path(sys.argv[2])
raw = raw_path.read_bytes()
raw_sections = sections(raw)

# A second dylink.0 section would make the host see ambiguous metadata.
for section_id, start, end in raw_sections:
    if section_id != 0:
        continue
    name_length, name_start = read_u32_leb(raw, start, end)
    name_end = name_start + name_length
    if name_end > end:
        fail("truncated WebAssembly custom-section name")
    if raw[name_start:name_end] == b"dylink.0":
        fail("WAT source already contains a dylink.0 custom section")

# Custom section 0, name "dylink.0", meminfo subsection (type 1), size 4,
# with memory-size, memory-alignment, table-size, and table-alignment all zero.
dylink_section = b"\x00\x0f\x08dylink.0\x01\x04\x00\x00\x00\x00"
result = raw[:8] + dylink_section + raw[8:]
result_sections = sections(result)
if not result_sections or result_sections[0] != (0, 10, 25):
    fail("inserted dylink.0 section is not immediately after the Wasm header")
if result[8:25] != dylink_section:
    fail("inserted dylink.0 section did not match the canonical empty meminfo")
staged_path.write_bytes(result)
PY

if wasm_validate="$(command -v wasm-validate || true)" && [[ -n $wasm_validate ]]; then
  "$wasm_validate" \
    --enable-threads \
    --enable-memory64 \
    --enable-multi-memory \
    "$staged_tmp"
  printf 'Validated with wasm-validate: %s\n' "$staged_tmp"
else
  printf 'wasm-validate was not found; Python checked the Wasm header, section framing, and canonical dylink.0 bytes. Full binary validation was not run.\n' >&2
fi

chmod 0644 -- "$staged_tmp"
mv -fT -- "$staged_tmp" "$output_path"
staged_tmp=""
printf 'Wrote %s\n' "$output_path"
