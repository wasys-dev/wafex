#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source_dir="${WAFEX64_SOURCE_DIR:-}"
sdk_root="${WAFEX64_SDK_ROOT:-}"
host_thunkgen="${FEX_HOST_THUNKGEN:-}"
maximum_memory_pages="${WAFEX64_MAX_MEMORY_PAGES:-}"
build_dir="${WAFEX64_BUILD_DIR:-/tmp/wafex64-sdk-build}"
install_prefix="${WAFEX64_INSTALL_PREFIX:-/usr/local}"
build_thunks=ON
software_mappings="${WAFEX_SOFTWARE_MAPPINGS:-OFF}"
private_code_arena="${WAFEX_CODE_ARENA:-${WAFEX_PRIVATE_CODE_ARENA:-OFF}}"
code_arena_import_module="${WAFEX_CODE_ARENA_IMPORT_MODULE:-wasm_code_arena_v1}"
private_gui_bridge="${WAFEX_GUI_BRIDGE:-${WAFEX_PRIVATE_GUI_BRIDGE:-OFF}}"
shared_guest_vfork="${WAFEX_SHARED_GUEST_VFORK:-OFF}"
borrowed_fork_musl_source="${WAFEX_BORROWED_FORK_MUSL_SOURCE:-}"

usage() {
  cat <<'EOF'
Usage: build-fex-sdk-wasm64.sh --sdk-root PATH [--host-thunkgen PATH] \
                               [--max-memory-pages COUNT] [--build-thunks ON|OFF] \
                               [--software-mappings ON|OFF] \
                               [--code-arena ON|OFF] [--private-code-arena ON|OFF] \
                               [--code-arena-import-module NAME] \
                               [--gui-bridge ON|OFF] [--private-gui-bridge ON|OFF] \
                               [--shared-guest-vfork ON|OFF] \
                               [--borrowed-fork-musl-source PATH] \
                               [--source-dir PATH] [--build-dir PATH] \
                               [--install-prefix PATH]

Configure and build the full Wafex64/Linux source tree using a previously
exported Linux64-ABI dynamic SDK. The SDK must contain wasm-linux-dlopen-cc/c++,
its startup sysroot and compiler materials. The page count is checked against
the SDK's executable linker response file before being passed as
WAFEX_MAX_MEMORY_PAGES. Builds are kept under /tmp.

The native thunkgen path is required when BUILD_THUNKS is enabled (the default).
Use --build-thunks OFF to build the core without a native thunkgen or optional
thunk dependencies. No SDK or host tool is built by this script.

Use --software-mappings ON to enable the private JIT's software address space.
The option overrides WAFEX_SOFTWARE_MAPPINGS and defaults to OFF. Each run
applies the selected value even when reusing a build directory.

Use --private-code-arena ON only with a separately staged private runtime.
This optional transport is currently validated for a single process and one
Worker only. It overrides WAFEX_PRIVATE_CODE_ARENA and defaults to OFF;
each invocation explicitly applies its value to reused build directories.
EOF
}

