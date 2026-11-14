#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source_dir="$(cd -- "$script_dir/.." && pwd)"
sdk_root="${FEX_WASM64_SDK_ROOT:-}"
maximum_memory_pages="${FEX_WASM64_MAX_MEMORY_PAGES:-}"
build_dir="${FEX_WASM64_BUILD_DIR:-/tmp/fex-wasm-jit-sdk-build}"

usage() {
  cat <<'EOF'
Usage: build-wasm64.sh --sdk-root PATH --max-memory-pages COUNT [--build-dir PATH]

Build the private Linux Wasm64 runtime with the selected sdk-dynamic-loader
profile. The page count must come from that profile's maximumMemoryBytes / 65536.
EOF
}

while (($#)); do
  case "$1" in
    --sdk-root)
      (($# >= 2)) || { usage >&2; exit 2; }
      sdk_root="$2"
      shift 2
      ;;
    --max-memory-pages)
      (($# >= 2)) || { usage >&2; exit 2; }
      maximum_memory_pages="$2"
      shift 2
      ;;
    --build-dir)
      (($# >= 2)) || { usage >&2; exit 2; }
      build_dir="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      printf 'unknown argument: %s\n' "$1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

if [[ ! -x "$sdk_root/bin/wasm-linux-dlopen-cc" || ! -x "$sdk_root/bin/wasm-linux-dlopen-c++" ]]; then
  printf 'SDK root must contain wasm-linux-dlopen-cc and wasm-linux-dlopen-c++: %s\n' "$sdk_root" >&2
  exit 2
fi
if [[ ! "$maximum_memory_pages" =~ ^[1-9][0-9]*$ ]]; then
  printf 'max memory pages must be a positive profile-derived integer: %s\n' "$maximum_memory_pages" >&2
  exit 2
fi

cmake -S "$source_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$script_dir/wasm64-toolchain.cmake" \
  -DFEX_WASM64_SDK_ROOT:PATH="$sdk_root" \
  -DFEX_WASM64_MAX_MEMORY_PAGES:STRING="$maximum_memory_pages" \
  -DFEX_WASM_BUILD_LINUX_RUNTIME:BOOL=ON \
  -DFEX_WASM_STANDALONE:BOOL=ON \
  -DBUILD_TESTS:BOOL=OFF

if [[ -n "${CMAKE_BUILD_PARALLEL_LEVEL:-}" ]]; then
  cmake --build "$build_dir" --target FEXWasmLinuxRuntime --parallel "$CMAKE_BUILD_PARALLEL_LEVEL"
else
  cmake --build "$build_dir" --target FEXWasmLinuxRuntime --parallel 2
fi

printf 'built %s\n' "$build_dir/fexwasm64_runtime.wasm"
