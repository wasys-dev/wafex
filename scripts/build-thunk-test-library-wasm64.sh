#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
if [[ -n ${FEX_WASM64_SOURCE_DIR:-} ]]; then
  fex_source="$FEX_WASM64_SOURCE_DIR"
elif [[ -d "$script_dir/../External/FEX" ]]; then
  fex_source="$(cd -- "$script_dir/../External/FEX" && pwd)"
else
  fex_source="$(cd -- "$script_dir/../../FEX-wasm" && pwd)"
fi
sdk_root="${FEX_WASM64_SDK_ROOT:-}"
host_thunkgen="${FEX_HOST_THUNKGEN:-}"
guest_rootfs="${X86_DEV_ROOTFS:-/}"
build_dir="${FEX_WASM64_THUNK_TEST_LIBRARY_BUILD_DIR:-/tmp/fex-thunk-test-library-wasm64-build}"
component="${FEX_WASM64_THUNK_TEST_LIBRARY_COMPONENT:-libfex_thunk_test}"
legacy_sdk_reference_link=false
software_mappings=""
software_mappings_defaulted=false

usage() {
  cat <<'EOF'
Usage: build-thunk-test-library-wasm64.sh --sdk-root PATH \
                                         --host-thunkgen PATH \
                                         --fex-source PATH \
                                         [--guest-rootfs PATH] [--build-dir PATH] \
                                         [--component libfex_thunk_test] \
                                         [--legacy-sdk-reference-link] \
                                         [--software-mappings ON|OFF]

Build the real libfex_thunk_test implementation as a wasm64 Linux shared
library using FEX's normal CMake target. The host thunkgen remains native; the
library source is compiled with the selected Linux64-ABI wasm64 SDK. The build
directory must be under /tmp. To keep the host thunk, runtime provider, and
called implementation together, pass the same --build-dir used by
build-host-thunks-wasm64.sh; this script preserves that build tree's provider
configuration while building the implementation target. The optional
--legacy-sdk-reference-link path compiles the normal implementation object
and uses the actual generated CMake link command with a private response copy;
it records the original object and response hashes. A fresh build defaults
software mappings to ON; when reusing a build directory, an omitted
--software-mappings preserves the existing cache value.
EOF
}

while (($#)); do
  case "$1" in
  --sdk-root | --host-thunkgen | --fex-source | --guest-rootfs | --build-dir | --component | --software-mappings)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    case "$1" in
    --sdk-root) sdk_root="$2" ;;
    --host-thunkgen) host_thunkgen="$2" ;;
    --fex-source) fex_source="$2" ;;
    --guest-rootfs) guest_rootfs="$2" ;;
    --build-dir) build_dir="$2" ;;
    --component) component="$2" ;;
    --software-mappings) software_mappings="$2" ;;
    esac
    shift 2
    ;;
  --legacy-sdk-reference-link)
    legacy_sdk_reference_link=true
    shift
    ;;
  -h | --help)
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

if [[ -n $software_mappings ]]; then
  case "$software_mappings" in
  ON | OFF) ;;
  *)
    printf 'invalid --software-mappings value: %s (expected ON or OFF)\n' "$software_mappings" >&2
    exit 2
    ;;
  esac
fi

for required in sdk_root host_thunkgen fex_source; do
  if [[ -z ${!required} ]]; then
    printf 'required argument is missing: --%s\n' "${required//_/-}" >&2
    usage >&2
    exit 2
  fi
done

if [[ $component != libfex_thunk_test ]]; then
  printf 'unsupported component: %s (only libfex_thunk_test is enabled)\n' "$component" >&2
  usage >&2
  exit 2
fi

for command_name in cmake ninja realpath file uname python3 sha256sum od tr grep; do
  command -v "$command_name" >/dev/null || {
    printf 'required command is missing: %s\n' "$command_name" >&2
    exit 2
  }
done

sdk_root="$(realpath -e -- "$sdk_root")"
fex_source="$(realpath -e -- "$fex_source")"
host_thunkgen="$(realpath -e -- "$host_thunkgen")"
guest_rootfs="$(realpath -e -- "$guest_rootfs")"
build_dir="$(realpath -m -- "$build_dir")"
if [[ -z $software_mappings ]]; then
  if [[ ! -f $build_dir/CMakeCache.txt ]] || \
    ! grep -q '^FEX_WASM_SOFTWARE_MAPPINGS:BOOL=' "$build_dir/CMakeCache.txt"; then
    software_mappings=ON
    software_mappings_defaulted=true
  fi
fi

