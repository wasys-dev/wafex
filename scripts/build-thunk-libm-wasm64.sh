#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
prototype_root="$(cd -- "$script_dir/.." && pwd)"
libm_source="$prototype_root/ThunkLibs/libm"
if [[ -n ${FEX_WASM64_SOURCE_DIR:-} ]]; then
  fex_source="$FEX_WASM64_SOURCE_DIR"
elif [[ -d "$prototype_root/External/FEX" ]]; then
  fex_source="$prototype_root/External/FEX"
else
  fex_source="$prototype_root/../FEX-wasm"
fi
sdk_root="${FEX_WASM64_SDK_ROOT:-}"
sdk_toolchain=""
host_thunkgen="${FEX_HOST_THUNKGEN:-}"
host_args_file="${FEX_THUNKGEN_HOST_ARGS_FILE:-}"
generated_config_include="${FEX_GENERATED_CONFIG_INCLUDE:-}"
provider="${FEX_WASM_HOST_THUNK_PROVIDER:-}"
import_stub_tool=""
x86_dev_rootfs="${X86_DEV_ROOTFS:-/}"
build_dir="${FEX_WASM64_LIBM_THUNK_BUILD_DIR:-/tmp/fex-thunk-libm-wasm64-build}"
side="all"
jobs=2

usage() {
  cat <<'EOF'
Usage: build-thunk-libm-wasm64.sh --sdk-root PATH --host-thunkgen PATH \
       --fex-source PATH --generated-config-include PATH \
       --host-clang-args-file PATH --provider PATH \
       [--sdk-toolchain PATH] [--import-stub-tool PATH] [--guest-rootfs PATH] \
       [--build-dir PATH] [--side all|host|guest] [--jobs N]

Build the libm thunk surface. Host and guest use separate CMake build trees:
the host is compiled with the wasm64 Linux64 SDK,
while the x86-64 guest thunk is compiled with the native host compiler. Invoke
this script in the selected SDK environment (for example, through the SDK's
run-private-command wrapper).
EOF
}

while (($#)); do
  case "$1" in
  --sdk-root | --host-thunkgen | --fex-source | --generated-config-include | \
  --host-clang-args-file | --provider | --sdk-toolchain | --import-stub-tool | \
  --guest-rootfs | --build-dir | --side | --jobs)
    (($# >= 2)) || { usage >&2; exit 2; }
    case "$1" in
      --sdk-root) sdk_root="$2" ;;
      --host-thunkgen) host_thunkgen="$2" ;;
      --fex-source) fex_source="$2" ;;
      --generated-config-include) generated_config_include="$2" ;;
      --host-clang-args-file) host_args_file="$2" ;;
      --provider) provider="$2" ;;
      --sdk-toolchain) sdk_toolchain="$2" ;;
      --import-stub-tool) import_stub_tool="$2" ;;
      --guest-rootfs) x86_dev_rootfs="$2" ;;
      --build-dir) build_dir="$2" ;;
      --side) side="$2" ;;
      --jobs) jobs="$2" ;;
    esac
    shift 2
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

case "$side" in all | host | guest) ;; *) printf 'invalid --side: %s\n' "$side" >&2; exit 2 ;; esac
[[ $jobs =~ ^[1-9][0-9]*$ ]] || { printf 'invalid --jobs: %s\n' "$jobs" >&2; exit 2; }

for command_name in cmake ninja realpath file uname sha256sum python3 grep readelf; do
  command -v "$command_name" >/dev/null || { printf 'required command is missing: %s\n' "$command_name" >&2; exit 2; }
done

