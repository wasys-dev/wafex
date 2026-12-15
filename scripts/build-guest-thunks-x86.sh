#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
if [[ -n ${FEX_X86_SOURCE_DIR:-} ]]; then
  fex_source="$FEX_X86_SOURCE_DIR"
elif [[ -d "$script_dir/../External/FEX" ]]; then
  fex_source="$(cd -- "$script_dir/../External/FEX" && pwd)"
else
  fex_source="$(cd -- "$script_dir/../../FEX-wasm" && pwd)"
fi
host_thunkgen="${FEX_HOST_THUNKGEN:-}"
guest_rootfs="${X86_DEV_ROOTFS:-}"
build_dir="${FEX_X86_GUEST_THUNKS_BUILD_DIR:-/tmp/fex-guest-thunks-x86-build}"
component="${FEX_X86_GUEST_THUNK_COMPONENT:-libfex_thunk_test}"

usage() {
  cat <<'EOF'
Usage: build-guest-thunks-x86.sh --host-thunkgen PATH --fex-source PATH \
                                 --guest-rootfs PATH [--build-dir PATH] \
                                 [--component libfex_thunk_test]

Configure FEX's standalone GuestLibs CMake project with a native x86-64
compiler, then build the selected guest thunk shared library. The build
directory must be under /tmp. The host thunkgen executable must also be native
to the build machine.
EOF
}

while (($#)); do
  case "$1" in
  --host-thunkgen | --fex-source | --guest-rootfs | --build-dir | --component)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    case "$1" in
    --host-thunkgen) host_thunkgen="$2" ;;
    --fex-source) fex_source="$2" ;;
    --guest-rootfs) guest_rootfs="$2" ;;
    --build-dir) build_dir="$2" ;;
    --component) component="$2" ;;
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

for required in host_thunkgen fex_source guest_rootfs; do
  if [[ -z ${!required} ]]; then
    printf 'required argument is missing: --%s\n' "${required//_/-}" >&2
    usage >&2
    exit 2
  fi
done

if [[ $component != libfex_thunk_test ]]; then
  printf 'unsupported guest-thunk component: %s (only libfex_thunk_test is enabled)\n' "$component" >&2
  usage >&2
  exit 2
fi

for command_name in cmake ninja realpath file uname readelf pkg-config gcc g++; do
  command -v "$command_name" >/dev/null || {
    printf 'required command is missing: %s\n' "$command_name" >&2
    exit 2
  }
done

fex_source="$(realpath -e -- "$fex_source")"
host_thunkgen="$(realpath -e -- "$host_thunkgen")"
guest_rootfs="$(realpath -e -- "$guest_rootfs")"
build_dir="$(realpath -m -- "$build_dir")"

case "$build_dir/" in
/tmp/*) [[ $build_dir != /tmp ]] || { printf 'build directory must be a subdirectory of /tmp\n' >&2; exit 2; } ;;
*)
  printf 'build directory must be under /tmp: %s\n' "$build_dir" >&2
  exit 2
  ;;
esac

guest_libs_source="$fex_source/ThunkLibs/GuestLibs"
if [[ ! -f "$fex_source/CMakeLists.txt" || ! -f "$guest_libs_source/CMakeLists.txt" ]]; then
  printf 'FEX source is missing the standalone GuestLibs CMake entry: %s\n' "$guest_libs_source" >&2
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
if [[ $host_arch != x86_64 && $host_arch != amd64 ]]; then
  printf 'guest thunk build requires a native x86-64 build machine, got: %s\n' "$host_arch" >&2
  exit 2
fi

thunkgen_description="$(file -b -- "$host_thunkgen")"
case "$thunkgen_description" in
*"ELF 64-bit"*"x86-64"*) ;;
*)
  printf 'host thunkgen is not a native x86-64 ELF executable: %s\n' "$thunkgen_description" >&2
  exit 2
  ;;
esac

cc="$(realpath -e -- "$(command -v gcc)")"
cxx="$(realpath -e -- "$(command -v g++)")"
cc_target="$("$cc" -dumpmachine)"
cxx_target="$("$cxx" -dumpmachine)"
if [[ $cc_target != x86_64* || $cxx_target != x86_64* ]]; then
  printf 'guest compiler must target native x86-64 (gcc=%s, g++=%s)\n' "$cc_target" "$cxx_target" >&2
  exit 2
fi

guest_target="fex_thunk_test-guest"
guest_library="$build_dir/libfex_thunk_test-guest.so"
printf 'FEX source: %s\n' "$fex_source"
printf 'Native x86-64 guest compiler: %s (%s), %s (%s)\n' "$cc" "$cc_target" "$cxx" "$cxx_target"
printf 'Native thunkgen: %s\n' "$host_thunkgen"
printf 'Guest x86 sysroot: %s\n' "$guest_rootfs"
printf 'Component: %s (target %s)\n' "$component" "$guest_target"
printf 'Build output: %s\n' "$build_dir"

cmake -S "$guest_libs_source" -B "$build_dir" -G Ninja \
  -DFEX_PROJECT_SOURCE_DIR:PATH="$fex_source" \
  -DGENERATOR_EXE:FILEPATH="$host_thunkgen" \
  -DX86_DEV_ROOTFS:PATH="$guest_rootfs" \
  -DCMAKE_C_COMPILER:FILEPATH="$cc" \
  -DCMAKE_CXX_COMPILER:FILEPATH="$cxx" \
  -DCMAKE_BUILD_TYPE:STRING=Release \
  -DCMAKE_INSTALL_PREFIX:PATH="$build_dir/install" \
  -DBUILD_FEX_LINUX_TESTS:BOOL=ON \
  -DENABLE_CLANG_THUNKS:BOOL=OFF

cmake --build "$build_dir" --target "$guest_target" --parallel 2

if [[ ! -f $guest_library ]]; then
  printf 'expected guest thunk library was not produced: %s\n' "$guest_library" >&2
  exit 1
fi

header="$(readelf -h "$guest_library")"
if ! grep -Fq 'Class:                             ELF64' <<<"$header" ||
  ! grep -Fq 'Machine:                           Advanced Micro Devices X86-64' <<<"$header"; then
  printf 'guest thunk output is not an x86-64 ELF shared object: %s\n' "$guest_library" >&2
  printf '%s\n' "$header" >&2
  exit 1
fi

printf 'Built guest thunk: %s\n' "$guest_library"
file "$guest_library"
readelf -h "$guest_library"
readelf -d "$guest_library"