case "$build_dir/" in
/tmp/*) [[ $build_dir != /tmp ]] || { printf 'build directory must be a subdirectory of /tmp\n' >&2; exit 2; } ;;
*)
  printf 'build directory must be under /tmp: %s\n' "$build_dir" >&2
  exit 2
  ;;
esac

if [[ ! -f "$fex_source/CMakeLists.txt" || ! -f "$fex_source/Data/CMake/toolchain_wasm64.cmake" ]]; then
  printf 'FEX source is missing its wasm64 CMake entry: %s\n' "$fex_source" >&2
  exit 2
fi
if [[ ! -f "$fex_source/ThunkLibs/libfex_thunk_test/lib.cpp" ]]; then
  printf 'the real libfex_thunk_test implementation is missing from %s\n' "$fex_source" >&2
  exit 2
fi
if [[ ! -x "$host_thunkgen" || -d "$host_thunkgen" ]]; then
  printf 'native host thunkgen is missing or not executable: %s\n' "$host_thunkgen" >&2
  exit 2
fi
if [[ ! -d "$guest_rootfs/usr/include" && ! -d "$guest_rootfs/include" ]]; then
  printf 'guest x86 sysroot has no include directory: %s\n' "$guest_rootfs" >&2
  exit 2
fi

host_arch="$(uname -m)"
thunkgen_description="$(file -b -- "$host_thunkgen")"
case "$host_arch:$thunkgen_description" in
x86_64:*"ELF 64-bit"*"x86-64"* | amd64:*"ELF 64-bit"*"x86-64"*) ;;
*)
  printf 'thunkgen must be a native x86-64 executable (host=%s, file=%s)\n' "$host_arch" "$thunkgen_description" >&2
  exit 2
  ;;
esac

sdk_bin="$sdk_root/bin"
sdk_materials="$sdk_root/share/linux-wasm-dynamic-sdk/build-materials"
startup_sysroot="$sdk_materials/startup-sysroot"
linker_response="$startup_sysroot/lib/wasm-linux-executable.rsp"
compiler_config="$sdk_materials/recipes/compiler.cfg"
cxx_config="$sdk_materials/recipes/compiler-cxx.cfg"
for tool in \
  "$sdk_bin/wasm-linux-dlopen-cc" \
  "$sdk_bin/wasm-linux-dlopen-c++" \
  "$sdk_materials/compiler/bin/llvm-ar" \
  "$sdk_materials/compiler/bin/llvm-ranlib" \
  "$sdk_materials/compiler/bin/llvm-nm" \
  "$sdk_materials/compiler/bin/wasm-ld"; do
  if [[ ! -x "$tool" || -d "$tool" ]]; then
    printf 'required Linux64-ABI SDK tool is missing: %s\n' "$tool" >&2
    exit 2
  fi
done
for material in "$startup_sysroot" "$compiler_config" "$cxx_config" "$linker_response"; do
  if [[ ! -e "$material" ]]; then
    printf 'required Linux64-ABI SDK material is missing: %s\n' "$material" >&2
    exit 2
  fi
done
for config in "$compiler_config" "$cxx_config"; do
  if ! grep -Fq -- '--target=wasm64-unknown-linux-musl' "$config" ||
    ! grep -Fq -- '-mabi=linux64' "$config"; then
    printf 'SDK compiler configuration is not a Linux64-ABI wasm64 profile: %s\n' "$config" >&2
    exit 2
  fi
done

memory_pages="$(python3 - "$linker_response" <<'PY'
import pathlib
import re
import sys

values = []
for line in pathlib.Path(sys.argv[1]).read_text().splitlines():
    token = line.strip()
    if len(token) >= 2 and token[0] in "'\"" and token[-1] == token[0]:
        token = token[1:-1]
    if token == "--max-memory" or token.startswith("--max-memory="):
        if not re.fullmatch(r"--max-memory=[1-9][0-9]*", token):
            raise SystemExit(f"invalid SDK --max-memory token: {line}")
        values.append(int(token.split("=", 1)[1]))
if len(values) != 1:
    raise SystemExit("SDK linker response must contain exactly one --max-memory=<bytes> token")
if values[0] % 65536 != 0:
    raise SystemExit("SDK maximum memory is not an integral number of 64-KiB pages")
print(values[0] // 65536)
PY
)"

target="fex_thunk_test"
library="$build_dir/ThunkLibs/HostLibs/libfex_thunk_test.so"
printf 'FEX source: %s\n' "$fex_source"
printf 'Linux64-ABI wasm64 SDK: %s\n' "$sdk_root"
printf 'Native x86-64 thunkgen: %s\n' "$host_thunkgen"
printf 'Guest x86 sysroot for thunkgen: %s\n' "$guest_rootfs"
printf 'SDK maximum memory: %s pages\n' "$memory_pages"
printf 'Component: %s (normal CMake target %s)\n' "$component" "$target"
if [[ -n $software_mappings ]]; then
  if [[ $software_mappings_defaulted == true ]]; then
    printf 'Software mappings profile: %s (fresh-build default)\n' "$software_mappings"
  else
    printf 'Software mappings override: %s\n' "$software_mappings"
  fi
else
  printf 'Software mappings override: <preserve existing CMakeCache value>\n'
fi
printf 'Build output: %s\n' "$build_dir"

# Configure the normal Wasm implementation target. This does not build or
# alter the separate HostLibs thunk target, whose generated glue is linked
# elsewhere.
cmake_args=(
  -S "$fex_source" -B "$build_dir" -G Ninja
  -DCMAKE_TOOLCHAIN_FILE:FILEPATH="$fex_source/Data/CMake/toolchain_wasm64.cmake"
  -DFEX_WASM64_SDK_ROOT:PATH="$sdk_root"
  -DFEX_WASM_MAX_MEMORY_PAGES:STRING="$memory_pages"
  -DFEX_HOST_THUNKGEN:FILEPATH="$host_thunkgen"
  -DFEX_THUNKGEN_HOST_FLAGS:STRING=-mabi=linux64
  -DFEX_HOST_THUNK_LIBRARIES:STRING=libfex_thunk_test
  -DFEX_WASM_JIT_SOURCE_DIR:PATH="$script_dir/.."
  -DX86_DEV_ROOTFS:PATH="$guest_rootfs"
  -DCMAKE_BUILD_TYPE:STRING=Release
  -DCMAKE_INSTALL_PREFIX:PATH="$build_dir/install"
  -DBUILD_TESTING:BOOL=OFF
  -DBUILD_FEX_LINUX_TESTS:BOOL=ON
  -DBUILD_FEXCONFIG:BOOL=OFF
  -DBUILD_THUNKS:BOOL=ON
)
if [[ -n $software_mappings ]]; then
  cmake_args+=("-DFEX_WASM_SOFTWARE_MAPPINGS:BOOL=$software_mappings")
fi
THUNKGEN_EXTRA_FLAGS= cmake "${cmake_args[@]}"

if [[ $legacy_sdk_reference_link == true ]]; then
  object_target="ThunkLibs/HostLibs/CMakeFiles/fex_thunk_test.dir/__/libfex_thunk_test/lib.cpp.o"
  printf 'Legacy SDK reference mode: implementation object only (%s)\n' "$object_target"
  cmake --build "$build_dir" --target "$object_target" --parallel 2
  python3 "$script_dir/link-thunk-host-reference.py" \
    --implementation-library-reference-link \
    --build-dir "$build_dir" \
    --output-dir "$build_dir/legacy-sdk-reference/test-library" \
    --output-module "$library"
else
  cmake --build "$build_dir" --target "$target" --parallel 2
fi

if [[ ! -f $library ]]; then
  printf 'expected wasm shared library was not produced: %s\n' "$library" >&2
  exit 1
fi

magic="$(od -An -t x1 -N4 "$library" | tr -d ' \n')"
if [[ $magic != 0061736d ]]; then
  printf 'output does not have the WebAssembly binary magic: %s\n' "$library" >&2
  file "$library" >&2
  exit 1
fi

python3 - "$script_dir/prepare-thunk-provider.py" "$library" <<'PY'
import importlib.util
import sys
from pathlib import Path

helper_path = Path(sys.argv[1])
library = Path(sys.argv[2])
spec = importlib.util.spec_from_file_location("provider_format", helper_path)
if spec is None or spec.loader is None:
    raise SystemExit(f"cannot load Wasm export parser: {helper_path}")
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
exports = module.read_export_kinds(library)
if exports.get("GetDoubledValue") != 0:
    raise SystemExit(f"Wasm test library does not export GetDoubledValue: {library}")
print(f"Wasm scalar test-library export verified: GetDoubledValue ({library})")
PY

printf 'Built real implementation library: %s\n' "$library"
file "$library"
sha256sum "$library"
if [[ -x "$sdk_materials/compiler/bin/llvm-readobj" ]]; then
  "$sdk_materials/compiler/bin/llvm-readobj" --file-headers --sections "$library"
fi