fex_source="$(realpath -e -- "$fex_source")"
libm_source="$(realpath -e -- "$libm_source")"
build_dir="$(realpath -m -- "$build_dir")"
case "$build_dir/" in
  /tmp/*) [[ $build_dir != /tmp ]] || { printf 'build directory must be below /tmp\n' >&2; exit 2; } ;;
  *) printf 'build directory must be below /tmp: %s\n' "$build_dir" >&2; exit 2 ;;
esac

if [[ ! -f "$libm_source/libm_interface.cpp" || ! -f "$libm_source/libm_Host.cpp" || ! -f "$libm_source/libm_Guest.cpp" ]]; then
  printf 'libm thunk sources are incomplete under %s\n' "$libm_source" >&2
  exit 2
fi
if [[ ! -f "$fex_source/ThunkLibs/include/common/Host.h" || ! -f "$fex_source/ThunkLibs/include/common/Guest.h" ]]; then
  printf 'FEX ThunkLibs headers are missing under %s\n' "$fex_source" >&2
  exit 2
fi
if [[ ! -d "$x86_dev_rootfs" || ( "$x86_dev_rootfs" != / && ! -d "$x86_dev_rootfs/usr/include" && ! -d "$x86_dev_rootfs/include" ) ]]; then
  printf 'guest x86 rootfs must be / or contain include headers: %s\n' "$x86_dev_rootfs" >&2
  exit 2
fi
x86_dev_rootfs="$(realpath -e -- "$x86_dev_rootfs")"

if [[ $side == host || $side == all ]]; then
  for required in sdk_root host_thunkgen generated_config_include host_args_file provider; do
    if [[ -z ${!required} ]]; then
      printf 'host build requires --%s\n' "${required//_/-}" >&2
      usage >&2
      exit 2
    fi
  done

  sdk_root="$(realpath -e -- "$sdk_root")"
  host_thunkgen="$(realpath -e -- "$host_thunkgen")"
  generated_config_include="$(realpath -e -- "$generated_config_include")"
  host_args_file="$(realpath -e -- "$host_args_file")"
  provider="$(realpath -e -- "$provider")"
  sdk_toolchain="${sdk_toolchain:-$fex_source/Data/CMake/toolchain_wasm64.cmake}"
  sdk_toolchain="$(realpath -e -- "$sdk_toolchain")"
  import_stub_tool="${import_stub_tool:-$sdk_root/bin/wasm-linux-write-import-stub}"
  import_stub_tool="$(realpath -e -- "$import_stub_tool")"

  for path in "$generated_config_include" "$host_args_file" "$provider" "$sdk_toolchain"; do
    [[ -e $path ]] || { printf 'required host input is missing: %s\n' "$path" >&2; exit 2; }
  done
  [[ -x $host_thunkgen && ! -d $host_thunkgen ]] || { printf 'host thunkgen is not executable: %s\n' "$host_thunkgen" >&2; exit 2; }
  [[ -x $import_stub_tool && ! -d $import_stub_tool ]] || { printf 'import-stub tool is not executable: %s\n' "$import_stub_tool" >&2; exit 2; }
  [[ -f $provider && ! -d $provider ]] || { printf 'provider is not a regular file: %s\n' "$provider" >&2; exit 2; }
  [[ -d $generated_config_include ]] || { printf 'generated-config include is not a directory: %s\n' "$generated_config_include" >&2; exit 2; }
  [[ -f $host_args_file ]] || { printf 'host clang args file is not a regular file: %s\n' "$host_args_file" >&2; exit 2; }
  for profile_flag in '-mabi=linux64' '--target=wasm64-unknown-linux-musl' '-D__wasm_linux64__=1'; do
    if ! grep -Fxq -- "$profile_flag" "$host_args_file"; then
      printf 'host clang args file is not the expected Linux64 wasm64 profile (missing %s): %s\n' \
        "$profile_flag" "$host_args_file" >&2
      exit 2
    fi
  done

  host_arch="$(uname -m)"
  thunkgen_file="$(file -b -- "$host_thunkgen")"
  case "$host_arch:$thunkgen_file" in
    x86_64:*"ELF 64-bit"*"x86-64"* | amd64:*"ELF 64-bit"*"x86-64"*) ;;
    *) printf 'host thunkgen must be native x86-64 (host=%s, file=%s)\n' "$host_arch" "$thunkgen_file" >&2; exit 2 ;;
  esac

  linker_response="$sdk_root/share/linux-wasm-dynamic-sdk/build-materials/startup-sysroot/lib/wasm-linux-executable.rsp"
  [[ -f $linker_response ]] || { printf 'SDK executable linker response is missing: %s\n' "$linker_response" >&2; exit 2; }
  max_memory_pages="$(python3 - "$linker_response" <<'PY'
import shlex
import sys
from pathlib import Path

tokens = shlex.split(Path(sys.argv[1]).read_text())
values = []
for index, token in enumerate(tokens):
    if token == "--max-memory":
        if index + 1 >= len(tokens):
            raise SystemExit("SDK --max-memory is missing its value")
        values.append(tokens[index + 1])
    elif token.startswith("--max-memory="):
        values.append(token.split("=", 1)[1])
if len(values) != 1 or not values[0].isdigit() or int(values[0]) == 0 or int(values[0]) % 65536:
    raise SystemExit("SDK response must contain exactly one byte-aligned positive --max-memory value")
print(int(values[0]) // 65536)
PY
)"

  provider_material="$build_dir/provider"
  mkdir -p -- "$provider_material"
  python3 "$prototype_root/scripts/prepare-thunk-provider.py" \
    --import-stub-tool "$import_stub_tool" --provider "$provider" \
    --stub-output "$provider_material/runtime-provider.stub" \
    --allow-output "$provider_material/runtime-provider-data-imports.allow"

  host_build="$build_dir/host"
  cmake -S "$libm_source" -B "$host_build" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE:FILEPATH="$sdk_toolchain" \
    -DFEX_LIBM_THUNK_SIDE:STRING=host \
    -DFEX_SOURCE_ROOT:PATH="$fex_source" \
    -DFEX_WASM_JIT_SOURCE_ROOT:PATH="$prototype_root" \
    -DFEX_HOST_THUNKGEN:FILEPATH="$host_thunkgen" \
    -DFEX_X86_DEV_ROOTFS:PATH="$x86_dev_rootfs" \
    -DFEX_WASM64_SDK_ROOT:PATH="$sdk_root" \
    -DFEX_WASM_MAX_MEMORY_PAGES:STRING="$max_memory_pages" \
    -DFEX_GENERATED_CONFIG_INCLUDE:PATH="$generated_config_include" \
    -DFEX_THUNKGEN_HOST_ARGS_FILE:FILEPATH="$host_args_file" \
    -DFEX_WASM_HOST_THUNK_STUB:FILEPATH="$provider_material/runtime-provider.stub" \
    -DCMAKE_BUILD_TYPE:STRING=Release
  cmake --build "$host_build" --target m-host-64 --parallel "$jobs"
  printf 'Host Wasm thunk: %s\n' "$host_build/HostLibs_64/libm-host.so"
  file "$host_build/HostLibs_64/libm-host.so"
  sha256sum "$host_build/HostLibs_64/libm-host.so"
fi

if [[ $side == guest || $side == all ]]; then
  native_cxx="${CXX:-c++}"
  native_cxx="$(realpath -e -- "$(command -v "$native_cxx")")"
  native_triple="$("$native_cxx" -dumpmachine)"
  case "$native_triple" in
    x86_64*|amd64*) ;;
    *) printf 'guest thunk build needs a native x86-64 C++ compiler, got %s\n' "$native_triple" >&2; exit 2 ;;
  esac

  guest_build="$build_dir/guest"
  cmake -S "$libm_source" -B "$guest_build" -G Ninja \
    -DFEX_LIBM_THUNK_SIDE:STRING=guest \
    -DFEX_SOURCE_ROOT:PATH="$fex_source" \
    -DFEX_WASM_JIT_SOURCE_ROOT:PATH="$prototype_root" \
    -DFEX_HOST_THUNKGEN:FILEPATH="$host_thunkgen" \
    -DFEX_X86_DEV_ROOTFS:PATH="$x86_dev_rootfs" \
    -DCMAKE_SYSROOT:PATH="$x86_dev_rootfs" \
    -DCMAKE_CXX_COMPILER:FILEPATH="$native_cxx" \
    -DCMAKE_BUILD_TYPE:STRING=Release
  cmake --build "$guest_build" --target m-guest --parallel "$jobs"
  python3 - "$guest_build/libm-guest.so" "$x86_dev_rootfs" <<'PY'
import re
import subprocess
import sys
from pathlib import Path

library = Path(sys.argv[1])
root = Path(sys.argv[2])
dynamic = subprocess.run(["readelf", "-d", str(library)], check=True, text=True, capture_output=True).stdout
needed = re.findall(r"\(NEEDED\).*Shared library: \[([^]]+)\]", dynamic)
search_dirs = [
    "lib", "lib64", "usr/lib", "usr/lib64",
    "lib/x86_64-linux-gnu", "usr/lib/x86_64-linux-gnu",
]
for soname in needed:
    if "/" in soname:
        raise SystemExit(f"unexpected path-valued guest dependency: {soname}")
    candidates = [root / directory / soname for directory in search_dirs]
    matches = [path for path in candidates if path.is_file()]
    if not matches:
        raise SystemExit(f"guest rootfs does not provide required dependency {soname}: {root}")
    machine = subprocess.run(["readelf", "-h", str(matches[0])], check=True, text=True, capture_output=True).stdout
    if not re.search(r"Machine:\s+Advanced Micro Devices X86-64", machine):
        raise SystemExit(f"guest dependency is not x86-64: {matches[0]}")
print(f"validated {len(needed)} guest shared dependencies against {root}")
PY
  printf 'Guest x86-64 thunk: %s\n' "$guest_build/libm-guest.so"
  file "$guest_build/libm-guest.so"
  sha256sum "$guest_build/libm-guest.so"
fi