while (($#)); do
  case "$1" in
  --sdk-root)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    sdk_root="$2"
    shift 2
    ;;
  --host-thunkgen)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    host_thunkgen="$2"
    shift 2
    ;;
  --max-memory-pages)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    maximum_memory_pages="$2"
    shift 2
    ;;
  --build-thunks)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    build_thunks="$2"
    if [[ $build_thunks != ON && $build_thunks != OFF ]]; then
      printf 'invalid --build-thunks value: %s (expected ON or OFF)\n' "$build_thunks" >&2
      usage >&2
      exit 2
    fi
    shift 2
    ;;
  --software-mappings)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    software_mappings="$2"
    shift 2
    ;;
  --code-arena|--private-code-arena)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    private_code_arena="$2"
    shift 2
    ;;
  --code-arena-import-module)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    code_arena_import_module="$2"
    shift 2
    ;;
  --gui-bridge|--private-gui-bridge)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    private_gui_bridge="$2"
    shift 2
    ;;
  --shared-guest-vfork)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    shared_guest_vfork="$2"
    shift 2
    ;;
  --borrowed-fork-musl-source)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    borrowed_fork_musl_source="$2"
    shift 2
    ;;
  --source-dir)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    source_dir="$2"
    shift 2
    ;;
  --build-dir)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    build_dir="$2"
    shift 2
    ;;
  --install-prefix)
    (($# >= 2)) || {
      usage >&2
      exit 2
    }
    install_prefix="$2"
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

if [[ -z $source_dir ]]; then
  if [[ -d "$script_dir/../External/FEX" ]]; then
    source_dir="$(cd -- "$script_dir/../External/FEX" && pwd)"
  elif [[ -d "$script_dir/../../FEX-wasm" ]]; then
    source_dir="$(cd -- "$script_dir/../../FEX-wasm" && pwd)"
  else
    printf 'default FEX source directory does not exist: %s\n' "$script_dir/../External/FEX" >&2
    exit 2
  fi
fi
if [[ $software_mappings != ON && $software_mappings != OFF ]]; then
  printf 'invalid software mappings value: %s (expected ON or OFF for --software-mappings or WAFEX_SOFTWARE_MAPPINGS)\n' \
    "$software_mappings" >&2
  exit 2
fi
if [[ $private_code_arena != ON && $private_code_arena != OFF ]]; then
  printf 'invalid code arena value: %s (expected ON or OFF for --code-arena / --private-code-arena or WAFEX_CODE_ARENA / WAFEX_PRIVATE_CODE_ARENA)\n' \
    "$private_code_arena" >&2
  exit 2
fi
if [[ $code_arena_import_module != wasm_code_arena_v1 && $code_arena_import_module != fex_jit_v1 ]]; then
  printf 'invalid code arena import module: %s (expected wasm_code_arena_v1 or fex_jit_v1)\n' \
    "$code_arena_import_module" >&2
  exit 2
fi
if [[ $private_gui_bridge != ON && $private_gui_bridge != OFF ]]; then
  printf 'invalid GUI bridge value: %s (expected ON or OFF for --gui-bridge / --private-gui-bridge or WAFEX_GUI_BRIDGE / WAFEX_PRIVATE_GUI_BRIDGE)\n' \
    "$private_gui_bridge" >&2
  exit 2
fi
if [[ $shared_guest_vfork != ON && $shared_guest_vfork != OFF ]]; then
  printf 'invalid shared guest vfork value: %s (expected ON or OFF for --shared-guest-vfork or WAFEX_SHARED_GUEST_VFORK)\n' \
    "$shared_guest_vfork" >&2
  exit 2
fi
if [[ $shared_guest_vfork == ON ]]; then
  if [[ $software_mappings != ON || $private_code_arena != ON ]]; then
    printf '%s\n' '--shared-guest-vfork ON requires --software-mappings ON and --private-code-arena ON' >&2
    exit 2
  fi
  if [[ -z $borrowed_fork_musl_source ]]; then
    printf 'borrowed fork musl source is required when --shared-guest-vfork ON; pass --borrowed-fork-musl-source or set WAFEX_BORROWED_FORK_MUSL_SOURCE\n' >&2
    exit 2
  fi
  if [[ ! -d $borrowed_fork_musl_source ]]; then
    printf 'borrowed fork musl source directory does not exist: %s\n' "$borrowed_fork_musl_source" >&2
    exit 2
  fi
fi
if [[ -z $sdk_root ]]; then
  printf 'Linux64-ABI dynamic SDK is required; pass --sdk-root or set WAFEX64_SDK_ROOT\n' >&2
  exit 2
fi
if [[ $build_thunks == ON && -z $host_thunkgen ]]; then
  printf 'native thunkgen is required; pass --host-thunkgen or set FEX_HOST_THUNKGEN\n' >&2
  exit 2
fi
if [[ ! -d $sdk_root ]]; then
  printf 'Linux64-ABI dynamic SDK path does not exist or is not a directory: %s\n' "$sdk_root" >&2
  exit 2
fi
if [[ $build_thunks == ON && ( ! -f $host_thunkgen || ! -x $host_thunkgen ) ]]; then
  printf 'native host thunkgen path is missing or not executable: %s\n' "$host_thunkgen" >&2
  exit 2
fi
if [[ ! -d $source_dir || ! -f "$source_dir/CMakeLists.txt" ]]; then
  printf 'FEX source directory is missing CMakeLists.txt: %s\n' "$source_dir" >&2
  exit 2
fi
if [[ ! -f "$source_dir/Data/CMake/toolchain_wasm64.cmake" ]]; then
  printf 'Wafex64 CMake toolchain is missing under source directory: %s\n' "$source_dir" >&2
  exit 2
fi

command -v cmake >/dev/null || {
  printf 'cmake is required to configure FEX\n' >&2
  exit 2
}
command -v ninja >/dev/null || {
  printf 'ninja is required to configure FEX with the selected generator\n' >&2
  exit 2
}
command -v realpath >/dev/null || {
  printf 'realpath is required to validate SDK and host-tool paths\n' >&2
  exit 2
}

sdk_root="$(realpath -e -- "$sdk_root")"
source_dir="$(realpath -e -- "$source_dir")"
build_dir="$(realpath -m -- "$build_dir")"
thunkgen_option=()
if [[ $build_thunks == ON ]]; then
  host_thunkgen="$(realpath -e -- "$host_thunkgen")"
  thunkgen_option+=("-DFEX_HOST_THUNKGEN:FILEPATH=$host_thunkgen")
fi
borrowed_fork_option=()
if [[ -n $borrowed_fork_musl_source ]]; then
  borrowed_fork_musl_source="$(realpath -e -- "$borrowed_fork_musl_source")"
  borrowed_fork_option+=("-DWAFEX_BORROWED_FORK_MUSL_SOURCE:PATH=$borrowed_fork_musl_source")
fi

case "$build_dir/" in
/tmp/*)
  if [[ $build_dir == /tmp ]]; then
    printf 'build directory must be a subdirectory of /tmp: %s\n' "$build_dir" >&2
    exit 2
  fi
  ;;
*)
  printf 'build directory must be under /tmp: %s\n' "$build_dir" >&2
  exit 2
  ;;
esac

sdk_bin="$sdk_root/bin"
sdk_materials="$sdk_root/share/linux-wasm-dynamic-sdk/build-materials"
compiler_config="$sdk_materials/recipes/compiler.cfg"
cxx_config="$sdk_materials/recipes/compiler-cxx.cfg"
startup_sysroot="$sdk_materials/startup-sysroot"
linker_response="$startup_sysroot/lib/wasm-linux-executable.rsp"

for tool in \
  "$sdk_bin/wasm-linux-dlopen-cc" \
  "$sdk_bin/wasm-linux-dlopen-c++" \
  "$sdk_materials/compiler/bin/llvm-ar" \
  "$sdk_materials/compiler/bin/llvm-ranlib" \
  "$sdk_materials/compiler/bin/llvm-nm" \
  "$sdk_materials/compiler/bin/wasm-ld"; do
  if [[ ! -x $tool || -d $tool ]]; then
    printf 'required SDK tool is missing or not executable: %s\n' "$tool" >&2
    exit 2
  fi
done
for material in "$startup_sysroot" "$compiler_config" "$cxx_config" "$linker_response"; do
  if [[ ! -e $material ]]; then
    printf 'required Linux64-ABI SDK material is missing: %s\n' "$material" >&2
    exit 2
  fi
done
if [[ ! -d $startup_sysroot ]]; then
  printf 'SDK startup sysroot is not a directory: %s\n' "$startup_sysroot" >&2
  exit 2
fi
for config in "$compiler_config" "$cxx_config"; do
  if ! grep -Fq -- '--target=wasm64-unknown-linux-musl' "$config" ||
    ! grep -Fq -- '-mabi=linux64' "$config"; then
    printf 'compiler configuration is not a Linux64-ABI wasm64 profile: %s\n' "$config" >&2
    exit 2
  fi
done

read_sdk_max_memory_bytes() {
  local response_file="$1"
  local line token first_char last_char value count=0 result=""

  while IFS= read -r line || [[ -n $line ]]; do
    line="${line#"${line%%[![:space:]]*}"}"
    line="${line%"${line##*[![:space:]]}"}"
    [[ -n $line ]] || continue
    token="$line"
    first_char="${line:0:1}"
    if [[ $first_char == "'" || $first_char == '"' ]]; then
      last_char="${line: -1}"
      if [[ $first_char != "$last_char" ]]; then
        if [[ ${line:1} == --max-memory* ]]; then
          printf 'Malformed quoting on SDK --max-memory token: %s\n' "$line" >&2
          return 2
        fi
        continue
      fi
      token="${line:1:${#line}-2}"
    fi

    if [[ $token == --max-memory || $token == --max-memory=* ]]; then
      ((count += 1))
      if [[ $token != --max-memory=* ]]; then
        printf 'SDK --max-memory token has no numeric value: %s\n' "$line" >&2
        return 2
      fi
      value="${token#*=}"
      if [[ ! $value =~ ^[1-9][0-9]*$ ]]; then
        printf 'Invalid SDK --max-memory value: %s\n' "$line" >&2
        return 2
      fi
      result="$value"
    fi
  done <"$response_file"

  if ((count != 1)); then
    printf 'SDK executable linker response must contain exactly one --max-memory token: %s\n' \
      "$response_file" >&2
    return 2
  fi
  printf '%s\n' "$result"
}

memory_bytes="$(read_sdk_max_memory_bytes "$linker_response")"
if ((10#$memory_bytes % 65536 != 0)); then
  printf 'SDK maximum memory is not an integral number of 64-KiB pages: %s\n' "$memory_bytes" >&2
  exit 2
fi
sdk_memory_pages=$((10#$memory_bytes / 65536))

if [[ -z $maximum_memory_pages ]]; then
  maximum_memory_pages="$sdk_memory_pages"
elif [[ ! $maximum_memory_pages =~ ^[1-9][0-9]*$ ]] ||
  ((maximum_memory_pages != sdk_memory_pages)); then
  printf 'requested max memory pages (%s) do not match SDK profile (%s)\n' \
    "$maximum_memory_pages" "$sdk_memory_pages" >&2
  exit 2
fi
if ((maximum_memory_pages > 281474976710656)); then
  printf 'max memory pages exceeds the wasm64 memory64 limit: %s\n' "$maximum_memory_pages" >&2
  exit 2
fi

printf 'FEX source: %s\n' "$source_dir"
printf 'Linux64-ABI SDK: %s\n' "$sdk_root"
if [[ $build_thunks == ON ]]; then
  printf 'Host thunkgen: %s\n' "$host_thunkgen"
fi
printf 'Build FEX thunks: %s\n' "$build_thunks"
printf 'Software mappings profile: %s\n' "$software_mappings"
printf 'Private code arena profile: %s\n' "$private_code_arena"
printf 'Private GUI bridge profile: %s\n' "$private_gui_bridge"
printf 'Shared guest vfork profile: %s\n' "$shared_guest_vfork"
if [[ -n $borrowed_fork_musl_source ]]; then
  printf 'Borrowed fork musl source: %s\n' "$borrowed_fork_musl_source"
fi
printf 'SDK maximum memory: %s pages (%s bytes)\n' "$maximum_memory_pages" "$memory_bytes"
printf 'Build output: %s\n' "$build_dir"
printf 'Install prefix: %s\n' "$install_prefix"

sjlj_nolto_include="$script_dir/../cmake/wasm64-sjlj-nolto.cmake"
sjlj_nolto_include="$(realpath -e -- "$sjlj_nolto_include")"

cmake -S "$source_dir" -B "$build_dir" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE:FILEPATH="$source_dir/Data/CMake/toolchain_wasm64.cmake" \
  -DCMAKE_PROJECT_FEX_INCLUDE:FILEPATH="$sjlj_nolto_include" \
  -DWASM64_SDK_ROOT:PATH="$sdk_root" \
  -DWASM64_MAX_MEMORY_PAGES:STRING="$maximum_memory_pages" \
  -DWAFEX64_SDK_ROOT:PATH="$sdk_root" \
  -DWAFEX_MAX_MEMORY_PAGES:STRING="$maximum_memory_pages" \
  "${thunkgen_option[@]}" \
  -DWASM64_BACKEND_SOURCE_DIR:PATH="$script_dir/.." \
  -DWASM64_SOFTWARE_MAPPINGS:BOOL="$software_mappings" \
  -DWAFEX_JIT_SOURCE_DIR:PATH="$script_dir/.." \
  -DWAFEX_SOFTWARE_MAPPINGS:BOOL="$software_mappings" \
  -DWAFEX_CODE_ARENA:BOOL="$private_code_arena" \
  -DWAFEX_CODE_ARENA_IMPORT_MODULE:STRING="$code_arena_import_module" \
  -DWAFEX_PRIVATE_CODE_ARENA:BOOL="$private_code_arena" \
  -DWAFEX_GUI_BRIDGE:BOOL="$private_gui_bridge" \
  -DWAFEX_PRIVATE_GUI_BRIDGE:BOOL="$private_gui_bridge" \
  -DWAFEX_SHARED_GUEST_VFORK:BOOL="$shared_guest_vfork" \
  "${borrowed_fork_option[@]}" \
  -DCMAKE_BUILD_TYPE:STRING=Release \
  -DCMAKE_INSTALL_PREFIX:PATH="$install_prefix" \
  -DBUILD_TESTING:BOOL=OFF \
  -DBUILD_FEXCONFIG:BOOL=OFF \
  -DBUILD_THUNKS:BOOL="$build_thunks"

if [[ -n ${CMAKE_BUILD_PARALLEL_LEVEL:-} ]]; then
  cmake --build "$build_dir" --parallel "$CMAKE_BUILD_PARALLEL_LEVEL"
else
  cmake --build "$build_dir" --parallel 2
fi

printf 'built Wafex64/Linux tree (BUILD_THUNKS=%s) in %s\n' "$build_thunks" "$build_dir"
